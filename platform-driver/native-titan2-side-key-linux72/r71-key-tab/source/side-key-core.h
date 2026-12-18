/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_SIDE_KEY_CORE_H
#define TITAN2_SIDE_KEY_CORE_H

#include <linux/input-event-codes.h>

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define TITAN2_SIDE_KEY_CODE KEY_TAB
#define TITAN2_SIDE_KEY_DEBOUNCE_US 200
#define TITAN2_SIDE_KEY_WAKE_MS 3200

struct titan2_key_result {
	bool event;
	bool pressed;
	unsigned int delay_us;
};

struct titan2_key_core {
	unsigned long long changed_us;
	bool pressed;
	bool candidate;
	bool pending;
	bool paused;
	bool stopped;
};

void titan2_key_init(struct titan2_key_core *key);
/* Raw GPIO is active low. Time is monotonic microseconds modulo 2^64. */
int titan2_key_sample(struct titan2_key_core *key, int raw,
		      unsigned long long now_us, struct titan2_key_result *result);
/* Pause GPIO sampling during sleep; discard unconfirmed transitions. Resume
 * requires a fresh sample/debounce and preserves an already reported hold.
 */
void titan2_key_pause(struct titan2_key_core *key);
void titan2_key_resume(struct titan2_key_core *key);
/* Terminal stop releases a reported key and rejects every later sample. */
void titan2_key_stop(struct titan2_key_core *key, struct titan2_key_result *result);

#endif
