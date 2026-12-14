// SPDX-License-Identifier: GPL-2.0
/*
 * unisoc_modem_loader.c - AP-side loader for the on-chip CP (LTE modem) and
 * the PM system processor of the Unisoc UMS512 (T618).
 *
 * Why this driver exists
 * ----------------------
 * The stock 5.4 kernel ships drivers/unisoc_platform/modem_loader as a
 * module (sprd_modem_loader.ko). The port in ../modem_loader is an OLDER
 * Spreadtrum version of that file:
 *   - it matches only "sprd,modem", while the stock device tree describes
 *     the two processors as  modem@0 / modem@1  compatible "unisoc,modem",
 *     sprd,version = <2>, aliases v2-modem0 / v2-modem1;
 *   - its struct modem_load_info is 840 bytes, so MODEM_SET_LOAD_INFO is
 *     0x43484d06, while every loader in the field (stock modem_control and
 *     vxmodemd) sends 0x43604d06 with a 0x360-byte structure.
 * Neither side could ever talk to the other, so /dev/modem and /dev/pmsys
 * never appeared.
 *
 * This file is a clean reimplementation of the stock module's ABI, rebuilt
 * from its decompilation (Ghidra, sprd_modem_loader.ko from the stock
 * vendor_ramdisk, 2026-12-14):
 *   - device names per version: v2 = { pmsys, modem }, v3/v4 add chsys,
 *     nrphy, v3phy;
 *   - syscon0..syscon5 = shutdown, deepsleep, corereset, sysreset,
 *     getstatus, dspreset: <&regmap reg mask>; reg 0xff = not present;
 *   - optional sprd,sys-bus-ctrl (bus monitor that must be paused while
 *     the AP writes into CP memory);
 *   - start = clear shutdown, deepsleep; 50 ms; clear sysreset, corereset;
 *     stop  = set corereset, sysreset; 50 ms; set deepsleep, shutdown.
 *
 * Images are written by userspace through write(2) into the region chosen
 * with MODEM_SET_WRITE_REGION; reads go through the read region.  The
 * reader/writer must hold the matching lock (MODEM_*_LOCK), identified by
 * task name, exactly as in the stock driver.
 */
#include <linux/cdev.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/sprd/sipc.h>
#include <linux/uaccess.h>
#include <linux/delay.h>

#define UML_REGION_CNT		20
#define UML_REGION_NAME		20
#define UML_NO_REG		0xff

/* ---- userspace ABI (sizes fixed by the stock module) ---- */
struct uml_region {
	__u64 address;
	__u32 size;
	char name[UML_REGION_NAME + 4];	/* 8 + 4 + 24 + pad = 0x28 */
} __packed __aligned(8);

struct uml_load_info {
	__u32 region_cnt;		/* 0x00 */
	__u32 pad0;
	__u64 modem_base;		/* 0x08 (<modem_range> in the XML) */
	__u64 all_base;			/* 0x10 (<all_range>) */
	__u32 modem_size;		/* 0x18 */
	__u32 all_size;			/* 0x1c */
	__u64 ext0_base;		/* 0x20: extra range (v3/v4 loaders) */
	__u32 ext0_size;		/* 0x28 */
	__u32 pad1;
	__u64 ext1_base;		/* 0x30 */
	__u32 ext1_size;		/* 0x38 */
	__u32 pad2;
	struct uml_region regions[UML_REGION_CNT];	/* 0x40 */
};

#define UML_MAGIC			'M'
#define UML_READ_LOCK		_IO(UML_MAGIC, 0x1)
#define UML_READ_UNLOCK		_IO(UML_MAGIC, 0x2)
#define UML_WRITE_LOCK		_IO(UML_MAGIC, 0x3)
#define UML_WRITE_UNLOCK	_IO(UML_MAGIC, 0x4)
#define UML_GET_LOAD_INFO	0x83604d05
#define UML_SET_LOAD_INFO	0x43604d06
#define UML_SET_READ_REGION	0x80044d07
#define UML_SET_WRITE_REGION	0x40044d08
#define UML_STOP		_IO(UML_MAGIC, 0xc)
#define UML_START		_IO(UML_MAGIC, 0xd)
#define UML_ASSERT		_IO(UML_MAGIC, 0xe)
#define UML_STOP_FORCE		_IO(UML_MAGIC, 0x12)
#define UML_SLEEP		_IO(UML_MAGIC, 0x13)

static_assert(sizeof(struct uml_region) == 0x28);
static_assert(sizeof(struct uml_load_info) == 0x360);
static_assert(offsetof(struct uml_load_info, regions) == 0x40);

enum { CTRL_SHUTDOWN, CTRL_DEEPSLEEP, CTRL_CORERESET, CTRL_SYSRESET,
       CTRL_GETSTATUS, CTRL_DSPRESET, CTRL_NR };

struct uml_ctrl {
	u32 reg[CTRL_NR];
	u32 mask[CTRL_NR];
	struct regmap *map[CTRL_NR];
};

struct uml_busctl {
	u32 reg, mask, saved;
	struct regmap *map;
};

struct uml_dev {
	struct device *dev;
	const char *name;
	int dst;
	struct uml_load_info *load;
	struct uml_ctrl ctrl;
	struct uml_busctl *busctl;
	u8 read_region, write_region, run_state;
	struct mutex rd_mutex, wt_mutex;
	char rd_owner[TASK_COMM_LEN], wt_owner[TASK_COMM_LEN];
	struct wakeup_source *ws;
	dev_t devid;
	struct cdev cdev;
	struct dentry *dbg;
};

struct uml_name { const char *name; int dst; };

static const struct uml_name uml_v2[] = {
	{ "pmsys", SIPC_ID_PM_SYS }, { "modem", SIPC_ID_LTE },
};
static const struct uml_name uml_v3[] = {
	{ "pmsys", SIPC_ID_PM_SYS }, { "modem", SIPC_ID_LTE },
	{ "v3phy", SIPC_ID_V3_PHY }, { "chsys", SIPC_ID_CH },
};
static const struct uml_name uml_v4[] = {
	{ "pmsys", SIPC_ID_PM_SYS }, { "modem", SIPC_ID_NR },
	{ "nrphy", SIPC_ID_NR_PHY }, { "chsys", SIPC_ID_CH },
};

static const char *const uml_ctrl_names[CTRL_NR] = {
	"shutdown", "deepsleep", "corereset", "sysreset", "getstatus", "dspreset",
};

static struct class *uml_class;
static struct dentry *uml_dbg_root;

/* ---------- helpers ---------- */

static bool uml_owner(const char *owner)
{
	return owner[0] && !strcmp(owner, current->comm);
}

static void uml_region_range(struct uml_dev *m, u8 idx, u64 *base, u64 *size)
{
	*base = 0;
	*size = 0;
	if (idx < UML_REGION_CNT && idx < m->load->region_cnt) {
		*base = m->load->regions[idx].address;
		*size = m->load->regions[idx].size;
	}
}

static void uml_busctl_pause(struct uml_dev *m, bool pause)
{
	struct uml_busctl *b = m->busctl;

	if (!b || !b->reg)
		return;
	if (pause) {
		regmap_read(b->map, b->reg, &b->saved);
		regmap_update_bits(b->map, b->reg, b->mask, 0);
	} else {
		regmap_update_bits(b->map, b->reg, b->mask, b->saved);
	}
}

static void uml_ctrl_bits(struct uml_dev *m, int i, bool set)
{
	struct uml_ctrl *c = &m->ctrl;

	if (c->reg[i] == UML_NO_REG || IS_ERR_OR_NULL(c->map[i]))
		return;
	regmap_update_bits(c->map[i], c->reg[i], c->mask[i],
			   set ? c->mask[i] : 0);
}

static int uml_run(struct uml_dev *m, bool run, bool check)
{
	dev_info(m->dev, "%s: %s run=%d\n", m->name, current->comm, run);
	if (check && m->run_state == run)
		return -EINVAL;
	m->run_state = run;
	if (run) {
		uml_ctrl_bits(m, CTRL_SHUTDOWN, false);
		uml_ctrl_bits(m, CTRL_DEEPSLEEP, false);
		msleep(50);
		uml_ctrl_bits(m, CTRL_SYSRESET, false);
		uml_ctrl_bits(m, CTRL_CORERESET, false);
		msleep(50);
		dev_info(m->dev, "%s start over\n", m->name);
	} else {
		uml_ctrl_bits(m, CTRL_CORERESET, true);
		uml_ctrl_bits(m, CTRL_SYSRESET, true);
		msleep(50);
		uml_ctrl_bits(m, CTRL_DEEPSLEEP, true);
		uml_ctrl_bits(m, CTRL_SHUTDOWN, true);
		msleep(50);
		dev_info(m->dev, "%s stop over\n", m->name);
	}
	return 0;
}

/* ---------- file operations ---------- */

static int uml_open(struct inode *inode, struct file *f)
{
	f->private_data = container_of(inode->i_cdev, struct uml_dev, cdev);
	return 0;
}

static int uml_release(struct inode *inode, struct file *f)
{
	return 0;
}

static ssize_t uml_xfer(struct uml_dev *m, char __user *ubuf,
			const char __user *wbuf, size_t len, loff_t *pos)
{
	bool wr = wbuf != NULL;
	u64 base, size, off = *pos, done = 0;
	ssize_t ret = 0;

	uml_region_range(m, wr ? m->write_region : m->read_region, &base, &size);
	if (!size || off >= size)
		return wr ? -EINVAL : 0;
	len = min_t(u64, len, size - off);

	if (wr)
		uml_busctl_pause(m, true);
	while (done < len) {
		size_t chunk = min_t(u64, len - done, SZ_1M);
		phys_addr_t pa = base + off + done;
		phys_addr_t pa_al = pa & PAGE_MASK;
		size_t map_len = PAGE_ALIGN(pa - pa_al + chunk);
		void *va = memremap(pa_al, map_len, MEMREMAP_WC);
		unsigned long left;

		if (!va) {
			dev_err(m->dev, "%s: memremap 0x%llx+0x%zx failed\n",
				m->name, (u64)pa_al, map_len);
			ret = -ENOMEM;
			break;
		}
		if (wr)
			left = copy_from_user(va + (pa - pa_al), wbuf + done, chunk);
		else
			left = copy_to_user(ubuf + done, va + (pa - pa_al), chunk);
		memunmap(va);
		if (left) {
			ret = -EFAULT;
			break;
		}
		done += chunk;
	}
	if (wr)
		uml_busctl_pause(m, false);
	if (!done)
		return ret;
	*pos += done;
	return done;
}

static ssize_t uml_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	struct uml_dev *m = f->private_data;

	if (!uml_owner(m->rd_owner)) {
		dev_err(m->dev, "read: task %s needs the read lock\n", current->comm);
		return -EBUSY;
	}
	return uml_xfer(m, buf, NULL, len, pos);
}

static ssize_t uml_write(struct file *f, const char __user *buf, size_t len,
			 loff_t *pos)
{
	struct uml_dev *m = f->private_data;

	if (!uml_owner(m->wt_owner)) {
		dev_err(m->dev, "write: task %s needs the write lock\n", current->comm);
		return -EBUSY;
	}
	return uml_xfer(m, NULL, buf, len, pos);
}

static loff_t uml_llseek(struct file *f, loff_t off, int whence)
{
	if (whence != SEEK_SET || off < 0)
		return -EINVAL;
	f->f_pos = off;
	return off;
}

static int uml_lock(struct uml_dev *m, struct file *f, bool rd)
{
	struct mutex *mx = rd ? &m->rd_mutex : &m->wt_mutex;
	char *owner = rd ? m->rd_owner : m->wt_owner;

	if (f->f_flags & O_NONBLOCK) {
		if (!mutex_trylock(mx))
			return -EBUSY;
	} else if (mutex_lock_interruptible(mx)) {
		return -ERESTARTSYS;
	}
	__pm_stay_awake(m->ws);
	strscpy(owner, current->comm, TASK_COMM_LEN);
	return 0;
}

static void uml_unlock(struct uml_dev *m, bool rd)
{
	char *owner = rd ? m->rd_owner : m->wt_owner;

	if (!owner[0])
		return;
	owner[0] = 0;
	if (!m->rd_owner[0] && !m->wt_owner[0])
		__pm_relax(m->ws);
	mutex_unlock(rd ? &m->rd_mutex : &m->wt_mutex);
}

static long uml_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct uml_dev *m = f->private_data;
	void __user *up = (void __user *)arg;
	u32 v;

	switch (cmd) {
	case UML_READ_LOCK:
		return uml_lock(m, f, true);
	case UML_READ_UNLOCK:
		uml_unlock(m, true);
		return 0;
	case UML_WRITE_LOCK:
		return uml_lock(m, f, false);
	case UML_WRITE_UNLOCK:
		uml_unlock(m, false);
		return 0;
	case UML_GET_LOAD_INFO:
		if (!uml_owner(m->rd_owner))
			return -EBUSY;
		return copy_to_user(up, m->load, sizeof(*m->load)) ? -EFAULT : 0;
	case UML_SET_LOAD_INFO:
		if (!uml_owner(m->wt_owner))
			return -EBUSY;
		if (copy_from_user(m->load, up, sizeof(*m->load)))
			return -EFAULT;
		if (m->load->region_cnt > UML_REGION_CNT)
			m->load->region_cnt = UML_REGION_CNT;
		return 0;
	case UML_SET_READ_REGION:
		if (!uml_owner(m->rd_owner))
			return -EBUSY;
		if (copy_from_user(&v, up, sizeof(v)))
			return -EFAULT;
		m->read_region = v;
		return 0;
	case UML_SET_WRITE_REGION:
		if (!uml_owner(m->wt_owner))
			return -EBUSY;
		if (copy_from_user(&v, up, sizeof(v)))
			return -EFAULT;
		m->write_region = v;
		return 0;
	case UML_STOP:
		return uml_run(m, false, true);
	case UML_START:
		return uml_run(m, true, true);
	case UML_STOP_FORCE:
		return uml_run(m, false, false);
	case UML_ASSERT:
#if IS_REACHABLE(CONFIG_SPRD_SIPC)
		return smsg_senddie(m->dst);
#else
		return -EOPNOTSUPP;
#endif
	case UML_SLEEP:
		return 0;
	}
	return -EINVAL;
}

static const struct file_operations uml_fops = {
	.owner = THIS_MODULE,
	.open = uml_open,
	.release = uml_release,
	.read = uml_read,
	.write = uml_write,
	.llseek = uml_llseek,
	.unlocked_ioctl = uml_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

/* ---------- debugfs ---------- */

static int uml_dbg_show(struct seq_file *s, void *unused)
{
	struct uml_dev *m = s->private;
	u32 i;

	seq_printf(s, "%s dst=%d run=%d read_region=%d write_region=%d\n",
		   m->name, m->dst, m->run_state, m->read_region, m->write_region);
	seq_printf(s, "modem 0x%llx+0x%x all 0x%llx+0x%x\n",
		   m->load->modem_base, m->load->modem_size,
		   m->load->all_base, m->load->all_size);
	for (i = 0; i < m->load->region_cnt && i < UML_REGION_CNT; i++)
		seq_printf(s, "region[%2u] 0x%llx+0x%x %.20s\n", i,
			   m->load->regions[i].address, m->load->regions[i].size,
			   m->load->regions[i].name);
	for (i = 0; i < CTRL_NR; i++)
		seq_printf(s, "%-10s reg=0x%x mask=0x%x\n", uml_ctrl_names[i],
			   m->ctrl.reg[i], m->ctrl.mask[i]);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(uml_dbg);

/* ---------- probe ---------- */

static int uml_parse_name(struct uml_dev *m, struct device_node *np)
{
	const struct uml_name *tbl;
	const char *alias;
	u32 ver = 2;
	int id, n;

	of_property_read_u32(np, "sprd,version", &ver);
	switch (ver) {
	case 3:
		tbl = uml_v3; n = ARRAY_SIZE(uml_v3); alias = "v3-modem"; break;
	case 4:
		tbl = uml_v4; n = ARRAY_SIZE(uml_v4); alias = "v4-modem"; break;
	default:
		tbl = uml_v2; n = ARRAY_SIZE(uml_v2); alias = "v2-modem"; break;
	}
	id = of_alias_get_id(np, alias);
	if (id < 0 || id >= n) {
		dev_err(m->dev, "no %s alias (id %d)\n", alias, id);
		return -ENODEV;
	}
	m->name = tbl[id].name;
	m->dst = tbl[id].dst;
	return 0;
}

static int uml_parse_ctrl(struct uml_dev *m, struct device_node *np)
{
	struct of_phandle_args pa;
	char prop[16];
	int i;

	for (i = 0; i < CTRL_NR; i++) {
		unsigned int args[2];
		struct regmap *map;

		m->ctrl.reg[i] = UML_NO_REG;
		snprintf(prop, sizeof(prop), "syscon%d", i);
		map = syscon_regmap_lookup_by_phandle_args(np, prop, 2, args);
		if (IS_ERR(map)) {
			if (PTR_ERR(map) == -ENOENT)
				continue;
			dev_err(m->dev, "%s (%s): %ld\n", prop, uml_ctrl_names[i],
				PTR_ERR(map));
			return PTR_ERR(map);
		}
		m->ctrl.map[i] = map;
		m->ctrl.reg[i] = args[0];
		m->ctrl.mask[i] = args[1];
	}

	if (!of_parse_phandle_with_args(np, "sprd,sys-bus-ctrl", "#syscon-cells",
					0, &pa)) {
		struct uml_busctl *b = devm_kzalloc(m->dev, sizeof(*b), GFP_KERNEL);

		of_node_put(pa.np);
		if (!b)
			return -ENOMEM;
		b->reg = pa.args_count > 0 ? pa.args[0] : 0;
		b->mask = pa.args_count > 1 ? pa.args[1] : 0;
		b->map = syscon_regmap_lookup_by_phandle(np, "sprd,sys-bus-ctrl");
		if (IS_ERR(b->map))
			return PTR_ERR(b->map);
		m->busctl = b;
	}
	return 0;
}

static int uml_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct uml_dev *m;
	struct device *cdev_dev;
	int ret;

	m = devm_kzalloc(&pdev->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->dev = &pdev->dev;
	m->load = devm_kzalloc(&pdev->dev, sizeof(*m->load), GFP_KERNEL);
	if (!m->load)
		return -ENOMEM;

	ret = uml_parse_name(m, np);
	if (ret)
		return ret;
	ret = uml_parse_ctrl(m, np);
	if (ret)
		return ret;

	mutex_init(&m->rd_mutex);
	mutex_init(&m->wt_mutex);
	m->ws = wakeup_source_register(m->dev, m->name);

	ret = alloc_chrdev_region(&m->devid, 0, 1, m->name);
	if (ret)
		goto err_ws;
	cdev_init(&m->cdev, &uml_fops);
	ret = cdev_add(&m->cdev, m->devid, 1);
	if (ret)
		goto err_region;
	cdev_dev = device_create(uml_class, NULL, m->devid, m, "%s", m->name);
	if (IS_ERR(cdev_dev)) {
		ret = PTR_ERR(cdev_dev);
		goto err_cdev;
	}
	m->dbg = debugfs_create_file(m->name, 0444, uml_dbg_root, m, &uml_dbg_fops);
	platform_set_drvdata(pdev, m);
	dev_info(m->dev, "/dev/%s ready (sipc dst %d)\n", m->name, m->dst);
	return 0;

err_cdev:
	cdev_del(&m->cdev);
err_region:
	unregister_chrdev_region(m->devid, 1);
err_ws:
	wakeup_source_unregister(m->ws);
	return ret;
}

static void uml_remove(struct platform_device *pdev)
{
	struct uml_dev *m = platform_get_drvdata(pdev);

	debugfs_remove(m->dbg);
	device_destroy(uml_class, m->devid);
	cdev_del(&m->cdev);
	unregister_chrdev_region(m->devid, 1);
	wakeup_source_unregister(m->ws);
}

static const struct of_device_id uml_of_match[] = {
	{ .compatible = "unisoc,modem" },
	{ }
};
MODULE_DEVICE_TABLE(of, uml_of_match);

static struct platform_driver uml_driver = {
	.probe = uml_probe,
	.remove = uml_remove,
	.driver = {
		.name = "unisoc-modem-loader",
		.of_match_table = uml_of_match,
	},
};

static int __init uml_init(void)
{
	int ret;

	uml_class = class_create("ext_modem");
	if (IS_ERR(uml_class))
		return PTR_ERR(uml_class);
	uml_dbg_root = debugfs_create_dir("modem", NULL);
	ret = platform_driver_register(&uml_driver);
	if (ret) {
		debugfs_remove_recursive(uml_dbg_root);
		class_destroy(uml_class);
	}
	return ret;
}

static void __exit uml_exit(void)
{
	platform_driver_unregister(&uml_driver);
	debugfs_remove_recursive(uml_dbg_root);
	class_destroy(uml_class);
}

module_init(uml_init);
module_exit(uml_exit);
MODULE_DESCRIPTION("Unisoc UMS512 CP/PM processor loader (stock ABI)");
MODULE_LICENSE("GPL");
