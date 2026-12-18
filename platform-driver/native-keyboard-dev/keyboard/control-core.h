/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_KEYBOARD_CONTROL_CORE_H
#define TITAN2_KEYBOARD_CONTROL_CORE_H

#include "matrix-core.h"

/* Original sequencer for the hash-pinned board protocol. All calls must be
 * serialized, callbacks must not re-enter, and IRQ/timer/work lifetime belongs
 * to the adapter. No callback touches external LED GPIO21.
 */
struct titan2_keyboard_io {
	void *context;
	/* Combined address/read transfer: exactly two completed messages. */
	int (*read)(void *context, unsigned char reg, unsigned char *bytes,
		    unsigned int length);
	/* Register address + payload: exactly length completed bytes. */
	int (*write)(void *context, const unsigned char *bytes,
		     unsigned int length);
	/* Own one enable reference; never disable somebody else's reference. */
	int (*supply)(void *context, bool enable);
	int (*reset)(void *context, bool raw_high);
	void (*delay_us)(void *context, unsigned int microseconds);
	void (*event)(void *context, unsigned int type, unsigned int code, int value);
};

enum titan2_keyboard_wait {
	TITAN2_KEYBOARD_WAIT_IRQ = 0,
	TITAN2_KEYBOARD_POLL_US = 50,
	TITAN2_KEYBOARD_IRQ_DELAY_US = 1000,
};

struct titan2_keyboard_result {
	struct titan2_matrix_result matrix;
	enum titan2_keyboard_wait wait;
	int cleanup_error;
};

struct titan2_keyboard {
	struct titan2_keyboard_io io;
	struct titan2_matrix matrix;
	bool supply_owned;
	bool reset_touched;
	bool reset_asserted;
	bool initialized;
	bool pm_paused;
	bool display_paused;
	bool faulted;
	bool stopped;
	bool terminal_cleanup_done;
};

int titan2_keyboard_init(struct titan2_keyboard *keyboard,
			 const struct titan2_keyboard_io *io);
/* Cold reset H/1ms/L/1ms/H/6ms; ID23; mask interrupts; zero output latches;
 * GPIO mode ffff; direction01ff; control bit4; acknowledge ports0 then1.
 * Linux IRQ must still be disabled. Start leaves chip interrupts masked.
 */
int titan2_keyboard_start(struct titan2_keyboard *keyboard,
			  struct titan2_keyboard_result *result);
bool titan2_keyboard_active(const struct titan2_keyboard *keyboard);
/* True only after a latched fault/stop and a confirmed asserted reset. */
bool titan2_keyboard_quiesced(const struct titan2_keyboard *keyboard);
/* Mask/ack the level IRQ, then request a1ms deferred scan. */
int titan2_keyboard_interrupt(struct titan2_keyboard *keyboard,
			      struct titan2_keyboard_result *result);
/* Complete scan; held keys poll at50us. Idle rearm restores all outputs low,
 * acknowledges, unmasks input IRQs, rereads inputs and closes the arm race.
 */
int titan2_keyboard_step(struct titan2_keyboard *keyboard,
			 struct titan2_keyboard_result *result);
/* Independent pause reasons preserve holds. The adapter drains asynchronous
 * work before resuming. A fresh step is required after both reasons clear.
 * Power/reset/configuration stay owned during sleep; board wake is disabled.
 */
int titan2_keyboard_pause(struct titan2_keyboard *keyboard, bool display,
			  bool pause, struct titan2_keyboard_result *result);
/* Terminal, emits releases and asserts reset before dropping only our supply
 * reference. Fault cleanup gets at most one final retry here, never I2C retry.
 */
int titan2_keyboard_stop(struct titan2_keyboard *keyboard,
			 struct titan2_keyboard_result *result);

#endif
