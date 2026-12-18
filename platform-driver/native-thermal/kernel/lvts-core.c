// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pure LVTS calibration and MCUPM DVFS LUT math for MT6878 (Titan 2).
 * Built both into titan2-thermal-dev.ko and into host C unit tests.
 */
#include "lvts-core.h"

const struct titan2_lvts_tc_desc titan2_lvts_tcs[TITAN2_LVTS_NTCS] = {
	{ 0x10316000U,  0, 4 },	/* A78 big0, big1 */
	{ 0x10316100U,  4, 4 },	/* A78 big2, big3 */
	{ 0x10316200U,  8, 4 },	/* A55 little0..3 */
	{ 0x10316300U, 12, 2 },	/* DSU1, DSU2 */
	{ 0x10315000U, 14, 3 },	/* soc-top1,2, apu */
	{ 0x10315100U, 17, 2 },	/* soc-bot1,2 */
	{ 0x10315200U, 19, 4 },	/* md1..4 (unmonitored for thermal trip) */
};

const char * const titan2_lvts_names[TITAN2_LVTS_NSENSORS] = {
	"big0-1", "big0-2", "big1-1", "big1-2",
	"big2-1", "big2-2", "big3-1", "big3-2",
	"little0", "little1", "little2", "little3",
	"dsu1", "dsu2",
	"top1", "top2", "apu",
	"bot1", "bot2",
	"md1", "md2", "md3", "md4",
};

int titan2_lvts_coef_from_count(u32 count)
{
	/* Stock 32-bit multiply wraps above 15339; treat out-of-range fuse as unusable. */
	if (!count || count > 15339U)
		return 0;
	return 219960 - 280000 + (int)(280000U * count / 14437U);
}

u32 titan2_lvts_sensor_count(const u32 w[TITAN2_LVTS_FUSE_WORDS], int sensor_idx)
{
	int rest;
	u32 word;

	if (sensor_idx < 0 || sensor_idx >= TITAN2_LVTS_NSENSORS)
		return 0;
	rest = sensor_idx >= 19 ? sensor_idx - 19 : sensor_idx;
	word = sensor_idx >= 19 ? w[11 + rest / 2] : w[1 + rest / 2];
	return (rest & 1) ? (word & 0xffffU) : (word >> 16);
}

int titan2_lvts_raw_to_mc(int coef, u32 raw, int golden)
{
	if (!coef || !raw)
		return 0;
	return (int)(((s64)coef << 14) / (s64)raw) + golden * 500 - coef;
}

u32 titan2_lvts_mc_to_raw(int coef, int mc, int golden)
{
	s64 denom;
	s64 val;

	if (!coef)
		return 0;
	denom = (s64)mc - (s64)golden * 500 + (s64)coef;
	if (denom <= 0)
		return 0;
	val = ((s64)coef << 14) / denom;
	return val > 0 ? (u32)val : 0;
}

int titan2_lvts_parse_devinfo(const u32 *tag, size_t nwords,
			      u32 out_w[TITAN2_LVTS_FUSE_WORDS])
{
	u32 count;
	int i;

	if (!tag || !out_w || nwords < 2)
		return -1;
	count = tag[0];
	if (count > 400U || count <= (0x1d8U / 4U) || nwords < (size_t)count + 1U)
		return -1;
	/* lvts_e_data1 is 12 words at 0x1ac; lvts_e_data2 starts at 0x140. */
	for (i = 0; i < 12; i++)
		out_w[i] = tag[1U + 0x1acU / 4U + (u32)i];
	out_w[12] = tag[1U + 0x140U / 4U];
	return 0;
}

void titan2_lvts_compute_cal(const u32 w[TITAN2_LVTS_FUSE_WORDS],
			     struct titan2_lvts_cal *cal)
{
	bool nonzero = false;
	int i;

	cal->golden = (int)(w[0] & 0xffU);
	for (i = 0; i < TITAN2_LVTS_NSENSORS; i++) {
		if (titan2_lvts_sensor_count(w, i) != 0)
			nonzero = true;
	}
	if (!cal->golden && !(w[0] & 0xff00U) && !nonzero)
		cal->golden = 60;
	for (i = 0; i < TITAN2_LVTS_NSENSORS; i++) {
		u32 cnt = nonzero ? titan2_lvts_sensor_count(w, i) : 14437U;

		cal->coef[i] = titan2_lvts_coef_from_count(cnt);
	}
}

bool titan2_lvts_check_prottc(const struct titan2_lvts_cal *cal, int tc_idx,
			      u32 have_prottc)
{
	const struct titan2_lvts_tc_desc *tc;
	u32 want = 0;
	int j;

	if (!cal || tc_idx < 0 || tc_idx >= TITAN2_LVTS_GUARDED_TCS)
		return false;
	tc = &titan2_lvts_tcs[tc_idx];
	for (j = 0; j < tc->sensor_count; j++) {
		int s = tc->sensor_start + j;
		u32 raw;

		if (!cal->coef[s])
			continue;
		raw = titan2_lvts_mc_to_raw(cal->coef[s], 119000, cal->golden);
		if (raw > want)
			want = raw;
	}
	return want != 0 && have_prottc + 2U >= want && have_prottc <= want + 2U;
}

bool titan2_mcupm_check_dvfs(u32 scaling, u32 hw0, u32 hw1, u32 lut0_top,
			     u32 lut1_top)
{
	return scaling != 0 &&
	       (hw0 & 3U) == 3U &&
	       (hw1 & 3U) == 3U &&
	       (lut0_top & 0xfffU) == 2000U &&
	       (lut1_top & 0xfffU) == 2500U;
}

u32 titan2_mcupm_select_lut_khz(const u32 *lut, int count, u32 want_khz)
{
	u32 prev = 0;
	u32 best = 0;
	int i;

	if (!lut || count <= 0)
		return 0;
	for (i = 0; i < count; i++) {
		u32 mhz = lut[i] & 0xfffU;

		if (!mhz || mhz == prev)
			break;
		best = mhz * 1000U;
		if (best <= want_khz)
			break;
		prev = mhz;
	}
	return best;
}

bool titan2_mcupm_write_allowed(u32 page0_off)
{
	return page0_off == TITAN2_DVFS_PERF0_OFF ||
	       page0_off == TITAN2_DVFS_PERF1_OFF;
}
