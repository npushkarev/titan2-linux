/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6375_CHG_CORE_H
#define MT6375_CHG_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
#endif

#define MT6375_I2C_ADDR		0x34U
#define MT6375_DEV_INFO_MASK	0xf0U
#define MT6375_DEV_INFO_ID	0x70U

/* MT6375 PMU bank 1 (0x34) charger registers */
#define MT6375_REG_DEV_INFO	0x00U
#define MT6375_REG_TOP1		0x20U
#define MT6375_REG_AICR		0x22U
#define MT6375_REG_MIVR		0x23U
#define MT6375_REG_VCHG		0x25U
#define MT6375_REG_ICHG		0x26U
#define MT6375_REG_EOC		0x28U
#define MT6375_REG_STAT		0x34U
#define MT6375_REG_BC12_STAT	0x51U

/* MT6375 ADC registers (bank 1 = 0x34) */
#define MT6375_REG_ADC_CFG3	0xa6U
#define MT6375_REG_ADC_CH1RPTH	0xaaU
#define MT6375_ADC_CH_VBUS	1U
#define MT6375_ADC_CH_VSYS	3U
#define MT6375_ADC_CH_VBAT	4U
#define MT6375_ADC_CH_IBUS	5U
#define MT6375_ADC_CH_IBAT	6U
#define MT6375_ADC_CH_TEMP_JC	8U

/* MT6375 IRQ status (W1C), live status, and mask (1=masked) banks */
#define MT6375_IRQ_BANKS	16U
#define MT6375_REG_IRQ_STA0	0xd0U
#define MT6375_REG_STAT0	0xe0U
#define MT6375_REG_IRQ_MSK0	0xf0U

/* Verified charger interrupt bits (titan2-vendor.dts mt6375_chg) */
#define MT6375_IRQ0_PWR_RDY	(1U << 0)
#define MT6375_IRQ0_DETACH	(1U << 1)
#define MT6375_IRQ0_IEOC	(1U << 6)
#define MT6375_IRQ1_VBUS_OV	(1U << 0)
#define MT6375_IRQ1_CHG_TOUT	(1U << 3)
#define MT6375_IRQ2_WDT		(1U << 7)
#define MT6375_IRQ3_BC12_DN	(1U << 7)

#define MT6375_EOC_TERMINATE	0x02U
#define MT6375_STAT0_PWR_RDY	0x01U

/* BC1.2 port types in BC12_STAT[3:0] */
#define MT6375_BC12_NONE	0U
#define MT6375_BC12_SDP		13U
#define MT6375_BC12_CDP		14U
#define MT6375_BC12_DCP		15U

/* Charger states in STAT[3:0] */
#define MT6375_CHG_SLEEP	0U
#define MT6375_CHG_READY	1U
#define MT6375_CHG_TRICKLE	2U
#define MT6375_CHG_PRE		3U
#define MT6375_CHG_FAST		4U
#define MT6375_CHG_EOC		5U
#define MT6375_CHG_BG		6U
#define MT6375_CHG_DONE		7U
#define MT6375_CHG_FAULT	8U
#define MT6375_CHG_OTG		15U

/* Policy limits (identical to titan2-chargerd) */
#define MT6375_CV_MV		4450U
#define MT6375_BOOT_MA		500U
#define MT6375_DEFAULT_MA	1200U
#define MT6375_SDP_MA		1200U
#define MT6375_CDP_MA		1500U
#define MT6375_DCP_MA		2000U
#define MT6375_WARM_CAP_MA	1500U
#define MT6375_MAX_AICR_MA	2600U
#define MT6375_MAX_ICHG_MA	2600U
#define MT6375_COLD_DC		20
#define MT6375_WARM_STEP_DC	420
#define MT6375_WARM_DC		450

struct mt6375_chg_regs {
	u8 top1;
	u8 aicr;
	u8 mivr;
	u8 vchg;
	u8 ichg;
	u8 eoc;
	u8 stat;
	u8 bc12;
	u8 stat0;
};

struct mt6375_chg_plan {
	u8 aicr;
	u8 vchg;
	u8 ichg;
	u8 eoc;
	u32 aicr_ma;
	u32 ichg_ma;
	u32 cv_mv;
};

struct mt6375_chg_policy_in {
	bool has_temp;
	s32 temp_dc;
	u32 typec_rp_ma;
	u32 pd_mv;
	u32 pd_ma;
};

struct mt6375_adc_sample {
	s32 vbus_mv;
	s32 vsys_mv;
	s32 vbat_mv;
	s32 ibus_ma;
	s32 ibat_ma;
	s32 temp_jc_c;
};

bool mt6375_chg_write_allowed(u8 reg);
int mt6375_aicr_code(u32 ma);
int mt6375_ichg_code(u32 ma);
int mt6375_cv_code(u32 mv);
u32 mt6375_decode_aicr_ma(u8 reg);
u32 mt6375_decode_ichg_ma(u8 reg);
u32 mt6375_decode_cv_mv(u8 reg);
void mt6375_chg_compute_plan(const struct mt6375_chg_regs *regs,
			     const struct mt6375_chg_policy_in *in,
			     struct mt6375_chg_plan *out);
void mt6375_chg_build_irq_mask(u8 mask[MT6375_IRQ_BANKS]);
s32 mt6375_adc_scale(u8 cid, u16 raw);
const char *mt6375_port_name(u8 bc12_stat);
const char *mt6375_state_name(u8 stat);

#endif /* MT6375_CHG_CORE_H */
