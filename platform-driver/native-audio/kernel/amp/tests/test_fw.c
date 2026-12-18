// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host test of the amp's parameter file parser: t2_fs19_fw.c itself, built with sanitizers so a read past the end
 * fails.
 *
 *   cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I.. test_fw.c ../t2_fs19_fw.c -o OUT
 *   OUT [frsm-spk1.bin]
 *
 * The stock file is not in this repository. With its path this also checks the real thing. Everything else runs on a
 * file built here, so a pass says the parser refuses what it should, and says nothing about the amp.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "t2_fs19_fw.h"

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAILED line %d: %s\n", __LINE__, #cond); \
		failures++; \
	} \
} while (0)

#define MAX_FILE 8192
#define PARAMS 32

static u8 file[MAX_FILE];
static size_t file_size;

static void put16(u8 *p, u16 v)
{
	p[0] = v & 0xff;
	p[1] = v >> 8;
}

static u16 crc16_check(const u8 *data, size_t size)
{
	u16 crc = 0;
	size_t i;
	int bit;

	for (i = 0; i < size; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++)
			crc = crc & 1 ? (crc >> 1) ^ 0xa001 : crc >> 1;
	}
	return crc;
}

static void seal(void)
{
	put16(file + 12, file_size - 12);
	put16(file + 10, crc16_check(file + 12, file_size - 12));
}

static size_t reg_at, reg_size_at, model_at, effect_at, string_at, scene_at;

/* The shape of the stock file, with one scene register table of its typical kinds of entry. */
static void build(const u8 *reg_table, u16 reg_size)
{
	static const char strings[] = "\0MUSIC\0VOICE\0CALIB";
	size_t at = PARAMS + 6 + 5 * 4;
	u8 *index = file + PARAMS + 6;
	unsigned int i;

	memset(file, 0, sizeof(file));
	memcpy(file + PARAMS, "INDX", 4);
	put16(file + PARAMS + 4, 5 * 4);
	put16(file + 14, FS19_CHIP);
	put16(file + 16, FS19_ADDR);
	put16(file + 18, FS19_SPEAKER_ID);

	/* scene table: init, MUSIC, VOICE, CALIB */
	scene_at = at;
	memcpy(file + at, "SCEN", 4);
	put16(file + at + 4, 4 * 8);
	put16(index, 2);
	put16(index + 2, at - PARAMS);
	at += 6 + 4 * 8;

	/* model table: one model */
	model_at = at;
	memcpy(file + at, "MODL", 4);
	put16(file + at + 4, 4 + FS19_MODEL_SIZE);
	put16(index + 4, 3);
	put16(index + 6, at - PARAMS);
	put16(file + at + 6 + 2, FS19_MODEL_SIZE);
	at += 6 + 4 + FS19_MODEL_SIZE;

	/* reg table: one table, shared by all scenes */
	reg_at = at;
	reg_size_at = at + 6;
	memcpy(file + at, "REGS", 4);
	put16(file + at + 4, 2 + reg_size);
	put16(index + 8, 4);
	put16(index + 10, at - PARAMS);
	put16(file + at + 6, reg_size);
	memcpy(file + at + 8, reg_table, reg_size);
	at += 6 + 2 + reg_size;

	/* effect table: one effect */
	effect_at = at;
	memcpy(file + at, "EFCT", 4);
	put16(file + at + 4, 4 + FS19_EFFECT_SIZE);
	put16(index + 12, 5);
	put16(index + 14, at - PARAMS);
	put16(file + at + 6 + 2, FS19_EFFECT_SIZE);
	at += 6 + 4 + FS19_EFFECT_SIZE;

	/* strings */
	string_at = at;
	memcpy(file + at, "STRG", 4);
	put16(file + at + 4, sizeof(strings));
	put16(index + 16, 6);
	put16(index + 18, at - PARAMS);
	memcpy(file + at + 6, strings, sizeof(strings));
	at += 6 + sizeof(strings);

	for (i = 0; i < 4; i++) {
		u8 *entry = file + scene_at + 6 + i * 8;

		put16(entry, i ? 6 + 1 + (i - 1) * 6 : 0xffff);
		put16(entry + 2, 6);
		put16(entry + 4, i ? 0xffff : 6);
		put16(entry + 6, i ? 6 : 0xffff);
	}
	file_size = at;
	seal();
}

static const u8 good_table[] = {
	0x39, 0x55, 0x80,			/* write 39 = 8055 */
	0xfd, 0x17, 0x1b, 0x08, 0xff, 0x0f,	/* update 17 */
	0xff, 0x05, 0x00,			/* delay 5 ms */
};

static int parse(void)
{
	struct fs19_fw fw;

	return fs19_fw_parse(file, file_size, &fw);
}

static void refuses_table(const u8 *table, u16 size, int expect, int line)
{
	build(table, size);
	if (parse() != expect) {
		printf("FAILED line %d: table parsed with %d, wanted %d\n", line, parse(), expect);
		failures++;
	}
}

static void test_good_file(void)
{
	struct fs19_fw fw;
	struct fs19_op op;
	u32 pos = 0;

	build(good_table, sizeof(good_table));
	CHECK(fs19_fw_parse(file, file_size, &fw) == 0);
	CHECK(fw.init.model.size == FS19_MODEL_SIZE);
	CHECK(!fw.init.effect.data);
	CHECK(fw.scene[FS19_SCENE_MUSIC].effect.size == FS19_EFFECT_SIZE);
	CHECK(!fw.scene[FS19_SCENE_VOICE].model.data);
	CHECK(fs19_table_next(&fw.init.reg, &pos, &op) == 1 && op.kind == FS19_OP_WRITE && op.reg == 0x39 &&
	      op.val == 0x8055);
	CHECK(fs19_table_next(&fw.init.reg, &pos, &op) == 1 && op.kind == FS19_OP_UPDATE && op.reg == 0x17 &&
	      op.val == 0x081b && op.mask == 0x0fff);
	CHECK(fs19_table_next(&fw.init.reg, &pos, &op) == 1 && op.kind == FS19_OP_DELAY && op.val == 5);
	CHECK(fs19_table_next(&fw.init.reg, &pos, &op) == 0);
}

static void test_refusals(void)
{
	static const u8 otps[] = { 0xdc, 0xdd, 0xde, 0xdf, 0xf0, 0xf2, 0xf8 };
	unsigned int i;
	size_t cut;

	/* Every way into the OTP commands, as a plain write and as a masked one. */
	for (i = 0; i < sizeof(otps); i++) {
		u8 plain[3] = { otps[i], 0x02, 0x04 };
		u8 masked[6] = { 0xfd, otps[i], 0x02, 0x04, 0xff, 0xff };

		refuses_table(plain, sizeof(plain), -EPERM, __LINE__);
		refuses_table(masked, sizeof(masked), -EPERM, __LINE__);
	}
	/* A burst, a command nobody defines, a table that stops halfway, a long delay. */
	{
		static const u8 burst[] = { 0xfe, 0x03, 0x62, 0x00, 0x00 };
		static const u8 unknown[] = { 0xf9, 0x00, 0x00 };
		static const u8 half[] = { 0x39, 0x55 };
		static const u8 half_update[] = { 0xfd, 0x17, 0x1b };
		static const u8 slow[] = { 0xff, 0x65, 0x00 };

		refuses_table(burst, sizeof(burst), -EINVAL, __LINE__);
		refuses_table(unknown, sizeof(unknown), -EINVAL, __LINE__);
		refuses_table(half, sizeof(half), -EINVAL, __LINE__);
		refuses_table(half_update, sizeof(half_update), -EINVAL, __LINE__);
		refuses_table(slow, sizeof(slow), -EPERM, __LINE__);
	}

	/* The header. */
	build(good_table, sizeof(good_table));
	file[1000] ^= 1;
	CHECK(parse() == -EBADMSG);
	build(good_table, sizeof(good_table));
	put16(file + 14, 0x29);
	seal();
	CHECK(parse() == -ENODEV);
	build(good_table, sizeof(good_table));
	put16(file + 16, 0x35);
	seal();
	CHECK(parse() == -ENODEV);
	build(good_table, sizeof(good_table));
	put16(file + 18, 2);
	seal();
	CHECK(parse() == -ENODEV);

	/* Every truncation, with the CRC made right so that the bounds checks are what catches it. */
	build(good_table, sizeof(good_table));
	for (cut = 0; cut < file_size; cut++) {
		struct fs19_fw fw;
		u8 *copy = malloc(cut ? cut : 1);

		memcpy(copy, file, cut);
		if (cut >= 14) {
			put16(copy + 12, cut - 12);
			put16(copy + 10, crc16_check(copy + 12, cut - 12));
		}
		CHECK(fs19_fw_parse(copy, cut, &fw) != 0);
		free(copy);
	}

	/* A missing scene, the wrong size of model or effect, an unterminated name, an offset out of the table. */
	build(good_table, sizeof(good_table));
	memcpy(file + string_at + 6 + 7, "WRONG", 5);
	seal();
	CHECK(parse() == -EINVAL);
	build(good_table, sizeof(good_table));
	put16(file + model_at + 6 + 2, FS19_MODEL_SIZE - 4);
	seal();
	CHECK(parse() == -EINVAL);
	build(good_table, sizeof(good_table));
	put16(file + effect_at + 6 + 2, FS19_EFFECT_SIZE + 4);
	seal();
	CHECK(parse() == -EINVAL);
	build(good_table, sizeof(good_table));
	put16(file + string_at + 4, 5);
	seal();
	CHECK(parse() == -EINVAL);
	build(good_table, sizeof(good_table));
	put16(file + scene_at + 6 + 2, 0xfff0);
	seal();
	CHECK(parse() == -EINVAL);
	build(good_table, sizeof(good_table));
	put16(file + reg_size_at, 0xffff);
	seal();
	CHECK(parse() == -EINVAL);
}

/* Random damage with a good CRC. Whatever gets through must only yield tables that write allowed registers. */
static void test_fuzz(void)
{
	static u8 copy[MAX_FILE];
	unsigned int seed = 1, round, flips;
	int accepted = 0;

	build(good_table, sizeof(good_table));
	for (round = 0; round < 60000; round++) {
		struct fs19_fw fw;
		struct fs19_op op;
		u32 pos;
		int ret;

		memcpy(copy, file, file_size);
		for (flips = 0; flips < 1 + round % 8; flips++) {
			seed = seed * 1103515245 + 12345;
			if (flips & 1)
				copy[32 + (seed >> 8) % 100] = seed >> 24;
			else
				copy[reg_at + (seed >> 8) % (8 + sizeof(good_table))] = seed >> 24;
		}
		put16(copy + 10, crc16_check(copy + 12, file_size - 12));
		if (fs19_fw_parse(copy, file_size, &fw))
			continue;
		accepted++;
		pos = 0;
		while ((ret = fs19_table_next(&fw.scene[0].reg, &pos, &op)) > 0)
			CHECK(op.kind == FS19_OP_DELAY || fs19_may_write(op.reg));
		CHECK(ret == 0);
	}
	printf("fuzz: %d of 60000 damaged files were still accepted, none with a bad register\n", accepted);
}

static void test_write_list(void)
{
	unsigned int reg;

	for (reg = 0xdc; reg <= 0xdf; reg++)
		CHECK(!fs19_may_write(reg));
	for (reg = 0xe0; reg < 0x100; reg++)
		CHECK(fs19_may_write(reg) == (reg == 0xf1));
	CHECK(!fs19_may_write(0x03));
	CHECK(!fs19_may_write(0x100));
	CHECK(fs19_may_write(0x62) && fs19_may_write(0x82) && fs19_may_write(0x0b));
}

/* Every message fits the FIFO, holds whole words, and each pair is swapped as regmap_bulk_write() does on stock. */
static void test_ram_chunks(void)
{
	static const u32 sizes[] = { FS19_SDG1_RAM_SIZE, FS19_SDG2_RAM_SIZE, FS19_DAC1_RAM_SIZE, FS19_DAC2_RAM_SIZE };
	static u8 data[FS19_DAC2_RAM_SIZE];
	u8 msg[FS19_MSG_BYTES];
	unsigned int i, s;

	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + 3;
	CHECK(FS19_MSG_BYTES <= 16);
	for (s = 0; s < 4; s++) {
		u32 done = 0, take;

		while (done < sizes[s]) {
			take = fs19_ram_chunk(msg, 0x62, data + done, sizes[s] - done);
			CHECK(take && take % 4 == 0 && 1 + take <= 16);
			CHECK(msg[0] == 0x62);
			for (i = 0; i < take; i += 2) {
				CHECK(msg[1 + i] == data[done + i + 1]);
				CHECK(msg[2 + i] == data[done + i]);
			}
			done += take;
		}
		CHECK(done == sizes[s]);
	}
	CHECK(fs19_ram_chunk(msg, 0x62, data, 1) == 0);
}

/* Numbers worked by hand from fs19v2_update_tc_params(), with the model words given their mask. */
static void test_tc_params(void)
{
	static u8 words[FS19_MODEL_SIZE];
	struct fs19_blob model = { words, sizeof(words) };
	u16 ctrl2 = 0;
	u32 coef = 0;

	put16(words + 108 * 4, 4096 ^ 0x01ad);		/* R_APP 1 ohm in Q12 */
	put16(words + 108 * 4 + 2, 0x0018);
	put16(words + 109 * 4, (2097152 & 0xffff) ^ 0x01ad);	/* RATIO */
	put16(words + 109 * 4 + 2, (2097152 >> 16) ^ 0x0018);
	put16(words + 104 * 4, 0x0100 ^ 0x01ad);	/* T_COEF 256 */
	put16(words + 104 * 4 + 2, 0x0018);
	CHECK(fs19_tc_params(&model, 26621, &ctrl2, &coef) == 0);
	CHECK(ctrl2 == (u16)((((u64)26621 + 4096) << 18) / 2097152));
	CHECK(coef == (u32)(((1ULL << 47) / 26621) / 256));
	CHECK(fs19_tc_params(&model, 0, &ctrl2, &coef) == -EINVAL);
	put16(words + 109 * 4, 0x01ad);
	put16(words + 109 * 4 + 2, 0x0018);		/* RATIO 0 */
	CHECK(fs19_tc_params(&model, 26621, &ctrl2, &coef) == -EINVAL);
}

/* The real file: what the stock tables hold must parse, and MUSIC and VOICE must be what frsm-fw.py lists. */
static void test_stock_file(const char *path)
{
	static u8 real[65536];
	struct fs19_fw fw;
	struct fs19_op op;
	FILE *f = fopen(path, "rb");
	size_t size;
	u32 pos;
	u16 ctrl2 = 0;
	u32 coef = 0;
	unsigned int scene;
	int entries, ret;

	if (!f) {
		perror(path);
		failures++;
		return;
	}
	size = fread(real, 1, sizeof(real), f);
	fclose(f);
	ret = fs19_fw_parse(real, size, &fw);
	printf("%s: %zu bytes, parse %d\n", path, size, ret);
	CHECK(ret == 0);
	if (ret)
		return;
	CHECK(fw.init.model.size == FS19_MODEL_SIZE && !fw.init.effect.data);
	for (scene = 0; scene < FS19_SCENE_COUNT; scene++) {
		CHECK(!fw.scene[scene].model.data);
		CHECK(fw.scene[scene].effect.size == FS19_EFFECT_SIZE);
		entries = 0;
		pos = 0;
		while (fs19_table_next(&fw.scene[scene].reg, &pos, &op) > 0)
			entries++;
		printf("scene %u: %d register entries, effect at file offset %zu\n", scene, entries,
		       (size_t)(fw.scene[scene].effect.data - real));
		CHECK(entries == 12);
	}
	/* CALIB is the only scene whose table clears bit 15 of 0x39. Neither kept table may do that. */
	for (scene = 0; scene < FS19_SCENE_COUNT; scene++) {
		pos = 0;
		while (fs19_table_next(&fw.scene[scene].reg, &pos, &op) > 0)
			if (op.kind == FS19_OP_UPDATE && op.reg == 0x39)
				CHECK(op.val == 0x8000);
	}
	/* And nothing kept points at CALIB's effect table, at table offset 0x986 of the stock file's effect table. */
	CHECK(fw.scene[FS19_SCENE_VOICE].effect.data - fw.scene[FS19_SCENE_MUSIC].effect.data == 0x4c0);
	CHECK(fs19_tc_params(&fw.init.model, 0x67fd, &ctrl2, &coef) == 0);
	printf("with Re 0x67fd: 0x95 = %04x, 0x96 = %04x, 0x97 = %04x\n", ctrl2, coef >> 16, coef & 0xffff);
}

int main(int argc, char **argv)
{
	test_good_file();
	test_refusals();
	test_fuzz();
	test_write_list();
	test_ram_chunks();
	test_tc_params();
	if (argc > 1)
		test_stock_file(argv[1]);
	printf(failures ? "%d FAILED\n" : "all good\n", failures);
	return failures != 0;
}
