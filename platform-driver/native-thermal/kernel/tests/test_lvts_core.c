// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lvts-core.h"

static void test_coef_and_roundtrip(void)
{
	int coef = titan2_lvts_coef_from_count(14437);
	u32 raw;
	int mc;

	assert(coef == 219960);
	assert(titan2_lvts_coef_from_count(0) == 0);
	assert(titan2_lvts_coef_from_count(15340) == 0);
	assert(titan2_lvts_coef_from_count(15339) > 0);

	raw = titan2_lvts_mc_to_raw(coef, 119000, 100);
	assert(raw > 0);
	mc = titan2_lvts_raw_to_mc(coef, raw, 100);
	assert(mc >= 118900 && mc <= 119100);

	assert(titan2_lvts_raw_to_mc(0, raw, 100) == 0);
	assert(titan2_lvts_raw_to_mc(coef, 0, 100) == 0);
	assert(titan2_lvts_mc_to_raw(0, 50000, 100) == 0);
}

static void test_devinfo_and_calibration(void)
{
	u32 tag[200];
	u32 w[TITAN2_LVTS_FUSE_WORDS];
	struct titan2_lvts_cal cal;
	u32 expected_raw;
	int i;

	memset(tag, 0, sizeof(tag));
	assert(titan2_lvts_parse_devinfo(tag, 2, w) == -1);

	tag[0] = 150;
	tag[1 + 0x1ac / 4] = 100; /* golden = 50.0 C */
	for (i = 1; i < 12; i++)
		tag[1 + 0x1ac / 4 + i] = (14437U << 16) | 14437U;
	tag[1 + 0x140 / 4] = (14437U << 16) | 14437U;

	assert(titan2_lvts_parse_devinfo(tag, 200, w) == 0);
	titan2_lvts_compute_cal(w, &cal);
	assert(cal.golden == 100);
	for (i = 0; i < TITAN2_LVTS_NSENSORS; i++)
		assert(cal.coef[i] == 219960);

	expected_raw = titan2_lvts_mc_to_raw(219960, 119000, 100);
	assert(titan2_lvts_check_prottc(&cal, 0, expected_raw));
	assert(titan2_lvts_check_prottc(&cal, 0, expected_raw + 2));
	assert(titan2_lvts_check_prottc(&cal, 0, expected_raw - 2));
	assert(!titan2_lvts_check_prottc(&cal, 0, expected_raw + 3));
	assert(!titan2_lvts_check_prottc(&cal, TITAN2_LVTS_GUARDED_TCS, expected_raw));

	/* Unfused fallback: golden defaults to 60 and counts to 14437. */
	memset(w, 0, sizeof(w));
	titan2_lvts_compute_cal(w, &cal);
	assert(cal.golden == 60);
	assert(cal.coef[0] == 219960);
}

static void test_mcupm_lut_and_allowlist(void)
{
	const u32 lut_a78[] = { 2500, 2000, 1800, 1400, 800, 600, 600 };

	assert(titan2_mcupm_check_dvfs(1, 3, 3, 2000, 2500));
	assert(!titan2_mcupm_check_dvfs(0, 3, 3, 2000, 2500));
	assert(!titan2_mcupm_check_dvfs(1, 1, 3, 2000, 2500));
	assert(!titan2_mcupm_check_dvfs(1, 3, 3, 1900, 2500));

	assert(titan2_mcupm_select_lut_khz(lut_a78, 7, 2500000) == 2500000);
	assert(titan2_mcupm_select_lut_khz(lut_a78, 7, 1900000) == 1800000);
	assert(titan2_mcupm_select_lut_khz(lut_a78, 7, 500000) == 600000);

	assert(titan2_mcupm_write_allowed(TITAN2_DVFS_PERF0_OFF));
	assert(titan2_mcupm_write_allowed(TITAN2_DVFS_PERF1_OFF));
	assert(!titan2_mcupm_write_allowed(TITAN2_DVFS_ENABLE1_OFF));
	assert(!titan2_mcupm_write_allowed(TITAN2_DVFS_LUT0_OFF));
	assert(!titan2_mcupm_write_allowed(0));
}

int main(void)
{
	test_coef_and_roundtrip();
	test_devinfo_and_calibration();
	test_mcupm_lut_and_allowlist();
	puts("test_lvts_core: PASS");
	return 0;
}
