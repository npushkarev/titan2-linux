// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) Shanghai FourSemi Semiconductor Co.,Ltd 2016-2023. All rights reserved. See t2_fs19_fw.h. */
#include "t2_fs19_fw.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/math64.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#define div64_u64(a, b) ((a) / (b))
#endif

#define HEADER_BYTES 32
#define TABLE_HEADER_BYTES 6
#define CRC_AT 10
#define CRC_SIZE_AT 12
#define CHIP_AT 14
#define ADDR_AT 16
#define SPEAKER_AT 18

enum { INDEX_SCENE = 2, INDEX_MODEL = 3, INDEX_REG = 4, INDEX_EFFECT = 5, INDEX_STRING = 6 };

#define NONE 0xffff
#define CMD_REG_MAX 0xf8
#define CMD_UPDATE 0xfd
#define CMD_DELAY 0xff
#define DELAY_MAX_MS 100

/* The stock driver reads these out of the model, hidden with this mask: fs19v2-ops.h, and 0x7ff0 in its module. */
#define MODEL_MASK 0x001801ad
#define MODEL_TCOEF (85 + 19)
#define MODEL_RAPP (85 + 23)
#define MODEL_RATIO (85 + 24)

static u16 get16(const u8 *p)
{
	return p[0] | p[1] << 8;
}

static u32 get32(const u8 *p)
{
	return get16(p) | (u32)get16(p + 2) << 16;
}

/* The kernel's crc16 is a module this project does not build, and it is only this. */
static u16 crc16_arc(const u8 *data, u32 size)
{
	u16 crc = 0;
	u32 i;
	int bit;

	for (i = 0; i < size; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++)
			crc = crc & 1 ? (crc >> 1) ^ 0xa001 : crc >> 1;
	}
	return crc;
}

/*
 * Everything the driver and the stock tables write, and nothing else, so a bad file or a slip here cannot reach the OTP
 * command registers 0xdc to 0xdf: burning OTP is permanent, and the chip can only take it a few times.
 *
 * 0xf1 is here because the stock driver writes it at every start (0x8164 in its module) and its thermal control reads
 * it. It is the shadow of an OTP word: changing it burns nothing without the 0xdc command, which is refused.
 */
bool fs19_may_write(unsigned int reg)
{
	switch (reg) {
	case 0x0b:			/* access key */
	case 0x10 ... 0x11:		/* power and system */
	case 0x14 ... 0x19:		/* "initialised" mark, volume, I2S, stock table values */
	case 0x20 ... 0x21:
	case 0x39 ... 0x3d:
	case 0x40 ... 0x43:
	case 0x45 ... 0x4c:
	case 0x62:			/* coefficient memory: data */
	case 0x66:			/* and its address */
	case 0x81 ... 0x82:
	case 0x86:
	case 0x90 ... 0x91:
	case 0x94 ... 0x97:		/* thermal control */
	case 0xa1 ... 0xa3:		/* PLL */
	case 0xbc ... 0xbf:
	case 0xd7:
	case 0xf1:
		return true;
	default:
		return false;
	}
}

/* A table of the file, from the index. Returns its start, or 0 when it is missing or does not fit. */
static u32 find_table(const u8 *data, u32 size, u32 index_entries, unsigned int type, u32 *table_size)
{
	u32 i;

	for (i = 0; i < index_entries; i++) {
		const u8 *entry = data + HEADER_BYTES + TABLE_HEADER_BYTES + i * 4;
		u32 start = HEADER_BYTES + get16(entry + 2);

		if (get16(entry) != type)
			continue;
		if (start + TABLE_HEADER_BYTES > size)
			return 0;
		*table_size = get16(data + start + 4);
		return start + TABLE_HEADER_BYTES + *table_size <= size ? start : 0;
	}
	return 0;
}

/* Offsets count from the start of their table, header included. */
static int sub_blob(const u8 *table, u32 table_size, u32 offset, u32 prefix, struct fs19_blob *blob)
{
	u32 end = TABLE_HEADER_BYTES + table_size;

	if (offset < TABLE_HEADER_BYTES || offset + prefix > end)
		return -EINVAL;
	blob->size = get16(table + offset + prefix - 2);
	if (offset + prefix + blob->size > end)
		return -EINVAL;
	blob->data = table + offset + prefix;
	return 0;
}

/* One entry of a register table, already checked by fs19_fw_parse(). Returns 1 with an entry, 0 at the end. */
int fs19_table_next(const struct fs19_blob *table, u32 *pos, struct fs19_op *op)
{
	const u8 *p = table->data + *pos;
	u32 left = table->size - *pos;

	if (!left)
		return 0;
	if (*p <= CMD_REG_MAX && left >= 3) {
		*op = (struct fs19_op){ .kind = FS19_OP_WRITE, .reg = *p, .val = get16(p + 1), .mask = 0xffff };
		*pos += 3;
	} else if (*p == CMD_DELAY && left >= 3) {
		*op = (struct fs19_op){ .kind = FS19_OP_DELAY, .val = get16(p + 1) };
		*pos += 3;
	} else if (*p == CMD_UPDATE && left >= 6) {
		*op = (struct fs19_op){ .kind = FS19_OP_UPDATE, .reg = p[1], .val = get16(p + 2), .mask = get16(p + 4) };
		*pos += 6;
	} else {
		/* Bursts too: the stock file has none, and upstream's handling of them halves the length. */
		return -EINVAL;
	}
	return 1;
}

static int check_table(const struct fs19_blob *table)
{
	struct fs19_op op;
	u32 pos = 0;
	int ret;

	while ((ret = fs19_table_next(table, &pos, &op)) > 0) {
		if (op.kind == FS19_OP_DELAY ? op.val > DELAY_MAX_MS : !fs19_may_write(op.reg))
			return -EPERM;
	}
	return ret;
}

static bool named(const u8 *strings, u32 strings_size, u32 offset, const char *name)
{
	u32 end = TABLE_HEADER_BYTES + strings_size;
	u32 len = strlen(name);

	return offset >= TABLE_HEADER_BYTES && offset + len < end && !memcmp(strings + offset, name, len) &&
	       !strings[offset + len];
}

static int parse_scene(const u8 *entry, const u8 *regs, u32 regs_size, const u8 *models, u32 models_size,
		       const u8 *effects, u32 effects_size, struct fs19_scene *scene)
{
	u32 model = get16(entry + 4), effect = get16(entry + 6);
	int ret;

	ret = sub_blob(regs, regs_size, get16(entry + 2), 2, &scene->reg);
	if (ret)
		return ret;
	ret = check_table(&scene->reg);
	if (ret)
		return ret;
	if (model != NONE) {
		ret = sub_blob(models, models_size, model, 4, &scene->model);
		if (ret)
			return ret;
		if (scene->model.size != FS19_MODEL_SIZE)
			return -EINVAL;
	}
	if (effect != NONE) {
		ret = sub_blob(effects, effects_size, effect, 4, &scene->effect);
		if (ret)
			return ret;
		if (scene->effect.size != FS19_EFFECT_SIZE)
			return -EINVAL;
	}
	return 0;
}

/*
 * Scene 0 is the device init. The others are found by name, and only MUSIC and VOICE are kept. The file also holds
 * CALIB, for measuring the speaker with the amp's protection off, whose results stock then burns to OTP. Nothing here
 * can reach it: no pointer to its tables leaves this function.
 */
int fs19_fw_parse(const u8 *data, size_t size, struct fs19_fw *fw)
{
	static const char *const names[FS19_SCENE_COUNT] = { "MUSIC", "VOICE" };
	u32 scenes, regs, models, effects, strings;
	u32 scenes_size = 0, regs_size = 0, models_size = 0, effects_size = 0, strings_size = 0;
	u32 index_entries, crc_size, count, i, name;
	bool found[FS19_SCENE_COUNT] = { false, false };
	int ret;

	if (size < HEADER_BYTES + TABLE_HEADER_BYTES || size > 0xffff)
		return -EINVAL;
	crc_size = get16(data + CRC_SIZE_AT);
	if (CRC_SIZE_AT + crc_size > size || crc16_arc(data + CRC_SIZE_AT, crc_size) != get16(data + CRC_AT))
		return -EBADMSG;
	if ((get16(data + CHIP_AT) & 0xff) != FS19_CHIP || get16(data + ADDR_AT) != FS19_ADDR ||
	    get16(data + SPEAKER_AT) != FS19_SPEAKER_ID)
		return -ENODEV;
	index_entries = get16(data + HEADER_BYTES + 4) / 4;
	if (HEADER_BYTES + TABLE_HEADER_BYTES + index_entries * 4 > size)
		return -EINVAL;

	scenes = find_table(data, size, index_entries, INDEX_SCENE, &scenes_size);
	models = find_table(data, size, index_entries, INDEX_MODEL, &models_size);
	regs = find_table(data, size, index_entries, INDEX_REG, &regs_size);
	effects = find_table(data, size, index_entries, INDEX_EFFECT, &effects_size);
	strings = find_table(data, size, index_entries, INDEX_STRING, &strings_size);
	if (!scenes || !models || !regs || !effects || !strings)
		return -EINVAL;
	count = scenes_size / 8;
	if (scenes_size % 8 || !count)
		return -EINVAL;

	memset(fw, 0, sizeof(*fw));
	ret = parse_scene(data + scenes + TABLE_HEADER_BYTES, data + regs, regs_size, data + models, models_size,
			  data + effects, effects_size, &fw->init);
	if (ret)
		return ret;
	if (!fw->init.model.data)
		return -EINVAL;
	for (i = 1; i < count; i++) {
		const u8 *entry = data + scenes + TABLE_HEADER_BYTES + i * 8;
		unsigned int which;

		name = get16(entry);
		for (which = 0; which < FS19_SCENE_COUNT; which++) {
			if (found[which] || !named(data + strings, strings_size, name, names[which]))
				continue;
			ret = parse_scene(entry, data + regs, regs_size, data + models, models_size,
					  data + effects, effects_size, &fw->scene[which]);
			if (ret)
				return ret;
			found[which] = true;
		}
	}
	return found[FS19_SCENE_MUSIC] && found[FS19_SCENE_VOICE] ? 0 : -EINVAL;
}

/*
 * One I2C message for the coefficient memory, and how many bytes of data it took. Each 16-bit pair goes out high byte
 * first where the file has it low byte first: stock's regmap_bulk_write() does this on a big-endian regmap.
 */
u32 fs19_ram_chunk(u8 *msg, u8 reg, const u8 *data, u32 left)
{
	u32 take = left < FS19_BURST_BYTES ? left : FS19_BURST_BYTES;
	u32 i;

	msg[0] = reg;
	for (i = 0; i + 1 < take; i += 2) {
		msg[1 + i] = data[i + 1];
		msg[2 + i] = data[i];
	}
	return take & ~1U;
}

/* fs19v2_update_tc_params(): the numbers the amp's thermal control needs, from the speaker's resistance Re in Q12. */
int fs19_tc_params(const struct fs19_blob *model, u32 spkre, u16 *tcctrl2, u32 *tcoef)
{
	const u8 *words = model->data;
	u32 rapp, ratio, coef;
	u64 value;

	if (!words || model->size < (MODEL_RATIO + 1) * 4 || !spkre)
		return -EINVAL;
	rapp = get32(words + MODEL_RAPP * 4) ^ MODEL_MASK;
	ratio = get32(words + MODEL_RATIO * 4) ^ MODEL_MASK;
	coef = get32(words + MODEL_TCOEF * 4) ^ MODEL_MASK;
	if ((int)rapp < 0 || (int)ratio <= 0 || (int)coef <= 0)
		return -EINVAL;
	value = div64_u64(((u64)spkre + rapp) << 18, ratio);
	*tcctrl2 = value > 0xffff ? 0xffff : value;
	value = div64_u64(div64_u64(1ULL << 47, spkre), coef);
	*tcoef = value > 0xffffffffULL ? 0xffffffffU : (u32)value;
	return 0;
}
