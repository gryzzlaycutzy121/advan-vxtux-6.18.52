// SPDX-License-Identifier: GPL-2.0
/*
 * Unisoc T618 / UMS512 (sharkl5pro) GPU power domain + platform glue for
 * Panfrost (Mali-G52 MP2, "Gondul").
 *
 * The removed vendor DDK (mali_gondul.ko, platform/sharkl5Pro) did four things
 * around the GPU that Panfrost has no notion of. This driver owns all four, so
 * Panfrost runs on this SoC the way the vendor driver ran, without any Mali
 * code in the tree:
 *
 *  1. Power gate. The GPU domain is a PMU-APB "force shutdown" latch, stock DT:
 *         top_force_shutdown = <&pmu_apb_regs 0x30 0x2000000>
 *     Exposed as a generic PM domain; platform_probe() attaches it before
 *     panfrost_probe(), and genpd powers it off when Panfrost runtime-suspends.
 *
 *  2. Clock bring-up after power-on (vendor mali_clock_on()). The GPU clock
 *     gates (gpu_apb 0x4/0x8/0xc bit 0) live INSIDE the gated domain, so they
 *     lose their state every time the latch is asserted. The vendor driver
 *     re-enabled the PLL sources, the AON "gpu_eb" gate and the three GPU gates
 *     after every power-on, and gated them before every power-off. The node's
 *     clocks are therefore held by this driver (clk_bulk, in DT order) and
 *     toggled around the latch, which also keeps clk_disable_unused() away
 *     from them while the GPU is in use.
 *
 *  3. Frequency. mali_gondul.ko imports no clk_set_rate()/clk_set_parent() at
 *     all: the GPU frequency is chosen by the GPU DVFS block, by writing an OPP
 *     index (0..4 = 384/512/614.4/768/850 MHz) to dvfs_index_cfg after setting
 *     freq_upd_cfg, and the block switches clock source and voltage gear
 *     itself. This driver registers that index as a clock ("gpu-dvfs"), so
 *     Panfrost's devfreq/OPP code (dev_pm_opp_set_rate -> clk_set_rate) drives
 *     the real hardware DVFS. Pointing Panfrost at a plain gate clock instead
 *     makes every devfreq transition a silent no-op.
 *
 *  4. Speed-bin voltage gears and QoS (vendor mali_clock_on()). T618 BIN1/BIN2
 *     parts get adjusted core_indexN_map voltage gears from the gpu_bin efuse
 *     cell (BIN2 also raises the dcdc_mm_voltage3 gear-3 rail to 850 mV), and
 *     the NIC400 QoS select/values are programmed (stock DT leaves
 *     sprd,qos disabled, i.e. all zero, which is what is written here).
 *
 * Every register cell is optional except the latch, so an older DT that only
 * carries top_force_shutdown keeps the old power-gate-only behaviour.
 * Register values come from the stock DT (/soc/mm/gpu@60000000) and the
 * vendor platform source, nothing is guessed from the SoC name.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define SPRD_GPU_GATE_PROP	"top_force_shutdown"
#define SPRD_GPU_CELLS		2

/* Vendor delays: 300us after releasing the latch (mali_power_on), 400us after
 * enabling the GPU gates and 200us after the DVFS/QoS programming
 * (mali_clock_on). */
#define SPRD_GPU_GATE_SETTLE_US	300
#define SPRD_GPU_CLK_SETTLE_US	400
#define SPRD_GPU_CFG_SETTLE_US	200

/* core_indexN_map voltage gear field (mask 0x1c000), vendor VOL_INDEX_n. */
#define SPRD_GPU_VOL_INDEX(n)	((n) << 14)
#define SPRD_GPU_MAX_OPP	8
/* dcdc_mm_voltage3 value for T618 BIN2 (vendor VOL_800mV: 0x110 = 272 x
 * 3.125 mV = 850 mV, the gear-3 rail) */
#define SPRD_GPU_BIN2_DCDC	0x110

struct sprd_gpu_cell {
	struct regmap *map;
	u32 reg;
	u32 mask;
};

struct sprd_gpu_pd {
	struct device *dev;
	struct sprd_gpu_cell gate;

	/* optional platform glue */
	struct clk_bulk_data *clks;
	int num_clks;
	bool clks_on;
	struct sprd_gpu_cell dvfs_index;
	struct sprd_gpu_cell freq_upd;
	struct sprd_gpu_cell core_index[SPRD_GPU_MAX_OPP];
	struct sprd_gpu_cell qos_sel;
	struct sprd_gpu_cell qos;
	struct sprd_gpu_cell dcdc_v3;
	u32 gpu_bin;
	bool bin_known;

	/* hardware DVFS exposed as a clock */
	struct clk_hw dvfs_hw;
	u32 freqs[SPRD_GPU_MAX_OPP];
	int num_freqs;
	spinlock_t lock;	/* cur_index + powered */
	int cur_index;
	bool powered;

	struct generic_pm_domain genpd;
};

#define to_sprd_gpu_pd(_hw) container_of(_hw, struct sprd_gpu_pd, dvfs_hw)

static void sprd_gpu_cell_get(struct sprd_gpu_pd *pd, const char *prop,
			      struct sprd_gpu_cell *c)
{
	unsigned int args[SPRD_GPU_CELLS];
	struct regmap *map;

	map = syscon_regmap_lookup_by_phandle_args(pd->dev->of_node, prop,
						   SPRD_GPU_CELLS, args);
	if (IS_ERR(map))
		return;
	c->map = map;
	c->reg = args[0];
	c->mask = args[1];
}

static void sprd_gpu_cell_write(struct sprd_gpu_cell *c, u32 val)
{
	if (c->map && c->mask)
		regmap_update_bits(c->map, c->reg, c->mask, val);
}

static int sprd_gpu_read_bin(struct sprd_gpu_pd *pd)
{
	struct nvmem_cell *cell;
	size_t len;
	void *buf;

	cell = nvmem_cell_get(pd->dev, "gpu_bin");
	if (IS_ERR(cell))
		return PTR_ERR(cell);
	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	pd->gpu_bin = 0;
	memcpy(&pd->gpu_bin, buf, min(len, sizeof(u32)));
	kfree(buf);
	pd->bin_known = true;
	return 0;
}

/* Vendor mali_clock_on() after the gates: voltage gears for the speed bin,
 * frequency-update handshake, current OPP index, QoS. T618 only (UMS512). */
static void sprd_gpu_program(struct sprd_gpu_pd *pd)
{
	int i;

	if (!pd->bin_known) {
		/* efuse not readable (yet): never undervolt. Give 768 MHz and up
		 * the highest gear the vendor uses on any T618 bin. */
		for (i = 4; i <= 7; i++)
			sprd_gpu_cell_write(&pd->core_index[i], SPRD_GPU_VOL_INDEX(3));
	} else if (pd->gpu_bin == 1) {
		/* BIN1 (FF): 512 MHz at gear 0 (0.70 V) */
		sprd_gpu_cell_write(&pd->core_index[1], SPRD_GPU_VOL_INDEX(0));
	} else if (pd->gpu_bin == 2) {
		/* BIN2 (TT): 512 MHz at gear 0, 768 MHz and up at gear 3 (0.85 V) */
		sprd_gpu_cell_write(&pd->dcdc_v3, SPRD_GPU_BIN2_DCDC);
		sprd_gpu_cell_write(&pd->core_index[1], SPRD_GPU_VOL_INDEX(0));
		for (i = 4; i <= 7; i++)
			sprd_gpu_cell_write(&pd->core_index[i], SPRD_GPU_VOL_INDEX(3));
	}

	sprd_gpu_cell_write(&pd->freq_upd, 1);
	sprd_gpu_cell_write(&pd->dvfs_index, pd->cur_index);

	sprd_gpu_cell_write(&pd->qos_sel, pd->qos_sel.mask);
	sprd_gpu_cell_write(&pd->qos, 0);
}

static int sprd_gpu_glue_on(struct sprd_gpu_pd *pd)
{
	unsigned long flags;
	int ret;

	/* the efuse provider is a module: retry until it has bound */
	if (!pd->bin_known)
		sprd_gpu_read_bin(pd);

	if (pd->num_clks && !pd->clks_on) {
		ret = clk_bulk_prepare_enable(pd->num_clks, pd->clks);
		if (ret) {
			dev_err(pd->dev, "failed to enable GPU clocks: %d\n", ret);
			return ret;
		}
		pd->clks_on = true;
		udelay(SPRD_GPU_CLK_SETTLE_US);
	}

	spin_lock_irqsave(&pd->lock, flags);
	sprd_gpu_program(pd);
	pd->powered = true;
	spin_unlock_irqrestore(&pd->lock, flags);

	udelay(SPRD_GPU_CFG_SETTLE_US);
	return 0;
}

static void sprd_gpu_glue_off(struct sprd_gpu_pd *pd)
{
	unsigned long flags;

	spin_lock_irqsave(&pd->lock, flags);
	pd->powered = false;
	spin_unlock_irqrestore(&pd->lock, flags);

	if (pd->clks_on) {
		clk_bulk_disable_unprepare(pd->num_clks, pd->clks);
		pd->clks_on = false;
	}
}

static int sprd_gpu_pd_power_on(struct generic_pm_domain *genpd)
{
	struct sprd_gpu_pd *pd = container_of(genpd, struct sprd_gpu_pd, genpd);
	int ret;

	/* Clear the force-shutdown latch: 0 == the GPU may run. */
	ret = regmap_update_bits(pd->gate.map, pd->gate.reg, pd->gate.mask, 0);
	if (ret) {
		dev_err(pd->dev, "failed to release GPU gate: %d\n", ret);
		return ret;
	}
	udelay(SPRD_GPU_GATE_SETTLE_US);

	ret = sprd_gpu_glue_on(pd);
	if (ret) {
		regmap_update_bits(pd->gate.map, pd->gate.reg, pd->gate.mask,
				   pd->gate.mask);
		return ret;
	}

	dev_dbg(pd->dev, "GPU domain on, OPP index %d\n", pd->cur_index);
	return 0;
}

static int sprd_gpu_pd_power_off(struct generic_pm_domain *genpd)
{
	struct sprd_gpu_pd *pd = container_of(genpd, struct sprd_gpu_pd, genpd);
	int ret;

	sprd_gpu_glue_off(pd);

	/* Set the latch: 1 == force the GPU domain into shutdown. */
	ret = regmap_update_bits(pd->gate.map, pd->gate.reg, pd->gate.mask,
				 pd->gate.mask);
	if (ret) {
		dev_err(pd->dev, "failed to assert GPU gate: %d\n", ret);
		return ret;
	}

	dev_dbg(pd->dev, "GPU domain off\n");
	return 0;
}

/* ---- hardware DVFS as a clock: rate <-> dvfs_index_cfg ---- */

static unsigned long sprd_gpu_dvfs_recalc_rate(struct clk_hw *hw,
					       unsigned long parent_rate)
{
	struct sprd_gpu_pd *pd = to_sprd_gpu_pd(hw);

	return pd->freqs[pd->cur_index];
}

/* Highest OPP not above the request; the lowest one if the request is below
 * all of them. */
static int sprd_gpu_dvfs_pick(struct sprd_gpu_pd *pd, unsigned long rate)
{
	int i, best = 0;

	for (i = 0; i < pd->num_freqs; i++)
		if (pd->freqs[i] <= rate)
			best = i;
	return best;
}

static int sprd_gpu_dvfs_determine_rate(struct clk_hw *hw,
					struct clk_rate_request *req)
{
	struct sprd_gpu_pd *pd = to_sprd_gpu_pd(hw);

	req->rate = pd->freqs[sprd_gpu_dvfs_pick(pd, req->rate)];
	return 0;
}

static int sprd_gpu_dvfs_set_rate(struct clk_hw *hw, unsigned long rate,
				  unsigned long parent_rate)
{
	struct sprd_gpu_pd *pd = to_sprd_gpu_pd(hw);
	unsigned long flags;
	int idx = sprd_gpu_dvfs_pick(pd, rate);

	spin_lock_irqsave(&pd->lock, flags);
	pd->cur_index = idx;
	/* The DVFS registers are inside the GPU domain: while it is off, only
	 * remember the index; power-on programs it (vendor behaviour). */
	if (pd->powered)
		sprd_gpu_cell_write(&pd->dvfs_index, idx);
	spin_unlock_irqrestore(&pd->lock, flags);
	return 0;
}

static const struct clk_ops sprd_gpu_dvfs_ops = {
	.recalc_rate	= sprd_gpu_dvfs_recalc_rate,
	.determine_rate	= sprd_gpu_dvfs_determine_rate,
	.set_rate	= sprd_gpu_dvfs_set_rate,
};

static int sprd_gpu_dvfs_register(struct sprd_gpu_pd *pd)
{
	struct device_node *np = pd->dev->of_node;
	struct clk_init_data init = { };
	int n, ret;

	n = of_property_count_u32_elems(np, "sprd,dvfs-freqs");
	if (n <= 0)
		return 0;		/* no DVFS clock in this DT */
	if (n > SPRD_GPU_MAX_OPP || !pd->dvfs_index.map) {
		dev_err(pd->dev, "bad sprd,dvfs-freqs/dvfs_index_cfg\n");
		return -EINVAL;
	}
	ret = of_property_read_u32_array(np, "sprd,dvfs-freqs", pd->freqs, n);
	if (ret)
		return ret;
	pd->num_freqs = n;
	pd->cur_index = 0;	/* vendor sprd,dvfs-default = <0> */

	init.name = "gpu-dvfs";
	init.ops = &sprd_gpu_dvfs_ops;
	/* the index is reprogrammed on every power-on; never trust a cached rate
	 * from before a power cycle */
	init.flags = CLK_GET_RATE_NOCACHE;
	pd->dvfs_hw.init = &init;

	ret = devm_clk_hw_register(pd->dev, &pd->dvfs_hw);
	if (ret)
		return ret;
	return devm_of_clk_add_hw_provider(pd->dev, of_clk_hw_simple_get,
					   &pd->dvfs_hw);
}

static int sprd_gpu_pd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct sprd_gpu_pd *pd;
	unsigned int cur = 0;
	char name[20];
	bool is_off;
	int i, ret;

	pd = devm_kzalloc(dev, sizeof(*pd), GFP_KERNEL);
	if (!pd)
		return -ENOMEM;
	pd->dev = dev;
	spin_lock_init(&pd->lock);

	sprd_gpu_cell_get(pd, SPRD_GPU_GATE_PROP, &pd->gate);
	if (!pd->gate.map || !pd->gate.mask) {
		dev_err(dev, "no usable %s syscon spec\n", SPRD_GPU_GATE_PROP);
		return -EINVAL;
	}

	/* optional glue, all from the stock DT cells */
	sprd_gpu_cell_get(pd, "dvfs_index_cfg", &pd->dvfs_index);
	sprd_gpu_cell_get(pd, "freq_upd_cfg", &pd->freq_upd);
	sprd_gpu_cell_get(pd, "gpu_qos_sel", &pd->qos_sel);
	sprd_gpu_cell_get(pd, "gpu_qos", &pd->qos);
	sprd_gpu_cell_get(pd, "dcdc_mm_voltage3", &pd->dcdc_v3);
	for (i = 0; i < SPRD_GPU_MAX_OPP; i++) {
		snprintf(name, sizeof(name), "core_index%d_map", i);
		sprd_gpu_cell_get(pd, name, &pd->core_index[i]);
	}

	pd->num_clks = devm_clk_bulk_get_all(dev, &pd->clks);
	if (pd->num_clks < 0)
		return dev_err_probe(dev, pd->num_clks, "cannot get GPU clocks\n");

	ret = sprd_gpu_dvfs_register(pd);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register GPU DVFS clock\n");

	/*
	 * Model the domain from the latch's real state instead of assuming one.
	 * If the boot chain already released it, genpd will not call
	 * .power_on(), so bring the clocks/DVFS up here to match.
	 */
	ret = regmap_read(pd->gate.map, pd->gate.reg, &cur);
	if (ret) {
		dev_err(dev, "cannot read GPU gate: %d\n", ret);
		return ret;
	}
	is_off = !!(cur & pd->gate.mask);
	if (!is_off) {
		ret = sprd_gpu_glue_on(pd);
		if (ret)
			return ret;
	}

	dev_info(dev, "GPU gate %#x mask %#x %s at probe; %d clocks, %d DVFS OPPs, bin %u\n",
		 pd->gate.reg, pd->gate.mask, is_off ? "ASSERTED" : "released",
		 pd->num_clks, pd->num_freqs, pd->gpu_bin);

	pd->genpd.name = "gpu_pd";
	pd->genpd.power_on = sprd_gpu_pd_power_on;
	pd->genpd.power_off = sprd_gpu_pd_power_off;

	ret = pm_genpd_init(&pd->genpd, NULL, is_off);
	if (ret) {
		dev_err(dev, "pm_genpd_init failed: %d\n", ret);
		goto err_glue;
	}

	ret = of_genpd_add_provider_simple(np, &pd->genpd);
	if (ret) {
		dev_err(dev, "of_genpd_add_provider_simple failed: %d\n", ret);
		pm_genpd_remove(&pd->genpd);
		goto err_glue;
	}

	platform_set_drvdata(pdev, pd);
	return 0;

err_glue:
	sprd_gpu_glue_off(pd);
	return ret;
}

static void sprd_gpu_pd_remove(struct platform_device *pdev)
{
	struct sprd_gpu_pd *pd = platform_get_drvdata(pdev);

	of_genpd_del_provider(pdev->dev.of_node);
	pm_genpd_remove(&pd->genpd);
	sprd_gpu_glue_off(pd);
}

static const struct of_device_id sprd_gpu_pd_of_match[] = {
	{ .compatible = "sprd,sharkl5pro-gpu-domain" },
	{ }
};
MODULE_DEVICE_TABLE(of, sprd_gpu_pd_of_match);

static struct platform_driver sprd_gpu_pd_driver = {
	.probe = sprd_gpu_pd_probe,
	.remove = sprd_gpu_pd_remove,
	.driver = {
		.name = "sprd-gpu-pw-domain",
		.of_match_table = sprd_gpu_pd_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(sprd_gpu_pd_driver);

MODULE_DESCRIPTION("Unisoc T618 (sharkl5pro) GPU power domain, clocks and hardware DVFS for Panfrost");
MODULE_LICENSE("GPL");
