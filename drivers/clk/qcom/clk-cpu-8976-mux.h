/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Source and divider choice of the MSM8956/MSM8976 CPU and CCI muxes, made as
 * msm-4.9 makes it. This header uses no kernel headers so that the choice can be
 * checked on a build host.
 */

#ifndef __CLK_CPU_8976_MUX_H
#define __CLK_CPU_8976_MUX_H

#define CPU8976_XO_HZ		19200000UL
#define CPU8976_MIN_HID		2
#define CPU8976_MAX_HID		32

/* mux inputs; the parent index of each mux clock */
enum cpu8976_source {
	CPU8976_PLL,
	CPU8976_PLL_MAIN,		/* the PLL divided by two */
	CPU8976_GPLL0,
	CPU8976_GPLL4,
	CPU8976_NUM_SOURCES,
};

enum cpu8976_cluster {
	CPU8976_A53,
	CPU8976_A72,
	CPU8976_CCI,
	CPU8976_NUM_CLUSTERS,
};

struct cpu8976_choice {
	int source;
	unsigned int hid;		/* rate = parent_rate * 2 / hid */
	unsigned long parent_rate;
};

static inline unsigned long cpu8976_pll_round(int cluster, unsigned long rate)
{
	static const unsigned long low[] = { 652800000UL, 940800000UL, 556800000UL };
	static const unsigned long high[] = { 1478400000UL, 2016000000UL, 902400000UL };

	if (rate < low[cluster])
		rate = low[cluster];
	if (rate > high[cluster])
		rate = high[cluster];
	rate = (rate + CPU8976_XO_HZ - 1) / CPU8976_XO_HZ * CPU8976_XO_HZ;

	return rate > high[cluster] ? high[cluster] : rate;
}

static inline unsigned long cpu8976_parent_round(int cluster, int source,
		unsigned long rate, unsigned long gpll0, unsigned long gpll4)
{
	switch (source) {
	case CPU8976_PLL:
		return cpu8976_pll_round(cluster, rate);
	case CPU8976_PLL_MAIN:
		return cpu8976_pll_round(cluster, rate * 2) / 2;
	case CPU8976_GPLL0:
		return gpll0;
	default:
		return gpll4;
	}
}

static inline int cpu8976_better_rate(unsigned long req, unsigned long best,
		unsigned long new_rate)
{
	return (req <= new_rate && new_rate < best) ||
	       (best < req && best < new_rate);
}

/*
 * The source and divider for @rate on @cluster: the exact rate if a source has
 * it, else the closest one. Returns -1 if no source gives any rate.
 */
static inline int cpu8976_pick(int cluster, unsigned long rate,
		unsigned long gpll0, unsigned long gpll4,
		struct cpu8976_choice *out)
{
	/* the order the sources are tried in; the first exact one wins */
	static const int order[CPU8976_NUM_CLUSTERS][CPU8976_NUM_SOURCES] = {
		{ CPU8976_PLL, CPU8976_PLL_MAIN, CPU8976_GPLL0, CPU8976_GPLL4 },
		{ CPU8976_PLL_MAIN, CPU8976_GPLL0, CPU8976_GPLL4, CPU8976_PLL },
		{ CPU8976_PLL_MAIN, CPU8976_GPLL0, CPU8976_PLL, -1 },
	};
	unsigned long best = 0;
	int i;

	for (i = 0; i < CPU8976_NUM_SOURCES && order[cluster][i] >= 0; i++) {
		unsigned long found = 0, found_parent = 0;
		unsigned int hid, found_hid = CPU8976_MIN_HID;

		for (hid = CPU8976_MIN_HID; hid <= CPU8976_MAX_HID; hid++) {
			unsigned long parent = cpu8976_parent_round(cluster,
					order[cluster][i], rate * hid / 2,
					gpll0, gpll4);
			unsigned long actual = parent * 2 / hid;

			if (cpu8976_better_rate(rate, found, actual)) {
				found = actual;
				found_hid = hid;
				found_parent = parent;
			}
			if (actual < rate || found <= rate)
				break;
		}

		if (found && cpu8976_better_rate(rate, best, found)) {
			best = found;
			out->source = order[cluster][i];
			out->hid = found_hid;
			out->parent_rate = found_parent;
		}
		if (found == rate)
			break;
	}

	return best ? 0 : -1;
}

/*
 * The GPLL0 rate a mux runs from while its PLL is retuned between @old_rate and
 * @new_rate. Never above the higher of the two, whose voltage is then in place.
 */
static inline unsigned long cpu8976_safe_rate(int cluster,
		unsigned long old_rate, unsigned long new_rate)
{
	unsigned long top = old_rate > new_rate ? old_rate : new_rate;

	if (cluster == CPU8976_CCI)
		return 200000000UL;

	return top > 800000000UL ? 800000000UL : 400000000UL;
}

/*
 * The rate a mux reports or rounds to. While a PLL is retuned the clock framework first
 * recalculates the mux with its old divider under the new PLL rate and votes
 * the voltage for that. It can be above @top, the highest rate of the voltage
 * table, which has no voltage level: report @top, the final vote replaces it.
 */
static inline unsigned long cpu8976_report_rate(unsigned long rate,
		unsigned long top)
{
	return rate > top ? top : rate;
}

#endif
