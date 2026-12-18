// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "titan2-rtc-core.h"

struct fake_pmic {
	u8 regs[0x800];
	unsigned int writes;
	unsigned int delays;
	int busy_polls;
	bool simulate_rollover;
	bool force_clk_stuck;
};

static int fake_read(void *ctx, u16 addr, u8 *val)
{
	struct fake_pmic *p = ctx;

	assert(addr < sizeof(p->regs));
	if (addr == MT6685_RTC_BASE + MT6685_RTC_BBPU && p->busy_polls > 0) {
		p->busy_polls--;
		*val = (u8)(p->regs[addr] | MT6685_RTC_BBPU_CBUSY);
		return 0;
	}
	if (addr == MT6685_RTC_BASE + MT6685_RTC_TC_SEC && p->simulate_rollover) {
		/* First read returns 59, rollover check returns 0, next attempt succeeds. */
		static int stage;
		stage++;
		if (stage == 1) {
			*val = 59;
			return 0;
		}
		if (stage == 2) {
			*val = 0;
			p->simulate_rollover = false;
			p->regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC] = 0;
			p->regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 2] = 1;
			return 0;
		}
	}
	*val = p->regs[addr];
	/* MT6685 RTC_IRQ_STA is read-clear on the low byte. */
	if (addr == MT6685_RTC_BASE + MT6685_RTC_IRQ_STA)
		p->regs[addr] = 0;
	return 0;
}

static int fake_write(void *ctx, u16 addr, u8 val)
{
	struct fake_pmic *p = ctx;

	assert(addr < sizeof(p->regs));
	assert(titan2_rtc_write_allowed(addr, val));
	p->writes++;
	if (addr == MT6685_SCK_TOP_CKPDN_CLR) {
		if (!p->force_clk_stuck)
			p->regs[MT6685_SCK_TOP_CKPDN_CON0_L] &= (u8)(~val);
		return 0;
	}
	p->regs[addr] = val;
	return 0;
}

static void fake_delay(void *ctx, unsigned int min_us, unsigned int max_us)
{
	struct fake_pmic *p = ctx;

	assert(min_us <= max_us);
	p->delays++;
}

static void test_allowlist(void)
{
	assert(titan2_rtc_write_allowed(MT6685_SCK_TOP_CKPDN_CLR, MT6685_RTC_CLK_BITS));
	assert(!titan2_rtc_write_allowed(MT6685_SCK_TOP_CKPDN_CLR, 0x01));
	assert(!titan2_rtc_write_allowed(MT6685_SCK_TOP_CKPDN_SET, MT6685_RTC_CLK_BITS));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_BBPU, 0x21));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_TC_SEC, 0));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_TC_YEA + 1, 0));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_AL_SEC, 0));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_AL_YEA + 1, 0xa5));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_AL_MASK, MT6685_RTC_AL_MASK_DOW));
	assert(!titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_AL_MASK, 0x80));
	assert(!titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_AL_MASK + 1, 0x01));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_IRQ_EN, MT6685_RTC_IRQ_EN_ONESHOT_AL));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_IRQ_EN, 0));
	assert(!titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_IRQ_EN, 0x08)); /* LP forbidden */
	assert(!titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_IRQ_EN + 1, 0x01));
	assert(titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_WRTGR, 1));
	/* Refuses PDN, DCXO audio clock, PMIC rails, HWCID */
	assert(!titan2_rtc_write_allowed(MT6685_RTC_BASE + MT6685_RTC_PDN2, 0));
	assert(!titan2_rtc_write_allowed(0x079e, 0));
	assert(!titan2_rtc_write_allowed(0x0008, 0));
}

static void test_roundtrip_and_leap(void)
{
	struct fake_pmic pmic;
	struct titan2_rtc_io io = { &pmic, fake_read, fake_write, fake_delay };
	struct titan2_rtc_tm in = {
		.tm_year = 126, .tm_mon = 11, .tm_mday = 15, .tm_wday = 2,
		.tm_hour = 20, .tm_min = 45, .tm_sec = 33
	};
	struct titan2_rtc_tm out;

	memset(&pmic, 0, sizeof(pmic));
	pmic.regs[MT6685_SCK_TOP_CKPDN_CON0_L] = MT6685_RTC_CLK_BITS; /* gated initially */
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_BBPU] = 0x01;          /* PWREN set */
	pmic.busy_polls = 2;

	assert(titan2_rtc_set_time(&io, &in) == 0);
	assert((pmic.regs[MT6685_SCK_TOP_CKPDN_CON0_L] & MT6685_RTC_CLK_BITS) == 0);
	assert(pmic.delays >= 3);

	memset(&out, 0, sizeof(out));
	assert(titan2_rtc_read_time(&io, &out) == 0);
	assert(out.tm_year == 126 && out.tm_mon == 11 && out.tm_mday == 15);
	assert(out.tm_hour == 20 && out.tm_min == 45 && out.tm_sec == 33);

	/* Leap day 2024-02-29 allowed; 2025-02-29 rejected */
	in.tm_year = 124; in.tm_mon = 1; in.tm_mday = 29;
	assert(titan2_rtc_set_time(&io, &in) == 0);
	in.tm_year = 125;
	assert(titan2_rtc_set_time(&io, &in) == -EINVAL);
}

static void test_alarm_roundtrip_and_nvmem_preserve(void)
{
	struct fake_pmic pmic;
	struct titan2_rtc_io io = { &pmic, fake_read, fake_write, fake_delay };
	struct titan2_rtc_tm in = {
		.tm_year = 126, .tm_mon = 11, .tm_mday = 18, .tm_wday = 5,
		.tm_hour = 12, .tm_min = 34, .tm_sec = 56
	};
	struct titan2_rtc_tm out;
	bool en = true, pend = true, fired = false;

	memset(&pmic, 0, sizeof(pmic));
	/* Seed upper NVMEM bits in AL_DOW (index 4), AL_MTH (5), AL_YEA (6). */
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 8] = 0x83;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 9] = 0x5a;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 10] = 0xf0;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 11] = 0xab;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 12] = 0x80;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 13] = 0xcd;

	/* Uninitialized alarm reads cleanly as epoch disabled rather than failing. */
	assert(titan2_rtc_read_alarm(&io, &out, &en, &pend) == 0);
	assert(!en && !pend && out.tm_year == 70 && out.tm_mon == 0 && out.tm_mday == 1);

	/* Program alarm and verify upper NVMEM bits stayed intact. */
	assert(titan2_rtc_set_alarm(&io, &in, true) == 0);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 8] == 0x83);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 9] == 0x5a);
	assert((pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 10] & 0xf0) == 0xf0);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 11] == 0xab);
	assert((pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 12] & 0x80) == 0x80);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_SEC + 13] == 0xcd);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_AL_MASK] == MT6685_RTC_AL_MASK_DOW);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_EN] == MT6685_RTC_IRQ_EN_ONESHOT_AL);

	assert(titan2_rtc_read_alarm(&io, &out, &en, &pend) == 0);
	assert(en && !pend);
	assert(out.tm_year == 126 && out.tm_mon == 11 && out.tm_mday == 18);
	assert(out.tm_hour == 12 && out.tm_min == 34 && out.tm_sec == 56);

	/* Not yet fired -> fired=false, IRQ_EN remains armed. */
	assert(titan2_rtc_check_and_ack_alarm(&io, &fired) == 0);
	assert(!fired);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_EN] == MT6685_RTC_IRQ_EN_ONESHOT_AL);

	/* Hardware sets ALSTA -> check_and_ack reports fired=true and disarms IRQ_EN. */
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_STA] = MT6685_RTC_IRQ_STA_AL;
	assert(titan2_rtc_check_and_ack_alarm(&io, &fired) == 0);
	assert(fired);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_EN] == 0);

	/* Re-arm and disable via alarm_irq_enable. */
	assert(titan2_rtc_alarm_irq_enable(&io, true) == 0);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_EN] == MT6685_RTC_IRQ_EN_ONESHOT_AL);
	assert(titan2_rtc_alarm_irq_enable(&io, false) == 0);
	assert(pmic.regs[MT6685_RTC_BASE + MT6685_RTC_IRQ_EN] == 0);
}

static void test_rollover_and_faults(void)
{
	struct fake_pmic pmic;
	struct titan2_rtc_io io = { &pmic, fake_read, fake_write, fake_delay };
	struct titan2_rtc_tm out;

	memset(&pmic, 0, sizeof(pmic));
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC] = 59;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 2] = 0;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 4] = 12;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 6] = 15;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 8] = 2;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 10] = 12;
	pmic.regs[MT6685_RTC_BASE + MT6685_RTC_TC_SEC + 12] = 58; /* 2026 */
	pmic.simulate_rollover = true;

	assert(titan2_rtc_read_time(&io, &out) == 0);
	assert(out.tm_sec == 0 && out.tm_min == 1 && out.tm_year == 126);

	/* Clock stuck powered down -> -EIO */
	pmic.regs[MT6685_SCK_TOP_CKPDN_CON0_L] = MT6685_RTC_MCLK_PDN_BIT;
	pmic.force_clk_stuck = true;
	assert(titan2_rtc_read_time(&io, &out) == -EIO);

	/* CBUSY never clears -> -ETIMEDOUT */
	pmic.force_clk_stuck = false;
	pmic.regs[MT6685_SCK_TOP_CKPDN_CON0_L] = 0;
	pmic.busy_polls = 2000;
	assert(titan2_rtc_read_time(&io, &out) == -ETIMEDOUT);
}

int main(void)
{
	test_allowlist();
	test_roundtrip_and_leap();
	test_alarm_roundtrip_and_nvmem_preserve();
	test_rollover_and_faults();
	puts("PASS: titan2-rtc-core host tests");
	return 0;
}
