// SPDX-License-Identifier: GPL-2.0-only
#include "titan2-rtc-core.h"

/*
 * Strict write allowlist for MT6685 (SPMI SID 9):
 *  - 0x0516 (SCK_TOP_CKPDN_CON0_L_CLR): bits 4..5 only (RTC mclk & 32k gates)
 *  - 0x0588..0x0589 (RTC_BBPU): reload bit with BBPU key
 *  - 0x058c..0x058d (RTC_IRQ_EN): AL & ONESHOT bits only (high byte must be 0)
 *  - 0x0590..0x0591 (RTC_AL_MASK): 7-bit field mask only (high byte must be 0)
 *  - 0x0592..0x059f (RTC_TC_SEC..RTC_TC_YEA): calendar time counters
 *  - 0x05a0..0x05ad (RTC_AL_SEC..RTC_AL_YEA): alarm calendar registers (RMW preserves upper bits)
 *  - 0x05c2..0x05c3 (RTC_WRTGR): trigger shadow->core transfer
 *
 * Never allows writes to clocks, DCXO, regulators, power-off alarms, or PDN registers.
 */
bool titan2_rtc_write_allowed(u16 addr, u8 val)
{
	if (addr == MT6685_SCK_TOP_CKPDN_CLR)
		return (val & ~MT6685_RTC_CLK_BITS) == 0;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_BBPU ||
	    addr == MT6685_RTC_BASE + MT6685_RTC_BBPU + 1)
		return true;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_IRQ_EN)
		return (val & ~MT6685_RTC_IRQ_EN_ONESHOT_AL) == 0;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_IRQ_EN + 1)
		return val == 0;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_AL_MASK)
		return (val & ~MT6685_RTC_AL_MASK_VALID) == 0;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_AL_MASK + 1)
		return val == 0;
	if (addr >= MT6685_RTC_BASE + MT6685_RTC_TC_SEC &&
	    addr <= MT6685_RTC_BASE + MT6685_RTC_TC_YEA + 1)
		return true;
	if (addr >= MT6685_RTC_BASE + MT6685_RTC_AL_SEC &&
	    addr <= MT6685_RTC_BASE + MT6685_RTC_AL_YEA + 1)
		return true;
	if (addr == MT6685_RTC_BASE + MT6685_RTC_WRTGR ||
	    addr == MT6685_RTC_BASE + MT6685_RTC_WRTGR + 1)
		return true;
	return false;
}

static int read_u16(const struct titan2_rtc_io *io, u16 addr, u16 *out)
{
	u8 lo = 0, hi = 0;
	int ret;

	ret = io->read_u8(io->ctx, addr, &lo);
	if (ret)
		return ret;
	ret = io->read_u8(io->ctx, addr + 1, &hi);
	if (ret)
		return ret;
	*out = (u16)lo | ((u16)hi << 8);
	return 0;
}

static int write_u16(const struct titan2_rtc_io *io, u16 addr, u16 val)
{
	u8 lo = (u8)(val & 0xff);
	u8 hi = (u8)(val >> 8);
	int ret;

	if (!titan2_rtc_write_allowed(addr, lo) ||
	    !titan2_rtc_write_allowed(addr + 1, hi))
		return -EPERM;
	ret = io->write_u8(io->ctx, addr, lo);
	if (ret)
		return ret;
	return io->write_u8(io->ctx, addr + 1, hi);
}

static int ensure_rtc_clocks(const struct titan2_rtc_io *io)
{
	u8 pdn = 0;
	u8 need;
	int ret;

	ret = io->read_u8(io->ctx, MT6685_SCK_TOP_CKPDN_CON0_L, &pdn);
	if (ret)
		return ret;
	need = pdn & MT6685_RTC_CLK_BITS;
	if (!need)
		return 0;
	if (!titan2_rtc_write_allowed(MT6685_SCK_TOP_CKPDN_CLR, need))
		return -EPERM;
	ret = io->write_u8(io->ctx, MT6685_SCK_TOP_CKPDN_CLR, need);
	if (ret)
		return ret;
	if (io->delay_us)
		io->delay_us(io->ctx, 1000, 1500);
	ret = io->read_u8(io->ctx, MT6685_SCK_TOP_CKPDN_CON0_L, &pdn);
	if (ret)
		return ret;
	if (pdn & need)
		return -EIO;
	return 0;
}

static int rtc_trigger(const struct titan2_rtc_io *io)
{
	u16 bbpu = 0;
	unsigned int i;
	int ret;

	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_WRTGR, 1);
	if (ret)
		return ret;
	for (i = 0; i < 1000; i++) {
		ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_BBPU, &bbpu);
		if (ret)
			return ret;
		if (!(bbpu & MT6685_RTC_BBPU_CBUSY))
			return 0;
		if (io->delay_us)
			io->delay_us(io->ctx, 1000, 1200);
	}
	return -ETIMEDOUT;
}

static int rtc_reload(const struct titan2_rtc_io *io)
{
	u16 bbpu = 0;
	int ret;

	ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_BBPU, &bbpu);
	if (ret)
		return ret;
	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_BBPU,
			(u16)(bbpu | MT6685_RTC_BBPU_KEY | MT6685_RTC_BBPU_RELOAD));
	if (ret)
		return ret;
	return rtc_trigger(io);
}

static bool is_leap_year(int year)
{
	return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static int month_days(int year, int mon)
{
	static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	if (mon < 0 || mon >= 12)
		return 0;
	if (mon == 1 && is_leap_year(year))
		return 29;
	return days[mon];
}

int titan2_rtc_decode_words(const u16 words[MT6685_RTC_FIELDS], struct titan2_rtc_tm *out)
{
	struct titan2_rtc_tm t;
	int raw_mon, raw_year, full_year;

	if (!words || !out)
		return -EINVAL;
	t.tm_sec = words[0] & 0x3f;
	t.tm_min = words[1] & 0x3f;
	t.tm_hour = words[2] & 0x1f;
	t.tm_mday = words[3] & 0x1f;
	t.tm_wday = words[4] & 0x7;
	raw_mon = words[5] & 0xf;
	raw_year = words[6] & 0x7f;

	if (raw_mon < 1 || raw_mon > 12 || raw_year > MT6685_RTC_YEAR_MAX)
		return -EINVAL;
	t.tm_mon = raw_mon - 1;
	t.tm_year = raw_year + MT6685_RTC_YEAR_OFFSET;
	full_year = t.tm_year + 1900;

	if (t.tm_sec > 59 || t.tm_min > 59 || t.tm_hour > 23)
		return -EINVAL;
	if (t.tm_mday < 1 || t.tm_mday > month_days(full_year, t.tm_mon))
		return -EINVAL;
	if (t.tm_wday > 6)
		t.tm_wday %= 7;

	*out = t;
	return 0;
}

int titan2_rtc_encode_words(const struct titan2_rtc_tm *tm, u16 words[MT6685_RTC_FIELDS])
{
	int hw_year, full_year;

	if (!tm || !words)
		return -EINVAL;
	hw_year = tm->tm_year - MT6685_RTC_YEAR_OFFSET;
	if (hw_year < 2 || hw_year > MT6685_RTC_YEAR_MAX)
		return -EINVAL;
	if (tm->tm_mon < 0 || tm->tm_mon >= 12)
		return -EINVAL;
	full_year = tm->tm_year + 1900;
	if (tm->tm_sec < 0 || tm->tm_sec > 59 ||
	    tm->tm_min < 0 || tm->tm_min > 59 ||
	    tm->tm_hour < 0 || tm->tm_hour > 23 ||
	    tm->tm_mday < 1 || tm->tm_mday > month_days(full_year, tm->tm_mon))
		return -EINVAL;

	words[0] = (u16)(tm->tm_sec & 0x3f);
	words[1] = (u16)(tm->tm_min & 0x3f);
	words[2] = (u16)(tm->tm_hour & 0x1f);
	words[3] = (u16)(tm->tm_mday & 0x1f);
	words[4] = (u16)((tm->tm_wday >= 0 ? tm->tm_wday : 0) & 0x7);
	words[5] = (u16)((tm->tm_mon + 1) & 0xf);
	words[6] = (u16)(hw_year & 0x7f);
	return 0;
}

int titan2_rtc_read_time(const struct titan2_rtc_io *io, struct titan2_rtc_tm *out)
{
	u16 words[MT6685_RTC_FIELDS];
	u16 sec2 = 0;
	unsigned int attempt, i;
	int ret;

	if (!io || !io->read_u8 || !io->write_u8 || !out)
		return -EINVAL;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;

	for (attempt = 0; attempt < 4; attempt++) {
		ret = rtc_reload(io);
		if (ret)
			return ret;
		for (i = 0; i < MT6685_RTC_FIELDS; i++) {
			ret = read_u16(io, (u16)(MT6685_RTC_BASE + MT6685_RTC_TC_SEC + i * 2),
				       &words[i]);
			if (ret)
				return ret;
		}
		ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_TC_SEC, &sec2);
		if (ret)
			return ret;
		if ((sec2 & 0x3f) >= (words[0] & 0x3f))
			return titan2_rtc_decode_words(words, out);
	}
	return -EAGAIN;
}

int titan2_rtc_set_time(const struct titan2_rtc_io *io, const struct titan2_rtc_tm *tm)
{
	u16 words[MT6685_RTC_FIELDS];
	unsigned int i;
	int ret;

	if (!io || !io->read_u8 || !io->write_u8 || !tm)
		return -EINVAL;
	ret = titan2_rtc_encode_words(tm, words);
	if (ret)
		return ret;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;
	for (i = 0; i < MT6685_RTC_FIELDS; i++) {
		ret = write_u16(io, (u16)(MT6685_RTC_BASE + MT6685_RTC_TC_SEC + i * 2),
				words[i]);
		if (ret)
			return ret;
	}
	return rtc_trigger(io);
}

static const u16 alarm_field_masks[MT6685_RTC_FIELDS] = {
	0x003f, 0x003f, 0x001f, 0x001f, 0x0007, 0x000f, 0x007f,
};

int titan2_rtc_read_alarm(const struct titan2_rtc_io *io, struct titan2_rtc_tm *out,
			  bool *enabled, bool *pending)
{
	u16 words[MT6685_RTC_FIELDS];
	u16 irq_en = 0, irq_sta = 0;
	unsigned int i;
	int ret;

	if (!io || !io->read_u8 || !io->write_u8 || !out || !enabled || !pending)
		return -EINVAL;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;
	ret = rtc_reload(io);
	if (ret)
		return ret;
	ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_EN, &irq_en);
	if (ret)
		return ret;
	ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_STA, &irq_sta);
	if (ret)
		return ret;
	for (i = 0; i < MT6685_RTC_FIELDS; i++) {
		ret = read_u16(io, (u16)(MT6685_RTC_BASE + MT6685_RTC_AL_SEC + i * 2),
			       &words[i]);
		if (ret)
			return ret;
	}

	*enabled = !!(irq_en & MT6685_RTC_IRQ_EN_AL);
	*pending = !!(irq_sta & MT6685_RTC_IRQ_STA_AL);

	ret = titan2_rtc_decode_words(words, out);
	if (ret) {
		/* Uninitialized alarm fields (e.g. mon=0/mday=0) when alarm is disabled. */
		out->tm_sec = 0;
		out->tm_min = 0;
		out->tm_hour = 0;
		out->tm_mday = 1;
		out->tm_wday = 4;
		out->tm_mon = 0;
		out->tm_year = 70;
		*enabled = false;
	}
	return 0;
}

int titan2_rtc_set_alarm(const struct titan2_rtc_io *io, const struct titan2_rtc_tm *tm,
			 bool enabled)
{
	u16 encoded[MT6685_RTC_FIELDS];
	u16 cur[MT6685_RTC_FIELDS];
	unsigned int i;
	int ret;

	if (!io || !io->read_u8 || !io->write_u8 || !tm)
		return -EINVAL;
	ret = titan2_rtc_encode_words(tm, encoded);
	if (ret)
		return ret;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;
	/* Reload before RMW so upper NVMEM bits in AL_DOW/AL_MTH/AL_YEA are preserved. */
	ret = rtc_reload(io);
	if (ret)
		return ret;
	for (i = 0; i < MT6685_RTC_FIELDS; i++) {
		u16 reg = (u16)(MT6685_RTC_BASE + MT6685_RTC_AL_SEC + i * 2);

		ret = read_u16(io, reg, &cur[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < MT6685_RTC_FIELDS; i++) {
		u16 reg = (u16)(MT6685_RTC_BASE + MT6685_RTC_AL_SEC + i * 2);
		u16 mask = alarm_field_masks[i];
		u16 merged = (u16)((cur[i] & ~mask) | (encoded[i] & mask));

		/* Leave AL_DOW untouched: MediaTek stores fg_init/fg_soc/ext_32k in upper bits. */
		if (i == 4)
			continue;
		ret = write_u16(io, reg, merged);
		if (ret)
			return ret;
	}
	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_AL_MASK,
			MT6685_RTC_AL_MASK_DOW);
	if (ret)
		return ret;
	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_EN,
			enabled ? MT6685_RTC_IRQ_EN_ONESHOT_AL : 0);
	if (ret)
		return ret;
	return rtc_trigger(io);
}

int titan2_rtc_alarm_irq_enable(const struct titan2_rtc_io *io, bool enabled)
{
	int ret;

	if (!io || !io->read_u8 || !io->write_u8)
		return -EINVAL;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;
	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_EN,
			enabled ? MT6685_RTC_IRQ_EN_ONESHOT_AL : 0);
	if (ret)
		return ret;
	return rtc_trigger(io);
}

int titan2_rtc_check_and_ack_alarm(const struct titan2_rtc_io *io, bool *fired)
{
	u16 irq_sta = 0;
	int ret;

	if (!io || !io->read_u8 || !io->write_u8 || !fired)
		return -EINVAL;
	*fired = false;
	ret = ensure_rtc_clocks(io);
	if (ret)
		return ret;
	/* Read RTC_IRQ_STA directly without rtc_reload(), matching mainline rtc-mt6397. */
	ret = read_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_STA, &irq_sta);
	if (ret)
		return ret;
	if (!(irq_sta & MT6685_RTC_IRQ_STA_AL))
		return 0;
	*fired = true;
	ret = write_u16(io, MT6685_RTC_BASE + MT6685_RTC_IRQ_EN, 0);
	if (ret)
		return ret;
	return rtc_trigger(io);
}
