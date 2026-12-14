// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2021 UNISOC Communications Inc.
 *
 * VXTux 6.18 port: the 5.4 driver reached its buffers through ION
 * (sprd_ion_get_buffer -> ion_buffer -> sprd_iommu_map). ION does not exist
 * on 6.18 and the sprd_ion shim cannot return a scatterlist, so this file is
 * rewritten on the standard dma-buf importer API:
 *
 *   map    = dma_buf_attach(dev) + dma_buf_map_attachment(); the address the
 *            hardware gets is sg_dma_address() of the mapped table, i.e. an
 *            IOVA from the device's IOMMU domain (sprd-iommu, attached by the
 *            iommu core from the DT "iommus" property), or the physical
 *            address when the device has no IOMMU (then the buffer must be
 *            contiguous).
 *   kmap   = dma_buf_vmap_unlocked().
 *   alloc  = a small exporter in this file (page array + sg_table), so that
 *            kernel buffers take exactly the same map/kmap path as user ones.
 *
 * Mappings are kept in a list keyed by (dev, dma_buf, iova) instead of inside
 * struct camera_buf, because the core copies camera_buf by value between
 * frames: a copy that is unmapped twice must not tear down an attachment
 * twice. The external API (cam_buf.h) is unchanged.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/iosys-map.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/sprd_iommu.h>
#include <linux/vmalloc.h>

#include "cam_types.h"
#include "cam_buf.h"
#include "cam_queue.h"

#ifdef pr_fmt
#undef pr_fmt
#endif
#define pr_fmt(fmt) "cam_buf: %d %d %s : "\
	fmt, current->pid, __LINE__, __func__

MODULE_IMPORT_NS("DMA_BUF");

static struct cam_mem_dbg_info s_mem_dbg;
struct cam_mem_dbg_info *g_mem_dbg = &s_mem_dbg;
static atomic_t s_dev_cnt;
struct iommudev_info {
	enum cam_iommudev_type type;
	int32_t iommu_en;
	struct device *dev;
	void *handle;
};
static struct iommudev_info s_iommudevs[CAM_IOMMUDEV_MAX];

/* ---------------- device mappings ---------------- */

struct cam_map {
	struct list_head list;
	struct device *dev;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	unsigned long iova;
	int users;
};

static LIST_HEAD(s_maps);
static DEFINE_MUTEX(s_maps_lock);

static int cambuf_map_one(struct device *dev, struct dma_buf *dmabuf,
		unsigned long *iova, size_t *size)
{
	struct cam_map *m;
	int ret;

	mutex_lock(&s_maps_lock);
	list_for_each_entry(m, &s_maps, list) {
		if (m->dev == dev && m->dmabuf == dmabuf) {
			m->users++;
			*iova = m->iova;
			*size = dmabuf->size;
			mutex_unlock(&s_maps_lock);
			return 0;
		}
	}
	mutex_unlock(&s_maps_lock);

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	get_dma_buf(dmabuf);
	m->dmabuf = dmabuf;
	m->dev = dev;
	m->attach = dma_buf_attach(dmabuf, dev);
	if (IS_ERR(m->attach)) {
		ret = PTR_ERR(m->attach);
		goto err_put;
	}
	m->sgt = dma_buf_map_attachment_unlocked(m->attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(m->sgt)) {
		ret = PTR_ERR(m->sgt);
		goto err_detach;
	}
	/*
	 * The DCAM/ISP masters take one base address per plane, so the buffer
	 * must be contiguous in the device address space: always true behind
	 * the IOMMU (dma-iommu maps the table into one IOVA range), and only
	 * true without it if the memory itself is physically contiguous.
	 */
	if (m->sgt->nents != 1) {
		pr_err("buffer not contiguous for %s (%u segments)\n",
			dev_name(dev), m->sgt->nents);
		ret = -EINVAL;
		goto err_unmap;
	}
	m->iova = sg_dma_address(m->sgt->sgl);
	m->users = 1;
	mutex_lock(&s_maps_lock);
	list_add(&m->list, &s_maps);
	mutex_unlock(&s_maps_lock);
	*iova = m->iova;
	*size = dmabuf->size;
	return 0;

err_unmap:
	dma_buf_unmap_attachment_unlocked(m->attach, m->sgt, DMA_BIDIRECTIONAL);
err_detach:
	dma_buf_detach(dmabuf, m->attach);
err_put:
	dma_buf_put(dmabuf);
	kfree(m);
	return ret;
}

static int cambuf_unmap_one(struct device *dev, unsigned long iova)
{
	struct cam_map *m, *found = NULL;

	mutex_lock(&s_maps_lock);
	list_for_each_entry(m, &s_maps, list) {
		if (m->dev == dev && m->iova == iova) {
			found = m;
			break;
		}
	}
	if (found && --found->users == 0)
		list_del(&found->list);
	else
		found = found ? ERR_PTR(-EBUSY) : NULL;
	mutex_unlock(&s_maps_lock);

	if (!found) {
		pr_debug("iova 0x%lx on %s already unmapped\n", iova, dev_name(dev));
		return 0;
	}
	if (IS_ERR(found))
		return 0;	/* still used by another copy */

	dma_buf_unmap_attachment_unlocked(found->attach, found->sgt, DMA_BIDIRECTIONAL);
	dma_buf_detach(found->dmabuf, found->attach);
	dma_buf_put(found->dmabuf);
	kfree(found);
	return 0;
}

/* ---------------- kernel buffer exporter ---------------- */

struct cam_kbuf {
	struct page **pages;
	unsigned int npages;
	void *vaddr;
	int vmap_cnt;
	struct mutex lock;
};

struct cam_kbuf_attach {
	struct sg_table sgt;
};

static int cam_kbuf_attach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct cam_kbuf *kb = dmabuf->priv;
	struct cam_kbuf_attach *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	ret = sg_alloc_table_from_pages(&a->sgt, kb->pages, kb->npages, 0,
			(size_t)kb->npages << PAGE_SHIFT, GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}
	att->priv = a;
	return 0;
}

static void cam_kbuf_detach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct cam_kbuf_attach *a = att->priv;

	sg_free_table(&a->sgt);
	kfree(a);
}

static struct sg_table *cam_kbuf_map(struct dma_buf_attachment *att,
		enum dma_data_direction dir)
{
	struct cam_kbuf_attach *a = att->priv;
	int ret;

	ret = dma_map_sgtable(att->dev, &a->sgt, dir, 0);
	return ret ? ERR_PTR(ret) : &a->sgt;
}

static void cam_kbuf_unmap(struct dma_buf_attachment *att, struct sg_table *sgt,
		enum dma_data_direction dir)
{
	dma_unmap_sgtable(att->dev, sgt, dir, 0);
}

static int cam_kbuf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct cam_kbuf *kb = dmabuf->priv;
	int ret = 0;

	mutex_lock(&kb->lock);
	if (!kb->vmap_cnt) {
		/*
		 * Write-combined: the hardware reads parameter/command buffers
		 * and writes statistics without any cache maintenance call
		 * from the driver, so the CPU view must not be cached.
		 */
		kb->vaddr = vmap(kb->pages, kb->npages, VM_MAP,
				pgprot_writecombine(PAGE_KERNEL));
		if (!kb->vaddr)
			ret = -ENOMEM;
	}
	if (!ret) {
		kb->vmap_cnt++;
		iosys_map_set_vaddr(map, kb->vaddr);
	}
	mutex_unlock(&kb->lock);
	return ret;
}

static void cam_kbuf_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct cam_kbuf *kb = dmabuf->priv;

	mutex_lock(&kb->lock);
	if (kb->vmap_cnt && !--kb->vmap_cnt) {
		vunmap(kb->vaddr);
		kb->vaddr = NULL;
	}
	mutex_unlock(&kb->lock);
}

static void cam_kbuf_release(struct dma_buf *dmabuf)
{
	struct cam_kbuf *kb = dmabuf->priv;
	unsigned int i;

	if (kb->vaddr)
		vunmap(kb->vaddr);
	for (i = 0; i < kb->npages; i++)
		__free_page(kb->pages[i]);
	kvfree(kb->pages);
	kfree(kb);
}

static const struct dma_buf_ops cam_kbuf_ops = {
	.attach = cam_kbuf_attach,
	.detach = cam_kbuf_detach,
	.map_dma_buf = cam_kbuf_map,
	.unmap_dma_buf = cam_kbuf_unmap,
	.vmap = cam_kbuf_vmap,
	.vunmap = cam_kbuf_vunmap,
	.release = cam_kbuf_release,
};

static struct dma_buf *cam_kbuf_alloc(size_t size)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp);
	struct cam_kbuf *kb;
	struct dma_buf *dmabuf;
	unsigned int i;

	kb = kzalloc(sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return ERR_PTR(-ENOMEM);
	mutex_init(&kb->lock);
	kb->npages = PAGE_ALIGN(size) >> PAGE_SHIFT;
	kb->pages = kvcalloc(kb->npages, sizeof(*kb->pages), GFP_KERNEL);
	if (!kb->pages)
		goto err;
	for (i = 0; i < kb->npages; i++) {
		kb->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!kb->pages[i])
			goto err;
	}
	exp.ops = &cam_kbuf_ops;
	exp.size = (size_t)kb->npages << PAGE_SHIFT;
	exp.flags = O_RDWR;
	exp.priv = kb;
	exp.exp_name = "sprd-camera";
	dmabuf = dma_buf_export(&exp);
	if (!IS_ERR(dmabuf))
		return dmabuf;
err:
	if (kb->pages) {
		for (i = 0; i < kb->npages && kb->pages[i]; i++)
			__free_page(kb->pages[i]);
		kvfree(kb->pages);
	}
	kfree(kb);
	return ERR_PTR(-ENOMEM);
}

/* ---------------- helpers ---------------- */

static int cambuf_mdbg_init(void)
{
	memset(g_mem_dbg, 0, sizeof(struct cam_mem_dbg_info));
	pr_info("reset to 0\n");
	return 0;
}

static struct iommudev_info *cambuf_iommu_dev_get(
	enum cam_iommudev_type type, struct device *dev)
{
	uint32_t i;
	struct iommudev_info *cur;

	if (dev == NULL) {
		if (type >= CAM_IOMMUDEV_MAX)
			return NULL;
		cur = &s_iommudevs[type];
		if ((cur->type == type) && (cur->dev != NULL))
			return cur;
	} else {
		for (i = 0; i < CAM_IOMMUDEV_MAX; i++) {
			cur = &s_iommudevs[i];
			if (cur->dev == dev)
				return cur;
		}
	}
	return NULL;
}

int cam_buf_mdbg_check(void)
{
	pr_info("mdbg info: %d, %d, %d, %d, %d, %d, %d, %d %d\n",
		atomic_read(&g_mem_dbg->ion_alloc_cnt),
		atomic_read(&g_mem_dbg->ion_kmap_cnt),
		atomic_read(&g_mem_dbg->ion_dma_cnt),
		atomic_read(&g_mem_dbg->empty_frm_cnt),
		atomic_read(&g_mem_dbg->iommu_map_cnt[0]),
		atomic_read(&g_mem_dbg->iommu_map_cnt[1]),
		atomic_read(&g_mem_dbg->iommu_map_cnt[2]),
		atomic_read(&g_mem_dbg->empty_state_cnt),
		atomic_read(&g_mem_dbg->isp_sw_context_cnt));
	return 0;
}

/* ---------------- device map / unmap ---------------- */

int cam_buf_iommu_map(struct camera_buf *buf_info,
	enum cam_iommudev_type type)
{
	struct iommudev_info *dev_info;
	int i, ret = 0;

	dev_info = cambuf_iommu_dev_get(type, NULL);
	if (!buf_info || !dev_info) {
		pr_err("fail to get valid param %p %p\n", buf_info, dev_info);
		return -EFAULT;
	}
	if (buf_info->buf_sec) {
		pr_err("secure (trusty) camera buffers are not supported\n");
		return -EOPNOTSUPP;
	}

	for (i = 0; i < 3; i++) {
		if (!buf_info->dmabuf_p[i])
			continue;
		ret = cambuf_map_one(dev_info->dev, buf_info->dmabuf_p[i],
				&buf_info->iova[i], &buf_info->size[i]);
		if (ret) {
			pr_err("fail to map buf %d on %s: %d\n", i,
				dev_name(dev_info->dev), ret);
			buf_info->iova[i] = 0;
			goto failed;
		}
		if (g_mem_dbg)
			atomic_inc(&g_mem_dbg->iommu_map_cnt[type]);
		buf_info->iova[i] += buf_info->offset[i];
		pr_debug("mfd %d, iova 0x%08x, off 0x%x, size 0x%x\n",
			buf_info->mfd[i], (uint32_t)buf_info->iova[i],
			(uint32_t)buf_info->offset[i], (uint32_t)buf_info->size[i]);
	}
	buf_info->dev = dev_info->dev;
	buf_info->mapping_state |= CAM_BUF_MAPPING_DEV;
	return 0;

failed:
	while (--i >= 0) {
		if (!buf_info->iova[i])
			continue;
		cambuf_unmap_one(dev_info->dev, buf_info->iova[i] - buf_info->offset[i]);
		if (g_mem_dbg)
			atomic_dec(&g_mem_dbg->iommu_map_cnt[type]);
		buf_info->iova[i] = 0;
	}
	return -EFAULT;
}
EXPORT_SYMBOL(cam_buf_iommu_map);

/* the 5.4 single-page variant only mapped the first page; a full map is a superset */
int cam_buf_iommu_single_page_map(struct camera_buf *buf_info,
	enum cam_iommudev_type type)
{
	return cam_buf_iommu_map(buf_info, type);
}

int cam_buf_iommu_unmap(struct camera_buf *buf_info)
{
	struct iommudev_info *dev_info;
	int i;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (!buf_info->dev ||
		((buf_info->mapping_state & CAM_BUF_MAPPING_DEV) == 0)) {
		pr_info("buf dev %p, may not be mapping %d\n",
			buf_info->dev, buf_info->mapping_state);
		return 0;
	}
	dev_info = cambuf_iommu_dev_get(CAM_IOMMUDEV_MAX, buf_info->dev);

	for (i = 0; i < 3; i++) {
		if (!buf_info->iova[i])
			continue;
		cambuf_unmap_one(buf_info->dev, buf_info->iova[i] - buf_info->offset[i]);
		if (g_mem_dbg && dev_info)
			atomic_dec(&g_mem_dbg->iommu_map_cnt[dev_info->type]);
		buf_info->iova[i] = 0;
	}
	buf_info->dev = NULL;
	buf_info->mapping_state &= ~(CAM_BUF_MAPPING_DEV);
	return 0;
}
EXPORT_SYMBOL(cam_buf_iommu_unmap);

/* ---------------- kernel mapping ---------------- */

int cam_buf_kmap(struct camera_buf *buf_info)
{
	struct iosys_map map;
	int i, ret;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if ((buf_info->mapping_state & CAM_BUF_MAPPING_KERNEL)) {
		pr_warn("buf type %d status: %x", buf_info->type, buf_info->mapping_state);
		return -EFAULT;
	}

	for (i = 0; i < 3; i++) {
		if (!buf_info->dmabuf_p[i] || !buf_info->size[i])
			continue;
		ret = dma_buf_vmap_unlocked(buf_info->dmabuf_p[i], &map);
		if (ret || map.is_iomem) {
			pr_err("fail to vmap dmabuf[%p]: %d\n", buf_info->dmabuf_p[i], ret);
			if (!ret)
				dma_buf_vunmap_unlocked(buf_info->dmabuf_p[i], &map);
			buf_info->addr_k[i] = 0;
			goto map_fail;
		}
		buf_info->addr_k[i] = (unsigned long)map.vaddr + buf_info->offset[i];
		if (g_mem_dbg)
			atomic_inc(&g_mem_dbg->ion_kmap_cnt);
	}
	buf_info->mapping_state |= CAM_BUF_MAPPING_KERNEL;
	return 0;

map_fail:
	while (--i >= 0) {
		if (!buf_info->addr_k[i])
			continue;
		iosys_map_set_vaddr(&map, (void *)(buf_info->addr_k[i] - buf_info->offset[i]));
		dma_buf_vunmap_unlocked(buf_info->dmabuf_p[i], &map);
		buf_info->addr_k[i] = 0;
		if (g_mem_dbg)
			atomic_dec(&g_mem_dbg->ion_kmap_cnt);
	}
	return -EINVAL;
}

int cam_buf_kunmap(struct camera_buf *buf_info)
{
	struct iosys_map map;
	int i;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (!(buf_info->mapping_state & CAM_BUF_MAPPING_KERNEL)) {
		pr_warn("buf type %d status: %x", buf_info->type, buf_info->mapping_state);
		return -EFAULT;
	}
	for (i = 0; i < 3; i++) {
		if (!buf_info->dmabuf_p[i] || !buf_info->addr_k[i])
			continue;
		iosys_map_set_vaddr(&map, (void *)(buf_info->addr_k[i] - buf_info->offset[i]));
		dma_buf_vunmap_unlocked(buf_info->dmabuf_p[i], &map);
		buf_info->addr_k[i] = 0;
		if (g_mem_dbg)
			atomic_dec(&g_mem_dbg->ion_kmap_cnt);
	}
	buf_info->mapping_state &= ~CAM_BUF_MAPPING_KERNEL;
	return 0;
}

/* ---------------- kernel buffers ---------------- */

int cam_buf_alloc(struct camera_buf *buf_info,
		size_t size, size_t align, unsigned int iommu_enable)
{
	struct dma_buf *dmabuf;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (buf_info->buf_sec) {
		pr_err("secure (trusty) camera buffers are not supported\n");
		return -EOPNOTSUPP;
	}
	dmabuf = cam_kbuf_alloc(size);
	if (IS_ERR(dmabuf)) {
		pr_err("fail to alloc buf size = 0x%x\n", (int)size);
		return -ENOMEM;
	}
	buf_info->dmabuf_p[0] = dmabuf;
	buf_info->ionbuf[0] = dmabuf;
	buf_info->size[0] = dmabuf->size;
	buf_info->type = CAM_BUF_KERNEL;
	if (g_mem_dbg)
		atomic_inc(&g_mem_dbg->ion_alloc_cnt);
	return 0;
}

int cam_buf_free(struct camera_buf *buf_info)
{
	struct dma_buf *dmabuf;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (buf_info->type != CAM_BUF_KERNEL) {
		pr_err("fail to get correct buffer type: %d\n", buf_info->type);
		return -EPERM;
	}
	if (buf_info->mapping_state != CAM_BUF_MAPPING_NULL)
		pr_err("fail to get correct mapping state %x. maybe addr leak.\n",
			buf_info->mapping_state);

	dmabuf = buf_info->dmabuf_p[0];
	if (dmabuf) {
		dma_buf_put(dmabuf);
		buf_info->dmabuf_p[0] = NULL;
		buf_info->mfd[0] = 0;
		buf_info->size[0] = 0;
		buf_info->ionbuf[0] = NULL;
		if (g_mem_dbg)
			atomic_dec(&g_mem_dbg->ion_alloc_cnt);
	}
	return 0;
}

/* ---------------- iommu device registry ---------------- */

int cam_buf_iommudev_reg(struct device *dev,
	enum cam_iommudev_type type)
{
	if (type < CAM_IOMMUDEV_MAX) {
		s_iommudevs[type].type = type;
		s_iommudevs[type].dev = dev;
		s_iommudevs[type].handle = NULL;
		s_iommudevs[type].iommu_en = 0;

		if (atomic_inc_return(&s_dev_cnt) == 1)
			cambuf_mdbg_init();

		if (type == CAM_IOMMUDEV_DCAM)
			g_dbg_iommu_mode = g_dbg_set_iommu_mode;

		/*
		 * The mapping path is the same either way (dma-buf attach); this
		 * only tells the core whether to program IOVA (iommu on) or
		 * physical addresses into the hardware.
		 */
		if (g_dbg_iommu_mode == IOMMU_AUTO)
			s_iommudevs[type].iommu_en = sprd_iommu_attach_device(dev) == 0;
		else
			s_iommudevs[type].iommu_en = g_dbg_iommu_mode != IOMMU_OFF;
		pr_info("dev %d, iommu_mode %d iommu_hw_en %d\n",
			type, g_dbg_iommu_mode, s_iommudevs[type].iommu_en);
	}
	return 0;
}
EXPORT_SYMBOL(cam_buf_iommudev_reg);

int cam_buf_iommudev_unreg(enum cam_iommudev_type type)
{
	if (type < CAM_IOMMUDEV_MAX) {
		atomic_dec(&s_dev_cnt);
		s_iommudevs[type].type = CAM_IOMMUDEV_MAX;
		s_iommudevs[type].dev = NULL;
		s_iommudevs[type].handle = NULL;
		s_iommudevs[type].iommu_en = 0;
	}
	return 0;
}
EXPORT_SYMBOL(cam_buf_iommudev_unreg);

int cam_buf_iommu_status_get(enum cam_iommudev_type type)
{
	struct iommudev_info *cur;
	int ret = -ENODEV;

	if (type >= CAM_IOMMUDEV_MAX)
		return ret;
	cur = &s_iommudevs[type];
	if ((cur->type == type) && (cur->dev != NULL)) {
		if (g_dbg_iommu_mode == IOMMU_AUTO)
			ret = cur->iommu_en ? 0 : -1;
		else if (g_dbg_iommu_mode == IOMMU_ON)
			ret = 0;
		else
			ret = -1;
	}
	return ret;
}
EXPORT_SYMBOL(cam_buf_iommu_status_get);

/* ---------------- user buffers ---------------- */

int cam_buf_ionbuf_get(struct camera_buf *buf_info)
{
	int i;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (buf_info->type != CAM_BUF_USER) {
		pr_err("fail to get correct buffer type: %d\n", buf_info->type);
		return -EFAULT;
	}

	for (i = 0; i < 3; i++) {
		if (buf_info->mfd[i] <= 0)
			continue;
		/*
		 * Hold the dma-buf while the hardware may touch it, so that an
		 * application exiting abnormally cannot free it under the DMA.
		 */
		if (buf_info->dmabuf_p[i] == NULL) {
			buf_info->dmabuf_p[i] = dma_buf_get(buf_info->mfd[i]);
			if (IS_ERR_OR_NULL(buf_info->dmabuf_p[i])) {
				pr_err("fail to get dma buf from fd %d\n", buf_info->mfd[i]);
				buf_info->dmabuf_p[i] = NULL;
				goto failed;
			}
			if (g_mem_dbg)
				atomic_inc(&g_mem_dbg->ion_dma_cnt);
		}
		buf_info->ionbuf[i] = buf_info->dmabuf_p[i];
		buf_info->size[i] = buf_info->dmabuf_p[i]->size;
	}
	return 0;

failed:
	cam_buf_ionbuf_put(buf_info);
	return -EINVAL;
}
EXPORT_SYMBOL(cam_buf_ionbuf_get);

int cam_buf_ionbuf_put(struct camera_buf *buf_info)
{
	int i;

	if (!buf_info) {
		pr_err("fail to get buffer info ptr\n");
		return -EFAULT;
	}
	if (buf_info->type != CAM_BUF_USER)
		return 0;

	for (i = 0; i < 3; i++) {
		if (buf_info->mfd[i] <= 0)
			continue;
		if (!IS_ERR_OR_NULL(buf_info->dmabuf_p[i])) {
			dma_buf_put(buf_info->dmabuf_p[i]);
			buf_info->dmabuf_p[i] = NULL;
			if (g_mem_dbg)
				atomic_dec(&g_mem_dbg->ion_dma_cnt);
		}
		buf_info->ionbuf[i] = NULL;
	}
	return 0;
}
EXPORT_SYMBOL(cam_buf_ionbuf_put);
