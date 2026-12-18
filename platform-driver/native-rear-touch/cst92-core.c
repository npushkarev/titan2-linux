// SPDX-License-Identifier: GPL-2.0-only
/* Portable Hynitron CST92xx info and 2-finger touch frame decoder (host + kernel). */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif
#include "cst92-core.h"

static u32 le32(const u8 b[4])
{
	return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}

static u16 le16(const u8 b[2])
{
	return (u16)b[0] | ((u16)b[1] << 8);
}

int cst92_decode_info(const u8 d1fc[4], const u8 d1f8[4], const u8 d204[4],
		      const u8 d208[4], struct cst92_info *out)
{
	u32 chk, fw;
	u16 w, h;

	if (!d1fc || !d1f8 || !d204 || !d208 || !out)
		return -EINVAL;
	chk = le32(d1fc);
	fw = le32(d208);
	w = le16(d1f8);
	h = le16(d1f8 + 2);

	if ((chk & CST92_CHKCODE_MAGIC_MASK) != CST92_CHKCODE_MAGIC)
		return -ENODEV;
	if (fw == CST92_FW_INVALID || fw == 0)
		return -ENODEV;
	if (w == 0 || h == 0 || w > 4096 || h > 4096)
		return -EPROTO;

	out->checkcode = chk;
	out->chip_id = le32(d204);
	out->fw_version = fw;
	out->max_x = w;
	out->max_y = h;
	return 0;
}

int cst92_decode_report(const u8 buf[CST92_REPORT_LEN], u16 max_x, u16 max_y,
			struct cst92_frame *out)
{
	unsigned int count, i;

	if (!buf || !out || max_x == 0 || max_y == 0)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	if (buf[6] != CST92_CHECK_BYTE || buf[0] == CST92_CHECK_BYTE)
		return -EPROTO;

	count = buf[5] & 0x7fu;
	if (count > CST92_MAX_SLOTS)
		return -EPROTO;
	if (count > 1 && buf[12] != CST92_CHECK_BYTE)
		return -EPROTO;

	for (i = 0; i < count; ++i) {
		unsigned int idx = (i == 0) ? 0u : 7u;
		u8 id_sw = buf[idx];
		u8 finger_id = (u8)((id_sw >> 4) & 0x0fu);
		u8 sw = (u8)((id_sw & 0x0fu) >> 1);
		u16 x = (u16)(((u16)buf[idx + 1] << 4) | ((buf[idx + 3] >> 4) & 0x0fu));
		u16 y = (u16)(((u16)buf[idx + 2] << 4) | (buf[idx + 3] & 0x0fu));
		u8 pressure = buf[idx + 4];

		if (finger_id >= CST92_MAX_SLOTS)
			return -EPROTO;
		if (x >= max_x)
			x = (u16)(max_x - 1);
		if (y >= max_y)
			y = (u16)(max_y - 1);

		if (sw == 0x03u) {
			out->slot[finger_id].active = true;
			out->slot[finger_id].x = x;
			out->slot[finger_id].y = y;
			out->slot[finger_id].pressure = pressure ? pressure : 1;
		}
	}
	out->count = count;
	return 0;
}
