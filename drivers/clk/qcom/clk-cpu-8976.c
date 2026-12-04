// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 *
 * CPU and CCI clocks of MSM8956/MSM8976: the msm-4.9 driver on the common
 * clock framework. Each cluster and the CCI has a PLL and a mux that also takes
 * GPLL0 and, for the clusters, GPLL4.
 */

#define pr_fmt(fmt) "clock-cpu-8976: " fmt

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/smp.h>

#include <dt-bindings/clock/qcom,cpu-8976.h>

#include "clk-cpu-8976-mux.h"
#include "clk-cpu-8976-rcgwr.h"
#include "clk-pll.h"
#include "clk-regmap-mux-div.h"
#include "common.h"
#include "vdd-level-cpu.h"

#define PLL_OUTCTRL		BIT(0)
#define PLL_BYPASSNL		BIT(1)
#define PLL_RESET_N		BIT(2)
#define PLL_MODE_MASK		GENMASK(3, 0)
#define PLL_RUNNING		(PLL_OUTCTRL | PLL_BYPASSNL | PLL_RESET_N)
#define PLL_CONFIG_CTL		0x14	/* from the mode register */
#define PLL_LOCKED		BIT(16)
#define PLL_LOCK_LOOPS		200
#define SPM_FORCE_EVENT		0x4

#define GPLL0_MUX_CFG		4

/* wake-up latency below which a CPU may not power collapse with its L2 */
#define CPU_LATENCY_NO_L2_PC_US	(280)

#define APCS_ALIAS1_CMD_RCGR		0xb011050
#define APCS_ALIAS1_CFG_OFF		0x4
#define APCS_ALIAS1_CORE_CBCR_OFF	0x8
#define SRC_SEL				0x4
#define SRC_DIV				0x1

static int vdd_sr_levels[] = {
	RPM_REGULATOR_LEVEL_NONE,		/* VDD_HF_PLL_OFF */
	RPM_REGULATOR_LEVEL_SVS,		/* VDD_HF_PLL_SVS */
	RPM_REGULATOR_LEVEL_NOM,		/* VDD_HF_PLL_NOM */
	RPM_REGULATOR_LEVEL_TURBO,		/* VDD_HF_PLL_TUR */
};

static DEFINE_VDD_REGULATORS(vdd_hf, VDD_HF_PLL_NUM, 2, vdd_hf_levels);
static DEFINE_VDD_REGULATORS(vdd_mx_sr, VDD_HF_PLL_NUM, 1, vdd_sr_levels);
/* the corners of these three come from the speed bin table in the devicetree */
static DEFINE_VDD_REGS_INIT(vdd_cpu_a53, 1);
static DEFINE_VDD_REGS_INIT(vdd_cpu_a72, 1);
static DEFINE_VDD_REGS_INIT(vdd_cpu_cci, 1);

struct cpu8976_pll {
	struct clk_pll pll;		/* registers and the L2 SPM handshake */
	bool sr;			/* the lock sequence of an SR PLL */
	unsigned long min_rate;
	unsigned long max_rate;
	u32 vco_mask;
	u32 vco_init;
	u32 pre_div_mask;
	u32 post_div_mask;
	u32 post_div_val;
	u32 early_output_mask;
	u32 main_output_mask;
	u32 config_ctl_val;
	/* a second VCO setting, used from low_min to low_max */
	unsigned long low_min;
	unsigned long low_max;
	u32 low_vco_val;
	u32 low_config_ctl_val;
	bool inited;
};

#define to_cpu8976_pll(_hw) \
	container_of(to_clk_pll(_hw), struct cpu8976_pll, pll)

/*
 * Set or clear the L2 SPM's forced event, which tells it whether the PLL may be
 * relied on across a power collapse.
 */
static void cpu8976_spm_event(struct clk_pll *pll, bool enable)
{
	void __iomem *base = pll->spm_ctrl.spm_base;
	u32 offset = pll->spm_ctrl.offset;
	u32 bit = BIT(pll->spm_ctrl.event_bit);
	u32 first = enable ? offset : offset + SPM_FORCE_EVENT;
	u32 second = enable ? offset + SPM_FORCE_EVENT : offset;
	u32 val;

	if (!base)
		return;

	val = readl_relaxed(base + first);
	val = enable ? val | bit : val & ~bit;
	writel_relaxed(val, base + first);
	/* Ensure that the write above goes through. */
	mb();

	val = readl_relaxed(base + second);
	val = enable ? val | bit : val & ~bit;
	writel_relaxed(val, base + second);
	/* Ensure that the write above goes through. */
	mb();
}

static u32 cpu8976_pll_read(struct cpu8976_pll *p, u32 reg)
{
	u32 val = 0;

	regmap_read(p->pll.clkr.regmap, reg, &val);

	return val;
}

static bool cpu8976_pll_running(struct cpu8976_pll *p)
{
	return (cpu8976_pll_read(p, p->pll.mode_reg) & PLL_RUNNING) ==
		PLL_RUNNING;
}

/* The settings msm-4.9 writes before it first uses a PLL. */
static void cpu8976_pll_init(struct cpu8976_pll *p)
{
	struct regmap *map = p->pll.clkr.regmap;
	u32 val = cpu8976_pll_read(p, p->pll.config_reg);

	val &= ~(p->post_div_mask | p->pre_div_mask | p->vco_mask);
	val |= p->post_div_val | p->vco_init;
	val |= p->main_output_mask | p->early_output_mask;
	regmap_write(map, p->pll.config_reg, val);
	regmap_write(map, p->pll.mode_reg + PLL_CONFIG_CTL, p->config_ctl_val);

	p->inited = true;
}

static bool cpu8976_pll_locked(struct cpu8976_pll *p)
{
	int count;

	for (count = PLL_LOCK_LOOPS; count > 0; count--) {
		if (cpu8976_pll_read(p, p->pll.status_reg) & PLL_LOCKED) {
			if (p->sr)
				return true;
			/* an HF PLL may report a lock that does not last */
			udelay(1);
			if (cpu8976_pll_read(p, p->pll.status_reg) & PLL_LOCKED)
				return true;
		}
		udelay(1);
	}

	return false;
}

static int cpu8976_pll_enable(struct clk_hw *hw)
{
	struct cpu8976_pll *p = to_cpu8976_pll(hw);
	struct regmap *map = p->pll.clkr.regmap;
	u32 mode;

	/* Remove the SPM hardware event */
	cpu8976_spm_event(&p->pll, false);

	/* left on by the bootloader: it may be feeding the CPU */
	if (cpu8976_pll_running(p))
		return 0;

	if (!p->inited)
		cpu8976_pll_init(p);

	mode = cpu8976_pll_read(p, p->pll.mode_reg);
	if (p->sr) {
		mode |= PLL_BYPASSNL | PLL_RESET_N;
		regmap_write(map, p->pll.mode_reg, mode);
		/* A 100us delay is required before locking the PLL */
		mb();
		udelay(100);
	} else {
		mode |= PLL_BYPASSNL;
		regmap_write(map, p->pll.mode_reg, mode);
		/* 5us between leaving bypass and releasing reset */
		mb();
		udelay(10);
		mode |= PLL_RESET_N;
		regmap_write(map, p->pll.mode_reg, mode);
		/* 50us before the PLL locks */
		mb();
		udelay(50);
	}

	if (!cpu8976_pll_locked(p))
		panic("PLL %s did not lock: mode %#x l %#x user %#x config %#x status %#x\n",
		      clk_hw_get_name(hw), mode,
		      cpu8976_pll_read(p, p->pll.l_reg),
		      cpu8976_pll_read(p, p->pll.config_reg),
		      cpu8976_pll_read(p, p->pll.mode_reg + PLL_CONFIG_CTL),
		      cpu8976_pll_read(p, p->pll.status_reg));

	regmap_write(map, p->pll.mode_reg, mode | PLL_OUTCTRL);
	/* Ensure that the write above goes through before returning. */
	mb();

	return 0;
}

static void cpu8976_pll_disable(struct clk_hw *hw)
{
	struct cpu8976_pll *p = to_cpu8976_pll(hw);

	cpu8976_spm_event(&p->pll, true);
	regmap_update_bits(p->pll.clkr.regmap, p->pll.mode_reg, PLL_MODE_MASK,
			   0);
}

static long cpu8976_pll_round_rate(struct clk_hw *hw, unsigned long rate,
				   unsigned long *prate)
{
	struct cpu8976_pll *p = to_cpu8976_pll(hw);

	rate = clamp(rate, p->min_rate, p->max_rate);

	return min(p->max_rate, DIV_ROUND_UP(rate, *prate) * *prate);
}

static unsigned long cpu8976_pll_recalc_rate(struct clk_hw *hw,
					     unsigned long prate)
{
	struct cpu8976_pll *p = to_cpu8976_pll(hw);

	return prate * cpu8976_pll_read(p, p->pll.l_reg);
}

/* The mux that listens on this PLL has moved to GPLL0 before this is called. */
static int cpu8976_pll_set_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long prate)
{
	struct cpu8976_pll *p = to_cpu8976_pll(hw);
	struct regmap *map = p->pll.clkr.regmap;
	bool running;

	if (rate < p->min_rate || rate > p->max_rate || rate % prate)
		return -EINVAL;

	running = cpu8976_pll_running(p);
	if (running)
		cpu8976_pll_disable(hw);

	if (!p->inited)
		cpu8976_pll_init(p);

	if (p->low_vco_val) {
		bool low = rate >= p->low_min && rate <= p->low_max;

		regmap_update_bits(map, p->pll.config_reg, p->low_vco_val,
				   low ? p->low_vco_val : 0);
		regmap_write(map, p->pll.mode_reg + PLL_CONFIG_CTL,
			     low ? p->low_config_ctl_val : p->config_ctl_val);
	}

	regmap_write(map, p->pll.l_reg, rate / prate);

	if (running)
		cpu8976_pll_enable(hw);

	return 0;
}

static const struct clk_ops cpu8976_pll_ops = {
	.enable = cpu8976_pll_enable,
	.disable = cpu8976_pll_disable,
	.set_rate = cpu8976_pll_set_rate,
	.round_rate = cpu8976_pll_round_rate,
	.recalc_rate = cpu8976_pll_recalc_rate,
};

/* highest rate of each memory rail level; MX is much higher than the PLLs need */
#define CPU8976_PLL_FMAX(_pll, _svs, _nom)			\
	static unsigned long _pll##_fmax[VDD_HF_PLL_NUM] = {	\
		[VDD_HF_PLL_SVS] = (_svs),			\
		[VDD_HF_PLL_NOM] = (_nom),			\
	}

CPU8976_PLL_FMAX(a53ss_sr_pll, 1000000000, 2200000000UL);
CPU8976_PLL_FMAX(a72ss_hf_pll, 2000000000, 2900000000UL);
CPU8976_PLL_FMAX(cci_sr_pll, 1000000000, 2200000000UL);

/* the parents of the PLLs and muxes, named from the devicetree clocks */
static const char *cpu8976_xo_name[1];
static const char *a53_mux_parents[] = {
	"a53ss_sr_pll", "a53ss_sr_pll_main", NULL, NULL,
};
static const char *a72_mux_parents[] = {
	"a72ss_hf_pll", "a72ss_hf_pll_main", NULL, NULL,
};
static const char *cci_mux_parents[] = {
	"cci_sr_pll", "cci_sr_pll_main", NULL,
};

#define CPU8976_PLL_CLK(_pll, _vdd)					\
	.clkr.hw.init = &(struct clk_init_data){			\
		.name = #_pll,						\
		.parent_names = cpu8976_xo_name,			\
		.num_parents = 1,					\
		.ops = &cpu8976_pll_ops,				\
		.vdd_class = &_vdd,					\
		.rate_max = _pll##_fmax,				\
		.num_rate_max = VDD_HF_PLL_NUM,				\
	}

#define CPU8976_PLL_REGS		\
	.mode_reg = 0x0,		\
	.l_reg = 0x4,			\
	.m_reg = 0x8,			\
	.n_reg = 0xc,			\
	.config_reg = 0x10,		\
	.status_reg = 0x1c

static struct cpu8976_pll a53ss_sr_pll = {
	.pll = {
		CPU8976_PLL_REGS,
		.spm_ctrl = {
			.offset = 0x50,
			.event_bit = 0x4,
		},
		CPU8976_PLL_CLK(a53ss_sr_pll, vdd_mx_sr),
	},
	.sr = true,
	.min_rate = 652800000,
	.max_rate = 1478400000,
	.vco_mask = GENMASK(21, 20),
	.pre_div_mask = GENMASK(14, 12),
	.post_div_mask = GENMASK(9, 8),
	.post_div_val = BIT(8),
	.early_output_mask = BIT(3),
	.main_output_mask = BIT(0),
	.config_ctl_val = 0x00341600,
	.low_min = 652800000,
	.low_max = 902400000,
	.low_vco_val = BIT(20),
	.low_config_ctl_val = 0x00141400,
};

static struct cpu8976_pll a72ss_hf_pll = {
	.pll = {
		CPU8976_PLL_REGS,
		.spm_ctrl = {
			.offset = 0x50,
			.event_bit = 0x4,
		},
		CPU8976_PLL_CLK(a72ss_hf_pll, vdd_hf),
	},
	.min_rate = 940800000,
	.max_rate = 2016000000,
	.vco_mask = GENMASK(29, 28),
	.vco_init = BIT(20),
	.pre_div_mask = BIT(12),
	.post_div_mask = GENMASK(9, 8),
	.post_div_val = BIT(8),
	.early_output_mask = BIT(3),
	.main_output_mask = BIT(0),
	.config_ctl_val = 0x04E0405D,
};

static struct cpu8976_pll cci_sr_pll = {
	.pll = {
		CPU8976_PLL_REGS,
		.spm_ctrl = {
			.offset = 0x40,
			.event_bit = 0x0,
		},
		CPU8976_PLL_CLK(cci_sr_pll, vdd_mx_sr),
	},
	.sr = true,
	.min_rate = 556800000,
	.max_rate = 902400000,
	.vco_mask = GENMASK(21, 20),
	.vco_init = BIT(20),
	.pre_div_mask = GENMASK(14, 12),
	.post_div_mask = GENMASK(9, 8),
	.post_div_val = BIT(8),
	.early_output_mask = BIT(3),
	.main_output_mask = BIT(0),
	.config_ctl_val = 0x00141400,
};

#define CPU8976_PLL_MAIN(_pll)						\
	static struct clk_fixed_factor _pll##_main = {			\
		.mult = 1,						\
		.div = 2,						\
		.hw.init = &(struct clk_init_data){			\
			.name = #_pll "_main",				\
			.parent_names = (const char *[]){ #_pll },	\
			.num_parents = 1,				\
			.flags = CLK_SET_RATE_PARENT,			\
			.ops = &clk_fixed_factor_ops,			\
		},							\
	}

CPU8976_PLL_MAIN(a53ss_sr_pll);
CPU8976_PLL_MAIN(a72ss_hf_pll);
CPU8976_PLL_MAIN(cci_sr_pll);

/* mux configuration value of each input, indexed like the parent names */
static const struct parent_map c0_map[] = {
	{ CPU8976_PLL, 5 },
	{ CPU8976_PLL_MAIN, 3 },
	{ CPU8976_GPLL0, 4 },
	{ CPU8976_GPLL4, 1 },
};

static const struct parent_map c1_map[] = {
	{ CPU8976_PLL, 5 },
	{ CPU8976_PLL_MAIN, 3 },
	{ CPU8976_GPLL0, 4 },
	{ CPU8976_GPLL4, 1 },
};

static const struct parent_map cci_map[] = {
	{ CPU8976_PLL, 5 },
	{ CPU8976_PLL_MAIN, 3 },
	{ CPU8976_GPLL0, 4 },
};

struct cpu8976_mux {
	struct clk_regmap_mux_div md;
	int cluster;
	/* the voltage table of the speed bin: corner of each highest rate */
	unsigned long *rates;
	int num_rates;
};

#define to_cpu8976_mux(_hw) \
	container_of(to_clk_regmap(_hw), struct cpu8976_mux, md.clkr)

/* The configuration value for @hid: 0 and 1 both mean an undivided source. */
static u32 cpu8976_mux_div_val(unsigned int hid)
{
	return hid - 1;
}

static unsigned int cpu8976_mux_hid(u32 div_val)
{
	return div_val ? div_val + 1 : 2;
}

static unsigned long cpu8976_gpll0_rate(struct cpu8976_mux *mux)
{
	return clk_hw_get_rate(clk_hw_get_parent_by_index(&mux->md.clkr.hw,
							  CPU8976_GPLL0));
}

/* The divider value that makes GPLL0 give the safe rate between two rates. */
static u32 cpu8976_safe_div(struct cpu8976_mux *mux, unsigned long old_rate,
			    unsigned long new_rate)
{
	unsigned long safe = cpu8976_safe_rate(mux->cluster, old_rate,
					       new_rate);

	return cpu8976_mux_div_val(DIV_ROUND_UP(cpu8976_gpll0_rate(mux) * 2,
						safe));
}

static int cpu8976_mux_determine_rate(struct clk_hw *hw,
				      struct clk_rate_request *req)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);
	struct cpu8976_choice choice;
	unsigned long gpll0, gpll4 = 0;

	gpll0 = cpu8976_gpll0_rate(mux);
	if (clk_hw_get_num_parents(hw) > CPU8976_GPLL4)
		gpll4 = clk_hw_get_rate(clk_hw_get_parent_by_index(hw,
							CPU8976_GPLL4));

	/* nor round to a rate above the voltage table, as msm-4.9 never does */
	req->rate = cpu8976_report_rate(req->rate,
					mux->rates[mux->num_rates - 1]);
	if (cpu8976_pick(mux->cluster, req->rate, gpll0, gpll4, &choice))
		return -EINVAL;

	req->best_parent_hw = clk_hw_get_parent_by_index(hw, choice.source);
	req->best_parent_rate = choice.parent_rate;
	req->rate = mult_frac(choice.parent_rate, 2, choice.hid);

	return 0;
}

/* Called while the clock is registered: take over what the bootloader set. */
static u8 cpu8976_mux_get_parent(struct clk_hw *hw)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);

	mux_div_get_src_div(&mux->md, &mux->md.src, &mux->md.div);

	return clk_regmap_mux_div_ops.get_parent(hw);
}

/*
 * Only remember the new input: writing it with the old divider could make a
 * faster clock than either rate. set_rate writes both. Until then the mux must
 * not select the input being left, so keep it on GPLL0.
 */
static int cpu8976_mux_set_parent(struct clk_hw *hw, u8 index)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);
	unsigned long rate = clk_hw_get_rate(hw);

	mux->md.src = mux->md.parent_map[index].cfg;
	if (!clk_hw_is_enabled(hw))
		return 0;

	return mux_div_set_src_div(&mux->md, GPLL0_MUX_CFG,
				   cpu8976_safe_div(mux, rate, rate));
}

static int cpu8976_mux_set_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long prate)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);
	unsigned long hid = DIV_ROUND_CLOSEST(prate * 2, rate);

	if (hid < CPU8976_MIN_HID || hid > CPU8976_MAX_HID)
		return -EINVAL;

	mux->md.div = cpu8976_mux_div_val(hid);
	/* a stopped clock takes its setting when it is enabled */
	if (!clk_hw_is_enabled(hw))
		return 0;

	return mux_div_set_src_div(&mux->md, mux->md.src, mux->md.div);
}

static unsigned long cpu8976_mux_recalc_rate(struct clk_hw *hw,
					     unsigned long prate)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);

	return cpu8976_report_rate(mult_frac(prate, 2,
					     cpu8976_mux_hid(mux->md.div)),
				   mux->rates[mux->num_rates - 1]);
}

static int cpu8976_mux_enable(struct clk_hw *hw)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);

	return mux_div_set_src_div(&mux->md, mux->md.src, mux->md.div);
}

/* A stopped mux is parked on GPLL0 at the lowest safe rate. */
static void cpu8976_mux_disable(struct clk_hw *hw)
{
	struct cpu8976_mux *mux = to_cpu8976_mux(hw);

	mux_div_set_src_div(&mux->md, GPLL0_MUX_CFG,
			    cpu8976_safe_div(mux, 0, 0));
}

static void cpu8976_do_nothing(void *unused) { }

/*
 * The hardware controls the cluster's clock across a power collapse, so keep
 * its CPUs awake, and wake one, while software changes the rate.
 */
static void cpu8976_hold_cluster(struct clk_regmap_mux_div *md)
{
	struct clk_regmap_mux_div_lpm *lpm = &md->clk_lpm;

	if (!lpm->hw_low_power_ctrl || pm_qos_request_active(&lpm->req))
		return;

	memset(&lpm->req, 0, sizeof(lpm->req));
	cpumask_copy(&lpm->req.cpus_affine, &lpm->cpu_reg_mask);
	lpm->req.type = PM_QOS_REQ_AFFINE_CORES;
	pm_qos_add_request(&lpm->req, PM_QOS_CPU_DMA_LATENCY,
			   CPU_LATENCY_NO_L2_PC_US);
	smp_call_function_any(&lpm->cpu_reg_mask, cpu8976_do_nothing, NULL, 1);
}

static void cpu8976_release_cluster(struct clk_regmap_mux_div *md)
{
	if (pm_qos_request_active(&md->clk_lpm.req))
		pm_qos_remove_request(&md->clk_lpm.req);
}

/*
 * Run from GPLL0 while the rate changes, which may retune the PLL. The voltage
 * for the new rate has been voted by now and the old vote is still held, so any
 * rate up to the higher of the two is supplied.
 */
static int cpu8976_mux_notifier(struct notifier_block *nb,
				unsigned long event, void *data)
{
	struct clk_regmap_mux_div *md = container_of(nb,
					struct clk_regmap_mux_div, clk_nb);
	struct cpu8976_mux *mux = container_of(md, struct cpu8976_mux, md);
	struct clk_notifier_data *ndata = data;
	int ret = 0;

	if (!__clk_is_enabled(md->clkr.hw.clk))
		return NOTIFY_OK;

	switch (event) {
	case PRE_RATE_CHANGE:
		cpu8976_hold_cluster(md);
		ret = mux_div_set_src_div(md, GPLL0_MUX_CFG,
				cpu8976_safe_div(mux, ndata->old_rate,
						 ndata->new_rate));
		break;
	case POST_RATE_CHANGE:
		cpu8976_release_cluster(md);
		break;
	case ABORT_RATE_CHANGE:
		ret = mux_div_set_src_div(md, md->src, md->div);
		cpu8976_release_cluster(md);
		break;
	}

	return notifier_from_errno(ret);
}

static const struct clk_ops cpu8976_mux_ops = {
	.enable = cpu8976_mux_enable,
	.disable = cpu8976_mux_disable,
	.determine_rate = cpu8976_mux_determine_rate,
	.get_parent = cpu8976_mux_get_parent,
	.set_parent = cpu8976_mux_set_parent,
	.set_rate = cpu8976_mux_set_rate,
	.recalc_rate = cpu8976_mux_recalc_rate,
};

#define CPU8976_MUX(_name, _cluster, _map, _parents, _vdd)		\
	static struct cpu8976_mux _name = {				\
		.cluster = _cluster,					\
		.md = {							\
			.reg_offset = 0x0,				\
			.hid_width = 5,					\
			.hid_shift = 0,					\
			.src_width = 3,					\
			.src_shift = 8,					\
			.parent_map = _map,				\
			.clk_nb.notifier_call = cpu8976_mux_notifier,	\
			.clkr.hw.init = &(struct clk_init_data){	\
				.name = #_name,				\
				.parent_names = _parents,		\
				.num_parents = ARRAY_SIZE(_parents),	\
				.flags = CLK_SET_RATE_PARENT,		\
				.ops = &cpu8976_mux_ops,		\
				.vdd_class = &_vdd,			\
			},						\
		},							\
	}

CPU8976_MUX(a53_clk, CPU8976_A53, c0_map, a53_mux_parents, vdd_cpu_a53);
CPU8976_MUX(a72_clk, CPU8976_A72, c1_map, a72_mux_parents, vdd_cpu_a72);
CPU8976_MUX(cci_clk, CPU8976_CCI, cci_map, cci_mux_parents, vdd_cpu_cci);

static void cpu8976_get_speed_bin(struct platform_device *pdev, int *bin,
				  int *version)
{
	struct resource *res;
	void __iomem *base;
	u32 pte_efuse;

	*bin = 0;
	*version = 0;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "efuse");
	if (!res) {
		dev_info(&pdev->dev,
			 "No speed/PVS binning available. Defaulting to 0!\n");
		return;
	}

	base = ioremap(res->start, resource_size(res));
	if (!base) {
		dev_warn(&pdev->dev,
			 "Unable to read efuse data. Defaulting to 0!\n");
		return;
	}

	pte_efuse = readl_relaxed(base);
	iounmap(base);

	*bin = (pte_efuse >> 2) & 0x7;

	dev_info(&pdev->dev, "Speed bin: %d PVS Version: %d\n", *bin,
		 *version);
}

/* Load a table of <rate corner> pairs as a mux clock's voltage classes. */
static int cpu8976_load_table(struct platform_device *pdev,
			      struct cpu8976_mux *mux, const char *prop)
{
	struct clk_init_data *init =
		(struct clk_init_data *)mux->md.clkr.hw.init;
	struct clk_vdd_class *vdd = init->vdd_class;
	struct device *dev = &pdev->dev;
	unsigned long *rate_max;
	int *level_votes, *corners;
	int count, i;
	u32 rate, corner;

	count = of_property_count_u32_elems(dev->of_node, prop);
	if (count < 2 || count % 2)
		return -EINVAL;
	count /= 2;

	rate_max = devm_kcalloc(dev, count, sizeof(*rate_max), GFP_KERNEL);
	level_votes = devm_kcalloc(dev, count, sizeof(*level_votes),
				   GFP_KERNEL);
	corners = devm_kcalloc(dev, count, sizeof(*corners), GFP_KERNEL);
	if (!rate_max || !level_votes || !corners)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		if (of_property_read_u32_index(dev->of_node, prop, 2 * i,
					       &rate) ||
		    of_property_read_u32_index(dev->of_node, prop, 2 * i + 1,
					       &corner))
			return -EINVAL;
		rate_max[i] = rate;
		corners[i] = corner;
	}

	mux->rates = rate_max;
	mux->num_rates = count;
	vdd->vdd_uv = corners;
	vdd->level_votes = level_votes;
	vdd->num_levels = count;
	vdd->cur_level = count;
	init->rate_max = rate_max;
	init->num_rate_max = count;

	return 0;
}

/*
 * The table of the chip's speed bin. A bin the devicetree has no table for gets
 * the one of bin 0, which has the lowest top rates.
 */
static int cpu8976_load_speed_table(struct platform_device *pdev,
				    struct cpu8976_mux *mux, const char *name,
				    int bin, int version)
{
	char prop_name[] = "qcom,speedX-bin-vX-XXX";
	int ret;

	snprintf(prop_name, sizeof(prop_name), "qcom,speed%d-bin-v%d-%s",
		 bin, version, name);
	ret = cpu8976_load_table(pdev, mux, prop_name);
	if (!ret)
		return 0;

	dev_err(&pdev->dev, "Unable to load voltage plan %s\n", prop_name);
	snprintf(prop_name, sizeof(prop_name), "qcom,speed0-bin-v0-%s", name);
	ret = cpu8976_load_table(pdev, mux, prop_name);
	if (ret)
		dev_err(&pdev->dev, "Unable to load safe voltage plan %s\n",
			prop_name);
	else
		dev_info(&pdev->dev, "Safe voltage plan loaded\n");

	return ret;
}

static struct cpu8976_pll *const cpu8976_plls[CPU8976_NUM_CLUSTERS] = {
	&a53ss_sr_pll, &a72ss_hf_pll, &cci_sr_pll,
};

static struct clk_fixed_factor *const cpu8976_mains[CPU8976_NUM_CLUSTERS] = {
	&a53ss_sr_pll_main, &a72ss_hf_pll_main, &cci_sr_pll_main,
};

static struct cpu8976_mux *const cpu8976_muxes[CPU8976_NUM_CLUSTERS] = {
	&a53_clk, &a72_clk, &cci_clk,
};

static const char **const cpu8976_parents[CPU8976_NUM_CLUSTERS] = {
	a53_mux_parents, a72_mux_parents, cci_mux_parents,
};

static const char *const cpu8976_names[CPU8976_NUM_CLUSTERS] = {
	"c0", "c1", "cci",
};

static const char *const cpu8976_pll_res[CPU8976_NUM_CLUSTERS] = {
	"c0-pll", "c1-pll", "cci-pll",
};

static const char *const cpu8976_mux_res[CPU8976_NUM_CLUSTERS] = {
	"c0-mux", "c1-mux", "cci-mux",
};

static const char *const cpu8976_spm_res[CPU8976_NUM_CLUSTERS] = {
	"spm_c0_base", "spm_c1_base", "spm_cci_base",
};

/* The ranges are shared with the ramp controller, so they are not claimed. */
static void __iomem *cpu8976_map(struct platform_device *pdev,
				 const char *name, resource_size_t *size)
{
	struct resource *res;
	void __iomem *base;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res) {
		dev_err(&pdev->dev, "missing %s\n", name);
		return IOMEM_ERR_PTR(-EINVAL);
	}

	base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!base) {
		dev_err(&pdev->dev, "ioremap failed for %s\n", name);
		return IOMEM_ERR_PTR(-ENOMEM);
	}
	if (size)
		*size = resource_size(res);

	return base;
}

static struct regmap *cpu8976_regmap(struct platform_device *pdev,
				     const char *name)
{
	struct regmap_config config = {
		.name = name,
		.reg_bits = 32,
		.reg_stride = 4,
		.val_bits = 32,
		.fast_io = true,
	};
	resource_size_t size = 0;
	void __iomem *base;

	base = cpu8976_map(pdev, name, &size);
	if (IS_ERR(base))
		return ERR_CAST(base);
	config.max_register = size - 4;

	return devm_regmap_init_mmio(&pdev->dev, base, &config);
}

static int cpu8976_map_registers(struct platform_device *pdev)
{
	void __iomem *base;
	struct regmap *map;
	int i;

	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		map = cpu8976_regmap(pdev, cpu8976_pll_res[i]);
		if (IS_ERR(map))
			return PTR_ERR(map);
		cpu8976_plls[i]->pll.clkr.regmap = map;

		map = cpu8976_regmap(pdev, cpu8976_mux_res[i]);
		if (IS_ERR(map))
			return PTR_ERR(map);
		cpu8976_muxes[i]->md.clkr.regmap = map;

		base = cpu8976_map(pdev, cpu8976_spm_res[i], NULL);
		if (IS_ERR(base))
			return PTR_ERR(base);
		cpu8976_plls[i]->pll.spm_ctrl.spm_base = base;
	}

	return 0;
}

static int cpu8976_get_regulator(struct device *dev, struct clk_vdd_class *vdd,
				 int index, const char *name)
{
	struct regulator *reg = devm_regulator_get(dev, name);

	if (IS_ERR(reg)) {
		if (PTR_ERR(reg) != -EPROBE_DEFER)
			dev_err(dev, "Unable to get %s regulator\n", name);
		return PTR_ERR(reg);
	}
	vdd->regulator[index] = reg;

	return 0;
}

static int cpu8976_get_regulators(struct device *dev)
{
	int ret;

	/* the HF PLL's analog supply and its memory rail corner */
	ret = cpu8976_get_regulator(dev, &vdd_hf, 0, "vdd_hf_pll");
	if (!ret)
		ret = cpu8976_get_regulator(dev, &vdd_hf, 1, "vdd_mx_hf");
	if (!ret)
		ret = cpu8976_get_regulator(dev, &vdd_mx_sr, 0, "vdd_mx_sr");
	if (!ret)
		ret = cpu8976_get_regulator(dev, &vdd_cpu_a72, 0, "vdd_a72");
	if (!ret)
		ret = cpu8976_get_regulator(dev, &vdd_cpu_a53, 0, "vdd_a53");
	if (!ret)
		ret = cpu8976_get_regulator(dev, &vdd_cpu_cci, 0, "vdd_cci");

	return ret;
}

static const char *cpu8976_parent_name(struct device *dev, const char *id)
{
	struct clk *clk = devm_clk_get(dev, id);

	if (IS_ERR(clk)) {
		if (PTR_ERR(clk) != -EPROBE_DEFER)
			dev_err(dev, "Unable to get %s\n", id);
		return ERR_CAST(clk);
	}

	return __clk_get_name(clk);
}

static int cpu8976_get_parents(struct device *dev)
{
	const char *xo, *gpll0, *gpll4;
	int i;

	xo = cpu8976_parent_name(dev, "xo_a");
	if (IS_ERR(xo))
		return PTR_ERR(xo);
	gpll4 = cpu8976_parent_name(dev, "aux_clk_2");
	if (IS_ERR(gpll4))
		return PTR_ERR(gpll4);
	gpll0 = cpu8976_parent_name(dev, "aux_clk_3");
	if (IS_ERR(gpll0))
		return PTR_ERR(gpll0);

	cpu8976_xo_name[0] = xo;
	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		cpu8976_parents[i][CPU8976_GPLL0] = gpll0;
		if (i != CPU8976_CCI)
			cpu8976_parents[i][CPU8976_GPLL4] = gpll4;
	}

	return 0;
}

/* The cluster of a CPU, by the devicetree address of the CPU. */
static int cpu8976_cpu_cluster(int cpu)
{
	struct device_node *node = of_get_cpu_node(cpu, NULL);
	const __be32 *cell;
	u64 hwid;

	if (!node)
		return -ENODEV;

	cell = of_get_property(node, "reg", NULL);
	if (!cell) {
		of_node_put(node);
		return -EINVAL;
	}
	hwid = of_read_number(cell, of_n_addr_cells(node));
	of_node_put(node);

	if ((hwid | 0x3) == 0x3)
		return CPU8976_A53;
	if ((hwid | 0x103) == 0x103)
		return CPU8976_A72;

	return -EINVAL;
}

static int cpu8976_register(struct platform_device *pdev,
			    struct clk_hw_onecell_data *data)
{
	struct device *dev = &pdev->dev;
	int i, ret;

	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		ret = devm_clk_hw_register(dev, &cpu8976_plls[i]->pll.clkr.hw);
		if (ret)
			return ret;
		ret = devm_clk_hw_register(dev, &cpu8976_mains[i]->hw);
		if (ret)
			return ret;
		ret = devm_clk_hw_register(dev, &cpu8976_muxes[i]->md.clkr.hw);
		if (ret)
			return ret;

		data->hws[A53_PLL + i] = &cpu8976_plls[i]->pll.clkr.hw;
		data->hws[A53_CLK + i] = &cpu8976_muxes[i]->md.clkr.hw;
	}
	data->num = CCI_CLK + 1;

	return 0;
}

static long cpu8976_corner_uv(struct device *vreg, unsigned long corner)
{
	struct dev_pm_opp *opp = dev_pm_opp_find_freq_exact(vreg, corner, true);
	long uv;

	if (IS_ERR(opp))
		return -EINVAL;
	uv = dev_pm_opp_get_voltage(opp);
	dev_pm_opp_put(opp);

	return uv;
}

/*
 * OPP table of a CPU: the voltage of each rate if the regulator driver has a
 * corner to voltage table, otherwise the corner, as msm-4.9 fills it.
 */
static int cpu8976_add_opps(struct cpu8976_mux *mux, struct device *cpu,
			    struct device *vreg)
{
	struct clk_vdd_class *vdd = mux->md.clkr.hw.init->vdd_class;
	bool use_voltages = cpu8976_corner_uv(vreg, 2) >= 0;
	int i, ret;

	for (i = 1; i < mux->num_rates; i++) {
		unsigned long rate = mux->rates[i];
		long uv = vdd->vdd_uv[i];

		if (use_voltages) {
			uv = cpu8976_corner_uv(vreg, uv);
			if (uv < 0)
				return uv;
		}
		ret = dev_pm_opp_add(cpu, rate, uv);
		if (ret)
			return ret;
		if (!use_voltages) {
			ret = dev_pm_opp_add(vreg, rate, uv);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static void cpu8976_populate_opps(struct platform_device *pdev)
{
	static const char *const supplies[] = {
		"vdd_a53-supply", "vdd_a72-supply",
	};
	struct platform_device *vreg[ARRAY_SIZE(supplies)] = { NULL };
	struct device_node *node;
	int cpu, i, cluster;

	for (i = 0; i < ARRAY_SIZE(supplies); i++) {
		node = of_parse_phandle(pdev->dev.of_node, supplies[i], 0);
		if (node)
			vreg[i] = of_find_device_by_node(node);
		of_node_put(node);
		if (!vreg[i]) {
			dev_err(&pdev->dev, "no device for %s\n", supplies[i]);
			goto out;
		}
	}

	for_each_possible_cpu(cpu) {
		cluster = cpu8976_cpu_cluster(cpu);
		if (cluster < 0)
			continue;
		WARN(cpu8976_add_opps(cpu8976_muxes[cluster],
				      get_cpu_device(cpu), &vreg[cluster]->dev),
		     "Failed to add OPPs of CPU%d\n", cpu);
	}
out:
	for (i = 0; i < ARRAY_SIZE(supplies); i++)
		if (vreg[i])
			put_device(&vreg[i]->dev);
}

/*
 * Keep the clocks of the CPUs that are running on. A clock whose rate reads as
 * zero is first given the GPLL0 rate.
 */
static void cpu8976_hold_online_clocks(struct platform_device *pdev)
{
	struct clk *cci = cci_clk.md.clkr.hw.clk;
	unsigned long safe = cpu8976_gpll0_rate(&cci_clk);
	int cpu, cluster, i;

	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		struct clk *clk = cpu8976_muxes[i]->md.clkr.hw.clk;

		if (clk_get_rate(clk))
			continue;
		dev_err(&pdev->dev, "Unknown %s rate, setting %lu\n",
			cpu8976_names[i], safe);
		if (clk_set_rate(clk, safe))
			dev_err(&pdev->dev, "Can't set safe rate\n");
	}

	get_online_cpus();
	for_each_online_cpu(cpu) {
		cluster = cpu8976_cpu_cluster(cpu);
		if (cluster < 0)
			continue;
		WARN(clk_prepare_enable(cci), "Unable to turn on CCI clock\n");
		WARN(clk_prepare_enable(cpu8976_muxes[cluster]->md.clkr.hw.clk),
		     "Unable to turn on CPU%d clock\n", cpu);
	}
	put_online_cpus();
}

static int cpu8976_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *data;
	struct device *dev = &pdev->dev;
	int speed_bin, version, cpu, cluster, i, ret;

	data = devm_kzalloc(dev, struct_size(data, hws, CCI_CLK + 1),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	ret = cpu8976_map_registers(pdev);
	if (ret)
		return ret;
	ret = cpu8976_get_regulators(dev);
	if (ret)
		return ret;
	ret = cpu8976_get_parents(dev);
	if (ret)
		return ret;

	cpu8976_get_speed_bin(pdev, &speed_bin, &version);
	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		ret = cpu8976_load_speed_table(pdev, cpu8976_muxes[i],
				cpu8976_names[i], speed_bin, version);
		if (ret)
			return ret;
	}

	ret = cpu8976_register(pdev, data);
	if (ret) {
		dev_err(dev, "Unable to register the clocks (%d)\n", ret);
		return ret;
	}

	for_each_possible_cpu(cpu) {
		cluster = cpu8976_cpu_cluster(cpu);
		if (cluster < 0)
			continue;
		cpumask_set_cpu(cpu,
				&cpu8976_muxes[cluster]->md.clk_lpm.cpu_reg_mask);
		cpu8976_muxes[cluster]->md.clk_lpm.hw_low_power_ctrl = true;
	}

	for (i = 0; i < CPU8976_NUM_CLUSTERS; i++) {
		ret = clk_notifier_register(cpu8976_muxes[i]->md.clkr.hw.clk,
					    &cpu8976_muxes[i]->md.clk_nb);
		if (ret) {
			dev_err(dev, "Unable to watch %s (%d)\n",
				cpu8976_names[i], ret);
			return ret;
		}
	}

	ret = clock_rcgwr_init(pdev);
	if (ret)
		dev_err(dev, "Failed to init RCGwR\n");

	cpu8976_hold_online_clocks(pdev);
	cpu8976_populate_opps(pdev);

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
	if (ret) {
		dev_err(dev, "Unable to add the clock provider (%d)\n", ret);
		return ret;
	}
	dev_info(dev, "CPU clocks: a53 %lu, a72 %lu, cci %lu\n",
		 clk_get_rate(a53_clk.md.clkr.hw.clk),
		 clk_get_rate(a72_clk.md.clkr.hw.clk),
		 clk_get_rate(cci_clk.md.clkr.hw.clk));

	return 0;
}

static const struct of_device_id cpu8976_match[] = {
	{ .compatible = "qcom,cpu-clock-8976" },
	{ }
};

static struct platform_driver cpu8976_driver = {
	.probe = cpu8976_probe,
	.driver = {
		.name = "cpu-clock-8976",
		.of_match_table = cpu8976_match,
		.suppress_bind_attrs = true,
	},
};

static int __init cpu8976_init(void)
{
	return platform_driver_register(&cpu8976_driver);
}
arch_initcall(cpu8976_init);

/*
 * Give the A72 cluster's alias mux, which clocks it while it powers up, GPLL0,
 * and turn its branch on. msm-4.9 does this before any driver starts.
 */
static int __init cpu8976_a72_alias_init(void)
{
	struct device_node *node;
	void __iomem *base;
	int count;
	u32 val;

	node = of_find_compatible_node(NULL, NULL, "qcom,cpu-clock-8976");
	if (!node)
		return 0;
	of_node_put(node);

	base = ioremap(APCS_ALIAS1_CMD_RCGR, APCS_ALIAS1_CORE_CBCR_OFF + 4);
	if (!base)
		return -ENOMEM;

	writel_relaxed((SRC_SEL << 8) | SRC_DIV, base + APCS_ALIAS1_CFG_OFF);
	/* source and divider are set before the update bit */
	mb();
	val = readl_relaxed(base);
	writel_relaxed(val | BIT(0), base);

	for (count = 500; count > 0; count--) {
		if (!(readl_relaxed(base) & BIT(0)))
			break;
		udelay(1);
	}
	/*
	 * msm-4.9 never stops here. The ramp controller checks the same mux
	 * later, once more of the cluster is set up.
	 */
	if (readl_relaxed(base) & BIT(0))
		pr_err("A72 RCG configuration didn't update\n");

	val = readl_relaxed(base + APCS_ALIAS1_CORE_CBCR_OFF);
	writel_relaxed(val | BIT(0), base + APCS_ALIAS1_CORE_CBCR_OFF);
	/* the branch is on before anything relies on it */
	mb();
	iounmap(base);

	pr_info("A72 power clocks configured\n");

	return 0;
}
early_initcall(cpu8976_a72_alias_init);
