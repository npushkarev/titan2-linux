/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal MediaTek I2C timing helper. This is kernel-internal API; it does
 * not define a userspace interface.
 */
#ifndef MTK_I2C_TIMING_V2_H
#define MTK_I2C_TIMING_V2_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef u16 mtk_i2c_u16;
typedef u32 mtk_i2c_u32;
typedef u64 mtk_i2c_u64;
#else
#include <stdint.h>
typedef uint16_t mtk_i2c_u16;
typedef uint32_t mtk_i2c_u32;
typedef uint64_t mtk_i2c_u64;
#endif

/**
 * struct mtk_i2c_timing_v2 - packed MT6989/MT6878 timing registers
 * @timing: value for the controller TIMING register
 * @ltiming: value for the controller LTIMING register
 * @hs: value for the controller HS register
 * @ext_conf: value for the controller EXT_CONF register
 * @sda_timing: value for the controller SDA_TIMING register
 * @clock_div: encoded inter-clock divider for CLOCK_DIV
 * @clock_divisor: selected divider (1..32), for diagnostics/tests
 * @base_rate_ceiling_hz: conservative integer upper bound before EXT_CONF
 *
 * EXT_CONF adds low-period extension on this profile, so the actual SCL rate
 * must not exceed @base_rate_ceiling_hz. The helper rejects a candidate if
 * even this unextended upper bound exceeds the requested rate.
 */
struct mtk_i2c_timing_v2 {
	mtk_i2c_u16 timing;
	mtk_i2c_u16 ltiming;
	mtk_i2c_u16 hs;
	mtk_i2c_u16 ext_conf;
	mtk_i2c_u16 sda_timing;
	mtk_i2c_u16 clock_div;
	mtk_i2c_u32 clock_divisor;
	mtk_i2c_u32 base_rate_ceiling_hz;
};

/* Supports ordinary standard/fast/fast-plus I2C from 100 kHz through 1 MHz. */
int mtk_i2c_timing_v2_calculate(mtk_i2c_u32 parent_rate_hz,
				mtk_i2c_u32 requested_rate_hz,
				struct mtk_i2c_timing_v2 *result);

#endif /* MTK_I2C_TIMING_V2_H */
