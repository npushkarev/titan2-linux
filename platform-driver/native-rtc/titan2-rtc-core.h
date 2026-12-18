/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_RTC_CORE_H
#define TITAN2_RTC_CORE_H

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
#endif

#define MT6685_SID                  9
#define MT6685_HWCID_L              0x0008
#define MT6685_HWCID_H              0x0009
#define MT6685_SCK_TOP_CKPDN_CON0_L 0x0514
#define MT6685_SCK_TOP_CKPDN_SET    0x0515
#define MT6685_SCK_TOP_CKPDN_CLR    0x0516
#define MT6685_RTC_MCLK_PDN_BIT     (1U << 4)
#define MT6685_RTC_32K_PDN_BIT      (1U << 5)
#define MT6685_RTC_CLK_BITS         (MT6685_RTC_MCLK_PDN_BIT | MT6685_RTC_32K_PDN_BIT)

#define MT6685_RTC_BASE             0x0580
#define MT6685_RTC_ANA_ID           0x0000
#define MT6685_RTC_DIG_ID           0x0001
#define MT6685_RTC_BBPU             0x0008
#define MT6685_RTC_IRQ_STA          0x000a
#define MT6685_RTC_IRQ_EN           0x000c
#define MT6685_RTC_AL_MASK          0x0010
#define MT6685_RTC_TC_SEC           0x0012
#define MT6685_RTC_TC_YEA           0x001e
#define MT6685_RTC_AL_SEC           0x0020
#define MT6685_RTC_AL_YEA           0x002c
#define MT6685_RTC_PDN2             0x0036
#define MT6685_RTC_WRTGR            0x0042

#define MT6685_RTC_BBPU_KEY         0x4300U
#define MT6685_RTC_BBPU_CBUSY       (1U << 6)
#define MT6685_RTC_BBPU_RELOAD      (1U << 5)

#define MT6685_RTC_IRQ_STA_AL       (1U << 0)
#define MT6685_RTC_IRQ_EN_AL        (1U << 0)
#define MT6685_RTC_IRQ_EN_ONESHOT   (1U << 2)
#define MT6685_RTC_IRQ_EN_ONESHOT_AL \
	(MT6685_RTC_IRQ_EN_ONESHOT | MT6685_RTC_IRQ_EN_AL)

#define MT6685_RTC_AL_MASK_DOW      (1U << 4)
#define MT6685_RTC_AL_MASK_VALID    0x007fU

#define MT6685_RTC_YEAR_OFFSET      68   /* HW 0 -> 1968; valid range 1970..2095 */
#define MT6685_RTC_YEAR_MAX         127
#define MT6685_RTC_FIELDS           7

struct titan2_rtc_tm {
	int tm_sec;
	int tm_min;
	int tm_hour;
	int tm_mday;
	int tm_wday;
	int tm_mon;   /* 0..11 */
	int tm_year;  /* years since 1900 */
};

struct titan2_rtc_io {
	void *ctx;
	int (*read_u8)(void *ctx, u16 addr, u8 *val);
	int (*write_u8)(void *ctx, u16 addr, u8 val);
	void (*delay_us)(void *ctx, unsigned int min_us, unsigned int max_us);
};

bool titan2_rtc_write_allowed(u16 addr, u8 val);
int titan2_rtc_decode_words(const u16 words[MT6685_RTC_FIELDS], struct titan2_rtc_tm *out);
int titan2_rtc_encode_words(const struct titan2_rtc_tm *tm, u16 words[MT6685_RTC_FIELDS]);
int titan2_rtc_read_time(const struct titan2_rtc_io *io, struct titan2_rtc_tm *out);
int titan2_rtc_set_time(const struct titan2_rtc_io *io, const struct titan2_rtc_tm *tm);
int titan2_rtc_read_alarm(const struct titan2_rtc_io *io, struct titan2_rtc_tm *out,
			  bool *enabled, bool *pending);
int titan2_rtc_set_alarm(const struct titan2_rtc_io *io, const struct titan2_rtc_tm *tm,
			 bool enabled);
int titan2_rtc_alarm_irq_enable(const struct titan2_rtc_io *io, bool enabled);
int titan2_rtc_check_and_ack_alarm(const struct titan2_rtc_io *io, bool *fired);

#endif /* TITAN2_RTC_CORE_H */
