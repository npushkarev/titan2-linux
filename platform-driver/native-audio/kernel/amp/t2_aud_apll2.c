// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: APLL2 and the audio muxes after it, with no clock provider for them in this kernel.
 *
 * The AFE driver gets NULL clocks, and its calls on them do nothing. That was enough for the codec path, which runs
 * from 26 MHz. The I2S block to the speaker amp runs from APLL2, so these do what the vendor's clock driver would have
 * done under mt6878_apll2_enable(), in its order: PLL, then mux parents. Tables: clk-mt6878.c, clk-pll.c, clk-mux.c.
 * They touch only audio fields, through the SET and CLR registers where the block has them, because the same registers
 * hold other drivers' muxes.
 *
 * LK or the preloader leaves the rate programmed, or not: nothing in the vendor kernel writes it. So this checks it and
 * refuses, with the values in the log, instead of running the I2S block at a wrong rate.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/regmap.h>

int t2_apll2_on(struct regmap *top, struct regmap *apmixed);
void t2_apll2_off(struct regmap *top, struct regmap *apmixed);
void t2_mck_on(struct regmap *top);
void t2_mck_off(struct regmap *top);

#define AP_PLL_CON3 0x00c
#define APLL2_TUNER_EN BIT(1)
#define PLL_EN 0x070
#define PLL_EN_SET 0x074
#define PLL_EN_CLR 0x078
#define APLL2_EN BIT(0)
#define APLL2_CON1 0x34c
#define APLL2_CON2 0x350
#define APLL2_HZ 196608000ULL
#define XTAL_HZ 26000000ULL

#define CLK_CFG_UPDATE1 0x008
#define CFG_SET 4
#define CFG_CLR 8
#define CLK_AUDDIV_0 0x320
#define I2SIN1_MCK_FROM_APLL2 BIT(17)
#define I2SIN1_MCK_OFF BIT(1)

struct t2_mux {
	u16 cfg;
	u8 lsb, mask, pdn, update;
};

static const struct t2_mux mux_aud2 = { 0x0c0, 8, 0x1, 15, 14 };
static const struct t2_mux mux_engen2 = { 0x0b0, 0, 0x3, 7, 9 };
static const struct t2_mux mux_audio_h = { 0x0d0, 16, 0x3, 23, 19 };
#define AUD2_FROM_APLL2 1
#define ENGEN2_FROM_APLL2_D4 2
#define AUDIO_H_FROM_APLL2 3
#define FROM_26M 0

/* mtk_clk_mux_set_parent_setclr_lock(): the update bit only when the parent changes. */
static void mux_select(struct regmap *top, const struct t2_mux *mux, u32 parent)
{
	u32 now = 0;

	regmap_read(top, mux->cfg, &now);
	if (((now >> mux->lsb) & mux->mask) == parent)
		return;
	regmap_write(top, mux->cfg + CFG_CLR, (u32)mux->mask << mux->lsb);
	regmap_write(top, mux->cfg + CFG_SET, parent << mux->lsb);
	regmap_write(top, CLK_CFG_UPDATE1, BIT(mux->update));
}

static void mux_on(struct regmap *top, const struct t2_mux *mux, u32 parent)
{
	regmap_write(top, mux->cfg + CFG_CLR, BIT(mux->pdn));
	mux_select(top, mux, parent);
}

static void mux_off(struct regmap *top, const struct t2_mux *mux)
{
	mux_select(top, mux, FROM_26M);
	regmap_write(top, mux->cfg + CFG_SET, BIT(mux->pdn));
}

int t2_apll2_on(struct regmap *top, struct regmap *apmixed)
{
	u32 con1 = 0, pcw = 0, enabled = 0;
	u64 hz;

	regmap_read(apmixed, APLL2_CON1, &con1);
	regmap_read(apmixed, APLL2_CON2, &pcw);
	hz = (XTAL_HZ * pcw) >> (24 + ((con1 >> 24) & 7));
	if (hz < APLL2_HZ - APLL2_HZ / 200 || hz > APLL2_HZ + APLL2_HZ / 200) {
		pr_err("titan2-audio: APLL2 CON1 %08x PCW %08x gives %llu Hz, not 196.608 MHz. Leaving it off\n",
		       con1, pcw, hz);
		return -EINVAL;
	}
	regmap_write(apmixed, PLL_EN_SET, APLL2_EN);
	regmap_update_bits(apmixed, AP_PLL_CON3, APLL2_TUNER_EN, APLL2_TUNER_EN);
	udelay(20);	/* mtk_pll_setclr_prepare() */
	/* audio_h runs the whole AFE: on a PLL that did not start, the next register access would hang the bus. */
	regmap_read(apmixed, PLL_EN, &enabled);
	if (!(enabled & APLL2_EN)) {
		pr_err("titan2-audio: APLL2 did not start, PLL_EN %08x. The clocks stay on 26 MHz\n", enabled);
		regmap_update_bits(apmixed, AP_PLL_CON3, APLL2_TUNER_EN, 0);
		return -EIO;
	}
	mux_on(top, &mux_aud2, AUD2_FROM_APLL2);
	mux_on(top, &mux_engen2, ENGEN2_FROM_APLL2_D4);
	/* audio_h also runs the whole AFE, on 26 MHz until now. The vendor switches it just the same. */
	mux_on(top, &mux_audio_h, AUDIO_H_FROM_APLL2);
	return 0;
}

void t2_apll2_off(struct regmap *top, struct regmap *apmixed)
{
	mux_off(top, &mux_engen2);
	mux_off(top, &mux_aud2);
	mux_select(top, &mux_audio_h, FROM_26M);	/* stays on: t2_aud_power.c counts on it */
	regmap_update_bits(apmixed, AP_PLL_CON3, APLL2_TUNER_EN, 0);
	regmap_write(apmixed, PLL_EN_CLR, APLL2_EN);
}

/* No pin carries MCK on this phone, but every I2S block here takes MT6878_I2SIN1_MCK. CLK_AUDDIV_0 has no SET or CLR */
void t2_mck_on(struct regmap *top)
{
	regmap_update_bits(top, CLK_AUDDIV_0, I2SIN1_MCK_FROM_APLL2 | I2SIN1_MCK_OFF, I2SIN1_MCK_FROM_APLL2);
}

void t2_mck_off(struct regmap *top)
{
	regmap_update_bits(top, CLK_AUDDIV_0, I2SIN1_MCK_OFF, I2SIN1_MCK_OFF);
}
