// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mt6375-chg-core.h"

static void test_write_allowlist(void)
{
	unsigned int r;

	assert(mt6375_chg_write_allowed(MT6375_REG_AICR));
	assert(mt6375_chg_write_allowed(MT6375_REG_VCHG));
	assert(mt6375_chg_write_allowed(MT6375_REG_ICHG));
	assert(mt6375_chg_write_allowed(MT6375_REG_EOC));
	assert(mt6375_chg_write_allowed(MT6375_REG_ADC_CFG3));
	for (r = MT6375_REG_IRQ_STA0; r < MT6375_REG_IRQ_STA0 + MT6375_IRQ_BANKS; r++)
		assert(mt6375_chg_write_allowed((u8)r));
	for (r = MT6375_REG_IRQ_MSK0; r < MT6375_REG_IRQ_MSK0 + MT6375_IRQ_BANKS; r++)
		assert(mt6375_chg_write_allowed((u8)r));

	/* Must NEVER allow writing charge enable/OTG/power path, MIVR, timers, or status. */
	assert(!mt6375_chg_write_allowed(MT6375_REG_DEV_INFO));
	assert(!mt6375_chg_write_allowed(MT6375_REG_TOP1));
	assert(!mt6375_chg_write_allowed(MT6375_REG_MIVR));
	assert(!mt6375_chg_write_allowed(MT6375_REG_STAT));
	assert(!mt6375_chg_write_allowed(MT6375_REG_BC12_STAT));
	assert(!mt6375_chg_write_allowed(MT6375_REG_STAT0));
}

static void test_encoding_and_decoding(void)
{
	assert(mt6375_aicr_code(500) == 18);
	assert(mt6375_aicr_code(2600) == 102);
	assert(mt6375_aicr_code(501) == -EINVAL);
	assert(mt6375_decode_aicr_ma((u8)mt6375_aicr_code(2600)) == 2600);

	assert(mt6375_ichg_code(500) == 10);
	assert(mt6375_ichg_code(2600) == 52);
	assert(mt6375_ichg_code(2650) == -EINVAL);
	assert(mt6375_decode_ichg_ma((u8)mt6375_ichg_code(2000)) == 2000);

	assert(mt6375_cv_code(4450) == 55);
	assert(mt6375_cv_code(4460) == -EINVAL);
	assert(mt6375_decode_cv_mv((u8)mt6375_cv_code(4450)) == 4450);
}

static void test_policy_planning(void)
{
	struct mt6375_chg_regs regs = {
		.top1 = 0x01,
		.aicr = 0x80 | 18, /* preserve bit 7 */
		.vchg = 0x80 | 55, /* preserve bit 7 */
		.ichg = 0xc0 | 10, /* preserve bits 7:6 */
		.eoc = 0x00,
		.stat = MT6375_CHG_FAST,
		.bc12 = MT6375_BC12_SDP,
		.stat0 = MT6375_STAT0_PWR_RDY,
	};
	struct mt6375_chg_policy_in in = { .has_temp = true, .temp_dc = 300 };
	struct mt6375_chg_plan plan;

	/* SDP -> 1200/1200, upper bits preserved, EOC terminate set */
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 1200 && plan.ichg_ma == 1200 && plan.cv_mv == 4450);
	assert((plan.aicr & 0x80U) == 0x80U);
	assert((plan.ichg & 0xc0U) == 0xc0U);
	assert((plan.vchg & 0x80U) == 0x80U);
	assert((plan.eoc & MT6375_EOC_TERMINATE) == MT6375_EOC_TERMINATE);

	/* Type-C 3.0A raises to 2600/2600 */
	in.typec_rp_ma = 3000;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 2600 && plan.ichg_ma == 2600);

	/* USB-PD 9V/2A: aicr=2000, ichg=min(2600, 9000*2000/4500)=2600 */
	in.pd_mv = 9000;
	in.pd_ma = 2000;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 2000 && plan.ichg_ma == 2600);

	/* Warm step-down (>42 C) caps to 1500/1500 */
	in.temp_dc = 430;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 1500 && plan.ichg_ma == 1500);

	/* Too warm (>45 C) or missing temp drops to 500/500 */
	in.temp_dc = 460;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 500 && plan.ichg_ma == 500);
	in.has_temp = false;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 500 && plan.ichg_ma == 500);

	/* Detach forces 500/500 */
	in.has_temp = true;
	in.temp_dc = 250;
	regs.stat0 = 0;
	mt6375_chg_compute_plan(&regs, &in, &plan);
	assert(plan.aicr_ma == 500 && plan.ichg_ma == 500);
}

static void test_irq_mask_and_adc(void)
{
	u8 mask[MT6375_IRQ_BANKS];
	unsigned int i;

	mt6375_chg_build_irq_mask(mask);
	assert((mask[0] & MT6375_IRQ0_PWR_RDY) == 0);
	assert((mask[0] & MT6375_IRQ0_DETACH) == 0);
	assert((mask[3] & MT6375_IRQ3_BC12_DN) == 0);
	/* GM30 bit 104 (byte 13 bit 0) MUST stay masked so INTB cannot storm. */
	for (i = 4; i < MT6375_IRQ_BANKS; i++)
		assert(mask[i] == 0xffU);

	assert(mt6375_adc_scale(MT6375_ADC_CH_VBUS, 800) == 5000);
	assert(mt6375_adc_scale(MT6375_ADC_CH_VBAT, 3560) == 4450);
	assert(mt6375_adc_scale(MT6375_ADC_CH_IBUS, 400) == 1000);
	assert(mt6375_adc_scale(MT6375_ADC_CH_TEMP_JC, 88) == 32);
	assert(strcmp(mt6375_port_name(MT6375_BC12_DCP), "DCP") == 0);
	assert(strcmp(mt6375_state_name(MT6375_CHG_DONE), "done") == 0);
}

int main(void)
{
	test_write_allowlist();
	test_encoding_and_decoding();
	test_policy_planning();
	test_irq_mask_and_adc();
	puts("PASS: mt6375-chg-core host tests");
	return 0;
}
