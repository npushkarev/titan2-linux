// SPDX-License-Identifier: GPL-2.0-only
/* Offline ASan/UBSan tests for Hynitron CST92xx rear touch protocol decoder. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "cst92-core.h"

static void test_live_info_bytes(void)
{
	/* Captured from Titan 2 rear touch @ 0x5a on I2C2 (2026-12-15). */
	const u8 d1fc[4] = { 0x30, 0x75, 0xcb, 0xcb };
	const u8 d1f8[4] = { 0x9a, 0x01, 0xf6, 0x01 };
	const u8 d204[4] = { 0x1c, 0x65, 0x6e, 0x91 };
	const u8 d208[4] = { 0x06, 0x00, 0x00, 0x01 };
	struct cst92_info info;

	assert(cst92_decode_info(d1fc, d1f8, d204, d208, &info) == 0);
	assert(info.checkcode == 0xcbcb7530u);
	assert(info.max_x == 410u);
	assert(info.max_y == 502u);
	assert(info.chip_id == 0x916e651cu);
	assert(info.fw_version == 0x01000006u);
}

static void test_info_rejects_bad_magic_and_missing_fw(void)
{
	const u8 bad_chk[4] = { 0x00, 0x00, 0x00, 0x00 };
	const u8 good_chk[4] = { 0x30, 0x75, 0xcb, 0xcb };
	const u8 res[4] = { 0x9a, 0x01, 0xf6, 0x01 };
	const u8 chip[4] = { 0x1c, 0x65, 0x6e, 0x91 };
	const u8 bad_fw[4] = { 0xa5, 0xa5, 0xa5, 0xa5 };
	const u8 good_fw[4] = { 0x06, 0x00, 0x00, 0x01 };
	struct cst92_info info;

	assert(cst92_decode_info(bad_chk, res, chip, good_fw, &info) == -ENODEV);
	assert(cst92_decode_info(good_chk, res, chip, bad_fw, &info) == -ENODEV);
}

static void test_single_and_dual_touch_reports(void)
{
	/* Finger 0 at (205=0x0cd, 251=0x0fb), sw=0x06, pressure=42. */
	u8 one[CST92_REPORT_LEN] = {
		0x06, 0x0c, 0x0f, 0xdb, 42, 0x01, 0xab,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	};
	/* Two fingers: slot 0 at (100=0x064, 200=0x0c8), slot 1 at (400=0x190, 500=0x1f4). */
	u8 two[CST92_REPORT_LEN] = {
		0x06, 0x06, 0x0c, 0x48, 30, 0x02, 0xab,
		0x16, 0x19, 0x1f, 0x04, 55, 0xab
	};
	/* Release: slot 0 sw=0x00. */
	u8 up[CST92_REPORT_LEN] = {
		0x00, 0x0c, 0x0f, 0xdb, 0, 0x01, 0xab,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	};
	struct cst92_frame f;

	assert(cst92_decode_report(one, 410, 502, &f) == 0);
	assert(f.count == 1 && f.slot[0].active && !f.slot[1].active);
	assert(f.slot[0].x == 205 && f.slot[0].y == 251 && f.slot[0].pressure == 42);

	assert(cst92_decode_report(two, 410, 502, &f) == 0);
	assert(f.count == 2 && f.slot[0].active && f.slot[1].active);
	assert(f.slot[0].x == 100 && f.slot[0].y == 200 && f.slot[0].pressure == 30);
	assert(f.slot[1].x == 400 && f.slot[1].y == 500 && f.slot[1].pressure == 55);

	assert(cst92_decode_report(up, 410, 502, &f) == 0);
	assert(f.count == 1 && !f.slot[0].active && !f.slot[1].active);
}

static void test_malformed_reports_rejected(void)
{
	u8 bad_chk[CST92_REPORT_LEN] = { 0x06, 0, 0, 0, 10, 1, 0x00, 0, 0, 0, 0, 0, 0 };
	u8 bad_cnt[CST92_REPORT_LEN] = { 0x06, 0, 0, 0, 10, 5, 0xab, 0, 0, 0, 0, 0, 0xab };
	u8 bad_chk2[CST92_REPORT_LEN] = { 0x06, 0, 0, 0, 10, 2, 0xab, 0x16, 0, 0, 0, 10, 0x00 };
	u8 bad_slot[CST92_REPORT_LEN] = { 0x36, 0, 0, 0, 10, 1, 0xab, 0, 0, 0, 0, 0, 0 };
	struct cst92_frame f;

	assert(cst92_decode_report(bad_chk, 410, 502, &f) == -EPROTO);
	assert(cst92_decode_report(bad_cnt, 410, 502, &f) == -EPROTO);
	assert(cst92_decode_report(bad_chk2, 410, 502, &f) == -EPROTO);
	assert(cst92_decode_report(bad_slot, 410, 502, &f) == -EPROTO);
}

int main(void)
{
	test_live_info_bytes();
	test_info_rejects_bad_magic_and_missing_fw();
	test_single_and_dual_touch_reports();
	test_malformed_reports_rejected();
	puts("PASS: cst92-core host tests");
	return 0;
}
