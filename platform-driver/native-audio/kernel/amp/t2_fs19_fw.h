/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Titan 2: the speaker amp's parameter file, frsm-spk1.bin. No I2C and no kernel services in here, so the host test in
 * tests/ runs this same code against the real file and against broken ones.
 *
 * The container is FourSemi's, from frsm-dev.h and frsm-firmware.h in their public driver: a 32-byte header, an index
 * of tables, and tables of scenes, register writes, speaker model and effect. The upstream parser trusts every offset
 * in the file. This one checks them all before the first byte goes to the chip, and refuses a file that would write
 * anything outside fs19_may_write().
 */
#ifndef T2_FS19_FW_H
#define T2_FS19_FW_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

#define FS19_CHIP 0x37
#define FS19_ADDR 0x34
#define FS19_SPEAKER_ID 1

/* What fs19v2 keeps in its coefficient memory. The driver writes these to fixed places, so the sizes must match. */
#define FS19_SDG1_RAM_SIZE 0x154
#define FS19_SDG2_RAM_SIZE 0x168
#define FS19_DAC1_RAM_SIZE 0x0f0
#define FS19_DAC2_RAM_SIZE 0x3cc
#define FS19_MODEL_SIZE (FS19_SDG1_RAM_SIZE + FS19_SDG2_RAM_SIZE)
#define FS19_EFFECT_SIZE (FS19_DAC1_RAM_SIZE + FS19_DAC2_RAM_SIZE)

/*
 * I2C6 has a FIFO of 16 bytes, and a longer message takes a DMA path nobody has qualified. A message here is one
 * register byte and then whole 32-bit words, as the chip wants them, so three words is the most that fits.
 */
#define FS19_BURST_BYTES 12
#define FS19_MSG_BYTES (1 + FS19_BURST_BYTES)

/* The scenes the mixer may ask for, as stock names them. CALIB is left out on purpose: see fs19_fw_parse(). */
enum { FS19_SCENE_MUSIC, FS19_SCENE_VOICE, FS19_SCENE_COUNT };

struct fs19_blob {
	const u8 *data;
	u32 size;
};

struct fs19_scene {
	struct fs19_blob reg, model, effect;
};

struct fs19_fw {
	struct fs19_scene init, scene[FS19_SCENE_COUNT];
};

enum fs19_op_kind { FS19_OP_WRITE, FS19_OP_UPDATE, FS19_OP_DELAY };

struct fs19_op {
	enum fs19_op_kind kind;
	u8 reg;
	u16 val, mask;
};

bool fs19_may_write(unsigned int reg);
int fs19_fw_parse(const u8 *data, size_t size, struct fs19_fw *fw);
int fs19_table_next(const struct fs19_blob *table, u32 *pos, struct fs19_op *op);
u32 fs19_ram_chunk(u8 *msg, u8 reg, const u8 *data, u32 left);
int fs19_tc_params(const struct fs19_blob *model, u32 spkre, u16 *tcctrl2, u32 *tcoef);

#endif
