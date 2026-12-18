/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_ST21NFC_CORE_H
#define TITAN2_ST21NFC_CORE_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint32_t u32;
#endif

#define ST21NFC_I2C_ADDR	0x08U
#define ST21NFC_MAX_CHUNK	16U	/* titan2-i2c-dev FIFO limit on 11c20000.i2c */
#define ST21NFC_MAX_READ	260U	/* NCI 2.0 max packet (3-byte hdr + 255-byte payload) */

#define ST21NFC_MAGIC		0xEA
#ifdef __KERNEL__
#define ST21NFC_GET_WAKEUP	_IO(ST21NFC_MAGIC, 0x01)
#define ST21NFC_PULSE_RESET	_IO(ST21NFC_MAGIC, 0x02)
#define ST21NFC_POWER_OFF	_IO(ST21NFC_MAGIC, 0x07)
#endif

struct st21nfc_reset_step {
	u8 ven_level;
	u32 delay_ms;
};

#define ST21NFC_RESET_STEPS	4

extern const struct st21nfc_reset_step st21nfc_reset_seq[ST21NFC_RESET_STEPS];

bool st21nfc_tx_len_valid(size_t len);
size_t st21nfc_clamp_read_len(size_t len);
size_t st21nfc_next_rx_chunk(size_t remaining);

#endif /* TITAN2_ST21NFC_CORE_H */
