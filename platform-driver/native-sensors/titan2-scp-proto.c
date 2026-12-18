// SPDX-License-Identifier: GPL-2.0-only
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#include "titan2-scp-proto.h"

/*
 * CRC-8 polynomial X^8 + X^5 + X^4 + 1 (0x8c, LSB-first) matching MediaTek tiny_crc8.c.
 */
static const u8 sh_crc8_table[32] = {
	0x00, 0x5e, 0xbc, 0xe2, 0x61, 0x3f, 0xdd, 0x83,
	0xc2, 0x9c, 0x7e, 0x20, 0xa3, 0xfd, 0x1f, 0x41,
	0x00, 0x9d, 0x23, 0xbe, 0x46, 0xdb, 0x65, 0xf8,
	0x8c, 0x11, 0xaf, 0x32, 0xca, 0x57, 0xe9, 0x74,
};

u8 titan2_sh_crc8(const u8 *ptr, u8 len)
{
	u8 crc = 0;

	while (len-- > 0) {
		crc ^= *ptr++;
		crc = sh_crc8_table[crc & 0x0f] ^
		      sh_crc8_table[16 + ((crc >> 4) & 0x0f)];
	}
	return crc;
}

bool titan2_sh_verify_notify(const struct titan2_sh_notify *n)
{
	if (!n)
		return false;
	return n->crc8 == titan2_sh_crc8((const u8 *)n,
					 offsetof(struct titan2_sh_notify, crc8));
}

bool titan2_sh_verify_ack(const struct titan2_sh_ack *ack, u8 seq,
			  u8 sensor_type, u8 cmd)
{
	if (!ack)
		return false;
	if (ack->crc8 != titan2_sh_crc8((const u8 *)ack,
					offsetof(struct titan2_sh_ack, crc8)))
		return false;
	return ack->sequence == seq && ack->sensor_type == sensor_type &&
	       ack->command == cmd;
}

size_t titan2_sh_build_ctrl(u8 *out, size_t out_cap, u8 seq,
			    u8 sensor_type, u8 cmd,
			    const void *payload, u8 payload_len)
{
	/*
	 * In vendor sensor_comm_ctrl:
	 * bytes 0..4 are {sequence, sensor_type, command, length, crc8},
	 * followed by 3 padding bytes so data[] starts at 4-byte aligned offset 8.
	 */
	const size_t data_off = 8;
	size_t total = (data_off + payload_len + 3u) & ~3u;

	if (!out || total > out_cap || (payload_len && !payload))
		return 0;
	memset(out, 0, total);
	out[0] = seq;
	out[1] = sensor_type;
	out[2] = cmd;
	out[3] = payload_len;
	out[4] = titan2_sh_crc8(out, 4);
	if (payload_len)
		memcpy(out + data_off, payload, payload_len);
	return total;
}

void titan2_sh_build_notify(struct titan2_sh_notify *out, u8 seq,
			    u8 sensor_type, u8 cmd,
			    const s32 *values, u8 val_bytes)
{
	memset(out, 0, sizeof(*out));
	out->sequence = seq;
	out->sensor_type = sensor_type;
	out->command = cmd;
	out->length = val_bytes;
	out->crc8 = titan2_sh_crc8((const u8 *)out,
				   offsetof(struct titan2_sh_notify, crc8));
	if (values && val_bytes) {
		if (val_bytes > sizeof(out->value))
			val_bytes = sizeof(out->value);
		memcpy(out->value, values, val_bytes);
	}
}

u32 titan2_sh_ring_usable_bytes(u32 total_bytes, u32 item_size)
{
	u32 hdr = sizeof(struct titan2_sh_mem_hdr);

	if (!item_size || total_bytes <= hdr + item_size)
		return 0;
	return ((total_bytes - hdr) / item_size) * item_size;
}

u32 titan2_sh_ring_available(u32 rp, u32 wp, u32 buf_size)
{
	if (!buf_size || rp >= buf_size || wp >= buf_size)
		return 0;
	if (wp >= rp)
		return wp - rp;
	return (buf_size - rp) + wp;
}
