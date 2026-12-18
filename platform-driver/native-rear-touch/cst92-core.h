/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_CST92_CORE_H
#define TITAN2_CST92_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#endif

#define CST92_MAX_SLOTS 2
#define CST92_REPORT_LEN 13
#define CST92_CHECK_BYTE 0xab
#define CST92_CHKCODE_MAGIC_MASK 0xffff0000u
#define CST92_CHKCODE_MAGIC 0xcbcb0000u
#define CST92_FW_INVALID 0xa5a5a5a5u

#define CST92_DEFAULT_MAX_X 410
#define CST92_DEFAULT_MAX_Y 502

struct cst92_info {
	u32 checkcode;
	u32 chip_id;
	u32 fw_version;
	u16 max_x;
	u16 max_y;
};

struct cst92_contact {
	bool active;
	u16 x;
	u16 y;
	u8 pressure;
};

struct cst92_frame {
	unsigned int count;
	struct cst92_contact slot[CST92_MAX_SLOTS];
};

int cst92_decode_info(const u8 d1fc[4], const u8 d1f8[4], const u8 d204[4],
		      const u8 d208[4], struct cst92_info *out);
int cst92_decode_report(const u8 buf[CST92_REPORT_LEN], u16 max_x, u16 max_y,
			struct cst92_frame *out);

#endif
