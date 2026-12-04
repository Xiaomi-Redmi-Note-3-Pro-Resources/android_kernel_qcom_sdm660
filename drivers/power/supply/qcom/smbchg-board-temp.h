/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SMBCHG_BOARD_TEMP_H
#define __SMBCHG_BOARD_TEMP_H

/*
 * Charging limits for a warm board, as indices into qcom,thermal-mitigation.
 *
 * Xiaomi's kernel steps down above 42 and 45 degC. These steps start later,
 * so that a phone which is merely warm keeps charging fast, and continue to
 * a point where charging stops.
 */
#define BOARD_TEMP_HYSTERESIS	3000
#define BOARD_TEMP_MIN_VALID	(-30000)
#define BOARD_TEMP_MAX_VALID	85000

/* The level to apply at this board temperature (millidegC), given the current one */
static inline int smbchg_board_temp_level(int level, int temp)
{
	static const int step[] = { 46000, 50000, 55000, 60000 };
	int rising = 0, held = 0;
	unsigned int i;

	/* an unpowered or broken thermistor reads far outside this range */
	if (temp < BOARD_TEMP_MIN_VALID || temp > BOARD_TEMP_MAX_VALID)
		return level;

	for (i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
		if (temp >= step[i])
			rising = i + 1;
		/* msm-4.19 reads whole degrees, rounded down: hold at the release one */
		if (temp >= step[i] - BOARD_TEMP_HYSTERESIS)
			held = i + 1;
	}

	if (rising > level)
		return rising;
	if (held < level)
		return held;
	return level;
}

#endif
