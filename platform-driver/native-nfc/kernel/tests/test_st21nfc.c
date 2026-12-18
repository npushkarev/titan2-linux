// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>

#include "st21nfc-core.h"

int main(void)
{
	assert(!st21nfc_tx_len_valid(0));
	assert(st21nfc_tx_len_valid(1));
	assert(st21nfc_tx_len_valid(16));
	assert(!st21nfc_tx_len_valid(17));
	assert(!st21nfc_tx_len_valid(255));

	assert(st21nfc_clamp_read_len(0) == 0);
	assert(st21nfc_clamp_read_len(3) == 3);
	assert(st21nfc_clamp_read_len(260) == 260);
	assert(st21nfc_clamp_read_len(1024) == ST21NFC_MAX_READ);

	assert(st21nfc_next_rx_chunk(3) == 3);
	assert(st21nfc_next_rx_chunk(16) == 16);
	assert(st21nfc_next_rx_chunk(40) == 16);

	/* Stock 4-step VEN pulse sequence ends with VEN high. */
	assert(st21nfc_reset_seq[0].ven_level == 0 && st21nfc_reset_seq[0].delay_ms == 20);
	assert(st21nfc_reset_seq[1].ven_level == 1 && st21nfc_reset_seq[1].delay_ms == 11);
	assert(st21nfc_reset_seq[2].ven_level == 0 && st21nfc_reset_seq[2].delay_ms == 20);
	assert(st21nfc_reset_seq[3].ven_level == 1 && st21nfc_reset_seq[3].delay_ms == 11);

	puts("test_st21nfc: PASS");
	return 0;
}
