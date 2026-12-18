/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_AW9523_MATRIX_CORE_H
#define TITAN2_AW9523_MATRIX_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/* Recovered from the hash-pinned Titan 2 aw9523_key ELF; see
 * recovered-contract.json. This component is not an I2C/kernel driver.
 */
#define TITAN2_MATRIX_INPUTS 9U
#define TITAN2_MATRIX_OUTPUTS 7U
#define TITAN2_MATRIX_KEYS 63U
#define TITAN2_MATRIX_INPUT_MASK 0x01ffU
#define TITAN2_MATRIX_OUTPUT_MASK 0xfe00U

struct titan2_matrix_io {
	void *context;
	/* Combined register-address write and two-byte read: return exactly 2
	 * completed I2C messages, or a negative errno. Bytes are little endian.
	 */
	int (*read_pair)(void *context, unsigned char reg,
			 unsigned char bytes[2]);
	/* Register address plus two data bytes: return exactly 3 completed
	 * bytes, or a negative errno. Short transfers never establish success.
	 */
	int (*write_pair)(void *context, const unsigned char bytes[3]);
	/* EV_KEY(type=1) and SYN_REPORT(type=0, code=0, value=0). The caller
	 * must serialize every API/callback and must not re-enter this core.
	 */
	void (*event)(void *context, unsigned int type, unsigned int code,
		      int value);
};

struct titan2_matrix_result {
	unsigned int changed_positions;
	bool any_pressed;
	/* Cleanup can fail after a different transport error. Preserve both. */
	int cleanup_error;
};

struct titan2_matrix {
	struct titan2_matrix_io io;
	unsigned short samples[TITAN2_MATRIX_OUTPUTS];
	bool paused;
	bool stopped;
	/* Unknown direction after failed restoration prohibits more I2C. */
	bool faulted;
	/* Explicit idle opt-in only; init keeps the stock positional policy. */
	bool logical_keys;
};

/* Construction only; it must not be used to bypass a fault/terminal stop. */
int titan2_matrix_init(struct titan2_matrix *matrix,
		       const struct titan2_matrix_io *io);
unsigned int titan2_matrix_keycode(unsigned int input, unsigned int output);

/* Opt in only while idle and serialized, after init and before adapter start.
 * Reject mode changes with reported holds, pause, fault or terminal stop.
 * This changes duplicate-code event policy, never layout or hardware scans.
 */
int titan2_matrix_enable_logical_keys(struct titan2_matrix *matrix);

/* The caller must exclusively own an already configured, powered AW9523.
 * Verify GPIO mode, low output latches and input directions before scanning.
 * Temporarily drive one of pins 9..15 low; keep the others high impedance;
 * read pins 0..8. Restore the entry direction before publishing any event.
 * Reset, supply, chip initialization, interrupt masks, timers, display
 * notifier, LED control and resource lifetime belong to a future adapter.
 */
int titan2_matrix_scan(struct titan2_matrix *matrix,
		       struct titan2_matrix_result *result);

/* Complete synthetic/electrical sample replay, one 9-bit word per output.
 * Init preserves stock positional reporting, including duplicate keycodes.
 * Explicit logical-key mode aggregates only occupancy of literal keycodes.
 * Neither mode invents Fn translation, ghost suppression or debounce.
 */
int titan2_matrix_apply(struct titan2_matrix *matrix,
			const unsigned short samples[TITAN2_MATRIX_OUTPUTS],
			struct titan2_matrix_result *result);

/* Pause preserves reported holds. Resume requires a complete fresh scan,
 * allowing releases during sleep to be reconciled without duplicate presses.
 * Neither operation changes hardware or pretends to provide system wake.
 */
void titan2_matrix_pause(struct titan2_matrix *matrix);
void titan2_matrix_resume(struct titan2_matrix *matrix);
/* Caller must quiesce IRQ/work/notifier activity before releasing resources.
 * Stop releases reported positions (or logical keys in opt-in mode) once and
 * is terminal, even while paused or faulted.
 */
void titan2_matrix_stop(struct titan2_matrix *matrix);

#endif
