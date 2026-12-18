// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pure transport bounds and reset timing sequence for ST21NFC on Titan 2.
 */
#include "st21nfc-core.h"

/* Stock HAL reset sequence: VEN 0/20ms, 1/11ms, 0/20ms, 1/11ms. */
const struct st21nfc_reset_step st21nfc_reset_seq[ST21NFC_RESET_STEPS] = {
	{ 0, 20 },
	{ 1, 11 },
	{ 0, 20 },
	{ 1, 11 },
};

bool st21nfc_tx_len_valid(size_t len)
{
	return len >= 1U && len <= ST21NFC_MAX_CHUNK;
}

size_t st21nfc_clamp_read_len(size_t len)
{
	if (len > ST21NFC_MAX_READ)
		return ST21NFC_MAX_READ;
	return len;
}

size_t st21nfc_next_rx_chunk(size_t remaining)
{
	if (remaining > ST21NFC_MAX_CHUNK)
		return ST21NFC_MAX_CHUNK;
	return remaining;
}
