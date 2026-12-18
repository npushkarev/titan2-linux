// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014 MediaTek Inc. Algorithm adapted from its GPL-2.0-only
 * MT6989 I2C implementation; see the pinned source and local delta in
 * contract.json.
 *
 * MT6878/MT6989 ordinary-I2C timing calculation.
 *
 * The arithmetic follows the GPL-2.0-only MediaTek implementation pinned in
 * contract.json. The helper is isolated from its Android platform glue and
 * adds a rate-ceiling guard before returning a register tuple.
 */
#include "mtk-i2c-timing-v2.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

/* MediaTek source constants used by the speed_ver=1 low-speed path. */
#define MTK_I2C_STANDARD_HZ       100000U
#define MTK_I2C_FAST_PLUS_HZ     1000000U
#define MTK_I2C_MAX_STEP          64U
#define MTK_I2C_MAX_SAMPLE         8U
#define MTK_I2C_MAX_CLOCK_DIV     32U
#define MTK_I2C_MAX_LOW_EXT      255U
#define MTK_I2C_LOW_DUTY          45U
#define MTK_I2C_DUTY_DIFF_TENTHS  40U

struct mtk_i2c_mul_pair {
	mtk_i2c_u32 sample;
	mtk_i2c_u32 step;
};

/*
 * Match MediaTek's factor selection: choose the first exact factorization
 * whose sample is <= 8 and step is <= the supplied maximum.
 */
static int mtk_i2c_calculate_mul(mtk_i2c_u32 max_step,
				 mtk_i2c_u32 product,
				 struct mtk_i2c_mul_pair *pair)
{
	mtk_i2c_u32 sample;

	if (!product || product > max_step * MTK_I2C_MAX_SAMPLE)
		return -EINVAL;

	for (sample = 1; sample <= MTK_I2C_MAX_SAMPLE; sample++) {
		mtk_i2c_u32 step = product / sample;

		if (step < sample)
			break;
		if (product % sample == 0 && step <= max_step) {
			pair->sample = sample;
			pair->step = step;
			return 0;
		}
	}

	return -EINVAL;
}

/*
 * Split a period multiplier into high/low products close to the vendor's
 * 45/55 duty-cycle target. Product totals are preserved exactly.
 */
static int mtk_i2c_calculate_speed_v2(mtk_i2c_u32 best_mul,
				      struct mtk_i2c_mul_pair *high,
				      struct mtk_i2c_mul_pair *low)
{
	mtk_i2c_u32 half = (best_mul + 1) / 2;
	mtk_i2c_u32 best_high = best_mul * MTK_I2C_LOW_DUTY / 100;
	mtk_i2c_u32 best_low = best_mul - best_high;
	mtk_i2c_u32 cyc;

	for (cyc = 0; best_high + cyc <= half; cyc++) {
		mtk_i2c_u32 high_add = best_high + cyc;
		mtk_i2c_u32 low_sub;
		mtk_i2c_u32 high_sub;
		mtk_i2c_u32 low_add;

		if (best_low > cyc) {
			low_sub = best_low - cyc;
			if (high_add >= 2 && low_sub >= 2 &&
			    high_add * 1000 / best_mul <
				(MTK_I2C_LOW_DUTY * 10 +
				 MTK_I2C_DUTY_DIFF_TENTHS) &&
			    !mtk_i2c_calculate_mul(MTK_I2C_MAX_STEP,
						  high_add, high) &&
			    !mtk_i2c_calculate_mul(MTK_I2C_MAX_STEP,
						  low_sub, low))
				return 0;
		}

		if (best_high <= cyc)
			continue;
		high_sub = best_high - cyc;
		low_add = best_low + cyc;
		if (high_sub < 2 || low_add < 2)
			break;
		if (high_sub * 1000 / best_mul <
		    (MTK_I2C_LOW_DUTY * 10 -
		     MTK_I2C_DUTY_DIFF_TENTHS))
			continue;
		if (!mtk_i2c_calculate_mul(MTK_I2C_MAX_STEP, high_sub, high) &&
		    !mtk_i2c_calculate_mul(MTK_I2C_MAX_STEP, low_add, low))
			return 0;
	}

	return -EINVAL;
}

int mtk_i2c_timing_v2_calculate(mtk_i2c_u32 parent_rate_hz,
				mtk_i2c_u32 requested_rate_hz,
				struct mtk_i2c_timing_v2 *result)
{
	mtk_i2c_u32 divider;

	if (!result)
		return -EINVAL;
	*result = (struct mtk_i2c_timing_v2) { 0 };

	if (!parent_rate_hz)
		return -EINVAL;
	if (requested_rate_hz < MTK_I2C_STANDARD_HZ ||
	    requested_rate_hz > MTK_I2C_FAST_PLUS_HZ)
		return -EOPNOTSUPP;

	for (divider = 1; divider <= MTK_I2C_MAX_CLOCK_DIV; divider++) {
		mtk_i2c_u32 target = requested_rate_hz;
		mtk_i2c_u64 ext_denominator;
		mtk_i2c_u64 ext_numerator;
		mtk_i2c_u64 best_denominator;
		mtk_i2c_u64 best_mul;
		mtk_i2c_u64 period;
		mtk_i2c_u64 rate_denominator;
		mtk_i2c_u64 rate_ceiling;
		mtk_i2c_u32 low_ext;
		mtk_i2c_u32 adjusted_target;
		struct mtk_i2c_mul_pair high = { 0 };
		struct mtk_i2c_mul_pair low = { 0 };
		int ret;

		/*
		 * The vendor source evaluates this expression in unsigned-int
		 * arithmetic. Use 64-bit intermediates to avoid wraparound while
		 * preserving its integer division order.
		 */
		ext_denominator = (mtk_i2c_u64)(target / MTK_I2C_STANDARD_HZ) *
				   MTK_I2C_STANDARD_HZ * 10U;
		if (!ext_denominator)
			return -EINVAL;
		ext_numerator = (mtk_i2c_u64)(parent_rate_hz / divider) * 5U;
		low_ext = (mtk_i2c_u32)(ext_numerator / ext_denominator);
		if (low_ext > MTK_I2C_MAX_LOW_EXT)
			continue;

		/*
		 * Preserve the source's integer compensation. Recompute it from
		 * the request for each candidate: the vendor code mutates one local
		 * target across retries, which compounds the correction and can
		 * reject otherwise representable safe dividers.
		 */
		adjusted_target = (target / 100U) *
			(100U - 3U + target / MTK_I2C_STANDARD_HZ);
		if (!adjusted_target)
			return -EINVAL;
		best_denominator = (mtk_i2c_u64)divider * adjusted_target;
		best_mul = parent_rate_hz / best_denominator +
			   (parent_rate_hz % best_denominator != 0) + 1U;
		if (!best_mul || best_mul > MTK_I2C_MAX_STEP *
					       MTK_I2C_MAX_SAMPLE)
			continue;

		ret = mtk_i2c_calculate_speed_v2((mtk_i2c_u32)best_mul,
						 &high, &low);
		if (ret)
			continue;

		period = (mtk_i2c_u64)high.sample * high.step +
			 (mtk_i2c_u64)low.sample * low.step;
		if (period != best_mul)
			continue;

		/*
		 * EXT_CONF adds low-period time, so the unextended period is a
		 * conservative upper bound. Reject too-fast tuples and try a
		 * larger divider; do not rely on undocumented extension behavior
		 * to bring the bus back under the requested rate.
		 */
		rate_denominator = (mtk_i2c_u64)divider * period;
		rate_ceiling = parent_rate_hz / rate_denominator +
			       (parent_rate_hz % rate_denominator != 0);
		if (rate_ceiling > requested_rate_hz)
			continue;

		if (high.sample < 1 || high.sample > MTK_I2C_MAX_SAMPLE ||
		    low.sample < 1 || low.sample > MTK_I2C_MAX_SAMPLE ||
		    high.step < 1 || high.step > MTK_I2C_MAX_STEP ||
		    low.step < 1 || low.step > MTK_I2C_MAX_STEP ||
		    low_ext > 0xff || divider > 32 || rate_ceiling > 0xffffffffU)
			return -ERANGE;

		result->timing = (mtk_i2c_u16)(((high.sample - 1U) << 8) |
					       (high.step - 1U));
		result->ltiming = (mtk_i2c_u16)(((low.sample - 1U) << 6) |
						(low.step - 1U));
		result->hs = 0;
		result->ext_conf = (mtk_i2c_u16)((low_ext << 8) | 1U);
		result->sda_timing = 0;
		result->clock_div = (mtk_i2c_u16)(((divider - 1U) << 8) |
						  (divider - 1U));
		result->clock_divisor = divider;
		result->base_rate_ceiling_hz = (mtk_i2c_u32)rate_ceiling;
		return 0;
	}

	return -ERANGE;
}
