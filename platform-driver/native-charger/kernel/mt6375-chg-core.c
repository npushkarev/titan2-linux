// SPDX-License-Identifier: GPL-2.0-only
#include "mt6375-chg-core.h"

/*
 * Strict write allowlist for MT6375 PMU bank 1 (0x34):
 *  - 0x22 (AICR), 0x25 (VCHG), 0x26 (ICHG), 0x28 (EOC)
 *  - 0xa6 (ADC_CFG3 oneshot trigger)
 *  - 0xd0..0xdf (IRQ status W1C acknowledge)
 *  - 0xf0..0xff (IRQ mask)
 *
 * Never allows writing TOP1 (0x20: charge enable / OTG / power path),
 * safety timers, or watchdog control registers.
 */
bool mt6375_chg_write_allowed(u8 reg)
{
	if (reg == MT6375_REG_AICR || reg == MT6375_REG_VCHG ||
	    reg == MT6375_REG_ICHG || reg == MT6375_REG_EOC ||
	    reg == MT6375_REG_ADC_CFG3)
		return true;
	if (reg >= MT6375_REG_IRQ_STA0 &&
	    reg < MT6375_REG_IRQ_STA0 + MT6375_IRQ_BANKS)
		return true;
	if (reg >= MT6375_REG_IRQ_MSK0)
		return true;
	return false;
}

int mt6375_aicr_code(u32 ma)
{
	if (ma < 100U || ma > 3225U || ((ma - 100U) % 25U) != 0U)
		return -EINVAL;
	return (int)((ma - 100U) / 25U + 2U);
}

int mt6375_ichg_code(u32 ma)
{
	if (ma < 300U || ma > 2600U || ((ma - 300U) % 50U) != 0U)
		return -EINVAL;
	return (int)((ma - 300U) / 50U + 6U);
}

int mt6375_cv_code(u32 mv)
{
	if (mv < 3900U || mv > 4450U || ((mv - 3900U) % 10U) != 0U)
		return -EINVAL;
	return (int)((mv - 3900U) / 10U);
}

u32 mt6375_decode_aicr_ma(u8 reg)
{
	u32 code = reg & 0x7fU;

	if (code < 2U)
		return 100U;
	return 100U + 25U * (code - 2U);
}

u32 mt6375_decode_ichg_ma(u8 reg)
{
	u32 code = reg & 0x3fU;

	if (code < 6U)
		return 300U;
	return 300U + 50U * (code - 6U);
}

u32 mt6375_decode_cv_mv(u8 reg)
{
	return 3900U + 10U * (u32)(reg & 0x7fU);
}

static u32 quantize_u32(u32 val, u32 step, u32 lo, u32 hi)
{
	u32 clamped = val < lo ? lo : (val > hi ? hi : val);

	return lo + ((clamped - lo) / step) * step;
}

void mt6375_chg_compute_plan(const struct mt6375_chg_regs *regs,
			     const struct mt6375_chg_policy_in *in,
			     struct mt6375_chg_plan *out)
{
	u8 port = regs->bc12 & 0x0fU;
	bool present = (regs->stat0 & MT6375_STAT0_PWR_RDY) != 0U;
	u32 aicr_ma, ichg_ma;

	switch (port) {
	case MT6375_BC12_SDP:
		aicr_ma = MT6375_SDP_MA;
		ichg_ma = MT6375_SDP_MA;
		break;
	case MT6375_BC12_CDP:
		aicr_ma = MT6375_CDP_MA;
		ichg_ma = MT6375_CDP_MA;
		break;
	case MT6375_BC12_DCP:
		aicr_ma = MT6375_DCP_MA;
		ichg_ma = MT6375_DCP_MA;
		break;
	default:
		aicr_ma = MT6375_DEFAULT_MA;
		ichg_ma = MT6375_DEFAULT_MA;
		break;
	}

	if (in->pd_mv > 0U && in->pd_ma > 0U) {
		u32 est_ichg;

		aicr_ma = quantize_u32(in->pd_ma, 25U, MT6375_BOOT_MA, MT6375_MAX_AICR_MA);
		est_ichg = (u32)(((unsigned long long)in->pd_mv * in->pd_ma) / 4500ULL);
		if (est_ichg < aicr_ma)
			est_ichg = aicr_ma;
		ichg_ma = quantize_u32(est_ichg, 50U, MT6375_BOOT_MA, MT6375_MAX_ICHG_MA);
	} else if (in->typec_rp_ma >= 3000U) {
		if (aicr_ma < MT6375_MAX_AICR_MA)
			aicr_ma = MT6375_MAX_AICR_MA;
		if (ichg_ma < MT6375_MAX_ICHG_MA)
			ichg_ma = MT6375_MAX_ICHG_MA;
	} else if (in->typec_rp_ma >= 1500U) {
		if (aicr_ma < 1500U)
			aicr_ma = 1500U;
		if (ichg_ma < 1500U)
			ichg_ma = 1500U;
	}

	if (!in->has_temp || in->temp_dc < MT6375_COLD_DC || in->temp_dc > MT6375_WARM_DC) {
		aicr_ma = MT6375_BOOT_MA;
		ichg_ma = MT6375_BOOT_MA;
	} else if (in->temp_dc > MT6375_WARM_STEP_DC) {
		if (aicr_ma > MT6375_WARM_CAP_MA)
			aicr_ma = MT6375_WARM_CAP_MA;
		if (ichg_ma > MT6375_WARM_CAP_MA)
			ichg_ma = MT6375_WARM_CAP_MA;
	}

	if (!present) {
		aicr_ma = MT6375_BOOT_MA;
		ichg_ma = MT6375_BOOT_MA;
	}

	out->aicr_ma = aicr_ma;
	out->ichg_ma = ichg_ma;
	out->cv_mv = MT6375_CV_MV;
	out->aicr = (u8)((regs->aicr & ~0x7fU) | (u8)mt6375_aicr_code(aicr_ma));
	out->ichg = (u8)((regs->ichg & ~0x3fU) | (u8)mt6375_ichg_code(ichg_ma));
	out->vchg = (u8)((regs->vchg & ~0x7fU) | (u8)mt6375_cv_code(MT6375_CV_MV));
	out->eoc = (u8)(regs->eoc | MT6375_EOC_TERMINATE);
}

/* Unmask strictly charger events; mask all other banks (including LK's stray GM30 bit 104). */
void mt6375_chg_build_irq_mask(u8 mask[MT6375_IRQ_BANKS])
{
	unsigned int i;

	for (i = 0; i < MT6375_IRQ_BANKS; i++)
		mask[i] = 0xffU;
	mask[0] = (u8)~(MT6375_IRQ0_PWR_RDY | MT6375_IRQ0_DETACH | MT6375_IRQ0_IEOC);
	mask[1] = (u8)~(MT6375_IRQ1_VBUS_OV | MT6375_IRQ1_CHG_TOUT);
	mask[2] = (u8)~MT6375_IRQ2_WDT;
	mask[3] = (u8)~MT6375_IRQ3_BC12_DN;
}

s32 mt6375_adc_scale(u8 cid, u16 raw)
{
	switch (cid) {
	case MT6375_ADC_CH_VBUS:
		return (s32)(((unsigned long long)raw * 6250ULL + 500ULL) / 1000ULL);
	case MT6375_ADC_CH_VSYS:
	case MT6375_ADC_CH_VBAT:
		return (s32)(((unsigned long long)raw * 1250ULL + 500ULL) / 1000ULL);
	case MT6375_ADC_CH_IBUS:
	case MT6375_ADC_CH_IBAT:
		return (s32)(((unsigned long long)raw * 2500ULL + 500ULL) / 1000ULL);
	case MT6375_ADC_CH_TEMP_JC:
		return (s32)raw - 56;
	default:
		return 0;
	}
}

const char *mt6375_port_name(u8 bc12_stat)
{
	switch (bc12_stat & 0x0fU) {
	case MT6375_BC12_NONE:
		return "none";
	case MT6375_BC12_SDP:
		return "SDP";
	case MT6375_BC12_CDP:
		return "CDP";
	case MT6375_BC12_DCP:
		return "DCP";
	default:
		return "adapter";
	}
}

const char *mt6375_state_name(u8 stat)
{
	switch (stat & 0x0fU) {
	case MT6375_CHG_SLEEP:
		return "sleep";
	case MT6375_CHG_READY:
		return "ready";
	case MT6375_CHG_TRICKLE:
		return "trickle";
	case MT6375_CHG_PRE:
		return "pre-charge";
	case MT6375_CHG_FAST:
		return "fast charge";
	case MT6375_CHG_EOC:
		return "end of charge";
	case MT6375_CHG_BG:
		return "background charge";
	case MT6375_CHG_DONE:
		return "done";
	case MT6375_CHG_FAULT:
		return "fault";
	case MT6375_CHG_OTG:
		return "OTG";
	default:
		return "unknown";
	}
}
