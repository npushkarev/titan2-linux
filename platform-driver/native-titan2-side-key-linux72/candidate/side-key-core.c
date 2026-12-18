// SPDX-License-Identifier: GPL-2.0-only
/*
 * Active-low Titan 2 side key, reconstructed from gpio_key.ko SHA256
 * a007c32d34e16773cfd1f53d5da41ad297b4a66d317ddc9206d951d4a2d00941:
 * .text+0x3cc reports raw EV_KEY 250, low=press, high=release;
 * +0x484 wakes for 3200 ms. Stock DTBO fragment44 requests debounce200 us.
 *
 * This core additionally filters software bounce, suppresses duplicates,
 * releases a reported key on a failed read and drains it on terminal stop.
 * It has no GPIO, IRQ, input subsystem or private vendor dependencies.
 */
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif
#include "side-key-core.h"

static void empty_result(struct titan2_key_result *result)
{
	result->event = false;
	result->pressed = false;
	result->delay_us = 0;
}

void titan2_key_init(struct titan2_key_core *key)
{
	key->changed_us = 0;
	key->pressed = false;
	key->candidate = false;
	key->pending = false;
	key->paused = false;
	key->stopped = false;
}

int titan2_key_sample(struct titan2_key_core *key, int raw,
		      unsigned long long now_us, struct titan2_key_result *result)
{
	unsigned long long elapsed;
	bool pressed;

	empty_result(result);
	if (key->stopped)
		return -ENODEV;
	if (key->paused)
		return -EAGAIN;
	if (raw < 0 || raw > 1) {
		/* Unknown physical state must not leave an input key stuck down.
		 * Preserve the read errno; a later explicit IRQ/resume can recover.
		 */
		result->event = key->pressed;
		key->pressed = false;
		key->candidate = false;
		key->pending = false;
		return raw < 0 ? raw : -EINVAL;
	}
	pressed = !raw;
	if (pressed != key->candidate) {
		key->candidate = pressed;
		key->changed_us = now_us;
	}
	key->pending = key->candidate != key->pressed;
	if (!key->pending)
		return 0;
	elapsed = now_us - key->changed_us;
	if (elapsed < TITAN2_SIDE_KEY_DEBOUNCE_US) {
		result->delay_us = TITAN2_SIDE_KEY_DEBOUNCE_US - (unsigned int)elapsed;
		return 0;
	}
	key->pressed = key->candidate;
	key->pending = false;
	result->event = true;
	result->pressed = key->pressed;
	return 0;
}

void titan2_key_pause(struct titan2_key_core *key)
{
	key->paused = true;
	key->candidate = key->pressed;
	key->pending = false;
}

void titan2_key_resume(struct titan2_key_core *key)
{
	if (!key->stopped)
		key->paused = false;
	key->candidate = key->pressed;
	key->pending = false;
}

void titan2_key_stop(struct titan2_key_core *key, struct titan2_key_result *result)
{
	empty_result(result);
	result->event = key->pressed;
	key->pressed = false;
	key->candidate = false;
	key->pending = false;
	key->paused = true;
	key->stopped = true;
}
