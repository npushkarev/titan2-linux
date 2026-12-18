/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_LVTS_CORE_H
#define TITAN2_LVTS_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef int64_t s64;
#endif

#define TITAN2_LVTS_NSENSORS		23
#define TITAN2_LVTS_NTCS		7
#define TITAN2_LVTS_GUARDED_TCS		6
#define TITAN2_LVTS_GUARDED_SENSORS	19
#define TITAN2_LVTS_BIG_SENSORS		8
#define TITAN2_LVTS_FUSE_WORDS		13

#define TITAN2_LVTS_BANK_SOC_BASE	0x10315000U
#define TITAN2_LVTS_BANK_CPU_BASE	0x10316000U

#define TITAN2_LVTS_MONCTL0		0x000U
#define TITAN2_LVTS_EDATA0		0x054U
#define TITAN2_LVTS_MSR0		0x090U
#define TITAN2_LVTS_PROTCTL		0x0c0U
#define TITAN2_LVTS_PROTTC		0x0ccU
#define TITAN2_LVTS_SPARE0		0x0f0U

#define TITAN2_DVFS_PAGE0_BASE		0x11b000U
#define TITAN2_DVFS_PAGE1_BASE		0x11c000U

#define TITAN2_DVFS_LUT0_OFF		0xc10U	/* 0x11bc10 */
#define TITAN2_DVFS_PERF0_OFF		0xc98U	/* 0x11bc98 */
#define TITAN2_DVFS_HW0_OFF		0xc9cU	/* 0x11bc9c */
#define TITAN2_DVFS_LUT1_OFF		0xd30U	/* 0x11bd30 */
#define TITAN2_DVFS_ENABLE1_OFF		0xdb4U	/* 0x11bdb4 */
#define TITAN2_DVFS_PERF1_OFF		0xdb8U	/* 0x11bdb8 */
#define TITAN2_DVFS_HW1_OFF		0xdbcU	/* 0x11bdbc */

#define TITAN2_DVFS_SCALING_OFF		0x0ccU	/* 0x11c0cc */
#define TITAN2_DVFS_CUR_KHZ_L_OFF	0xde0U	/* 0x11cde0 */
#define TITAN2_DVFS_CUR_KHZ_B_OFF	0xde4U	/* 0x11cde4 */
#define TITAN2_DVFS_CUR_KHZ_DSU_OFF	0xde8U	/* 0x11cde8 */

#define TITAN2_DVFS_LUT0_MAX		18
#define TITAN2_DVFS_LUT1_MAX		23
#define TITAN2_DVFS_SAFE_A78_KHZ	1400000U
#define TITAN2_DVFS_SAFE_A55_KHZ	1500000U
#define TITAN2_DVFS_MIN_KHZ		400000U
#define TITAN2_DVFS_MAX_A78_KHZ		2500000U
#define TITAN2_DVFS_MAX_A55_KHZ		2000000U

struct titan2_lvts_tc_desc {
	u32 base;
	u8 sensor_start;
	u8 sensor_count;
};

struct titan2_lvts_cal {
	int golden;
	int coef[TITAN2_LVTS_NSENSORS];
};

extern const struct titan2_lvts_tc_desc titan2_lvts_tcs[TITAN2_LVTS_NTCS];
extern const char * const titan2_lvts_names[TITAN2_LVTS_NSENSORS];

int titan2_lvts_coef_from_count(u32 count);
u32 titan2_lvts_sensor_count(const u32 w[TITAN2_LVTS_FUSE_WORDS], int sensor_idx);
int titan2_lvts_raw_to_mc(int coef, u32 raw, int golden);
u32 titan2_lvts_mc_to_raw(int coef, int mc, int golden);
int titan2_lvts_parse_devinfo(const u32 *tag, size_t nwords,
			      u32 out_w[TITAN2_LVTS_FUSE_WORDS]);
void titan2_lvts_compute_cal(const u32 w[TITAN2_LVTS_FUSE_WORDS],
			     struct titan2_lvts_cal *cal);
bool titan2_lvts_check_prottc(const struct titan2_lvts_cal *cal, int tc_idx,
			      u32 have_prottc);
bool titan2_mcupm_check_dvfs(u32 scaling, u32 hw0, u32 hw1, u32 lut0_top,
			     u32 lut1_top);
u32 titan2_mcupm_select_lut_khz(const u32 *lut, int count, u32 want_khz);
bool titan2_mcupm_write_allowed(u32 page0_off);

#endif /* TITAN2_LVTS_CORE_H */
