/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_RMI_CORE_H
#define TITAN2_RMI_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef u8 rmi_u8;
typedef u16 rmi_u16;
typedef u32 rmi_u32;
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint8_t rmi_u8;
typedef uint16_t rmi_u16;
typedef uint32_t rmi_u32;
#endif

#define TITAN2_RMI_PAGES 10
#define TITAN2_RMI_SLOTS 10
#define TITAN2_RMI_PRODUCT_BYTES 10
#define TITAN2_RMI_F12_RECORD 7
/* What the stock driver hardcodes; used when Control8 holds no maxima. */
#define TITAN2_RMI_STOCK_MAX_X 1440
#define TITAN2_RMI_STOCK_MAX_Y 720
/* Attention polls in a row without a finger report before the pad counts as stuck. */
#define TITAN2_RMI_IDLE_LIMIT 2000

/* All entry points and report callbacks require caller serialization. send/recv return
 * exact byte counts, matching i2c_master_send/recv; short transfers are errors. The only
 * register payloads ever sent are the three titan2_rmi_configure writes, the F01 control0
 * sleep/wake transitions, and the reset command of titan2_rmi_soft_reset below; there is
 * no firmware, flash or calibration path.
 */
struct titan2_rmi_io {
	void *context;
	int (*send)(void *context, const rmi_u8 *data, size_t length);
	int (*recv)(void *context, rmi_u8 *data, size_t length);
};

struct titan2_rmi_contact {
	bool active;
	rmi_u16 x, y;
};

struct titan2_rmi_function {
	rmi_u16 query, command, control, data;
	rmi_u32 irq_mask;
};

struct titan2_rmi_layout {
	struct titan2_rmi_function f01, f12;
	rmi_u8 product[TITAN2_RMI_PRODUCT_BYTES];
	rmi_u8 query5[5], query8[3];
	rmi_u8 control8[14], control23[2];
	rmi_u8 status, control0, control28_value;
	rmi_u8 irq_bytes, slots;
	rmi_u16 data1, control28;
	rmi_u16 max_x, max_y;
};

struct titan2_rmi_core {
	struct titan2_rmi_io io;
	void *report_context;
	void (*report)(void *context, const struct titan2_rmi_contact *contacts,
		       unsigned int slots);
	struct titan2_rmi_layout layout;
	struct titan2_rmi_contact contacts[TITAN2_RMI_SLOTS];
	unsigned int max_slots, idle_polls;
	int page;
	rmi_u8 saved_nosleep;
	bool discovered, active, sleeping, faulted, stopped;
};

int titan2_rmi_init(struct titan2_rmi_core *core,
		    const struct titan2_rmi_io *io,
		    void (*report)(void *, const struct titan2_rmi_contact *, unsigned int),
		    void *report_context, unsigned int max_slots);
int titan2_rmi_read(struct titan2_rmi_core *core, rmi_u16 address,
		    rmi_u8 *data, size_t length);
/* Read the PDT and the F01/F12 layout into core->layout, reads only apart from page
 * selection. -EAGAIN means the pad is still checking its configuration: ask again.
 * core->layout holds what was read so far even on failure.
 */
int titan2_rmi_discover(struct titan2_rmi_core *core);
/* The stock driver's F01 reset command, sent before it reads the rest of the pad. The layout
 * counts as unread afterwards: wait TITAN2_RMI_SOFT_RESET_MS, then discover again.
 */
#define TITAN2_RMI_SOFT_RESET_MS 200
int titan2_rmi_soft_reset(struct titan2_rmi_core *core);
/* The stock driver's writes after a reset: F12 Control28 report mask, F01 interrupt
 * enables and the F01 configured bit.
 */
int titan2_rmi_configure(struct titan2_rmi_core *core);
int titan2_rmi_start(struct titan2_rmi_core *core);
/* Put the pad into RMI4 F01 Sensor Sleep (releasing held contacts) and bring it back
 * to Normal Operation without touching power rails. Transient I2C errors do not fault
 * the core so the caller may retry on wake-from-doze NACKs.
 */
int titan2_rmi_sleep(struct titan2_rmi_core *core);
int titan2_rmi_wake(struct titan2_rmi_core *core);
/* Read and clear the pad's interrupt status and report a frame if it has one, or always
 * with force. A negative result is terminal: held contacts are released once.
 */
int titan2_rmi_poll(struct titan2_rmi_core *core, bool force);
void titan2_rmi_stop(struct titan2_rmi_core *core);
/* Stock semantics: status bit 0 means finger. Coordinates are clamped, never fatal. */
void titan2_rmi_decode_f12(const rmi_u8 *data, unsigned int slots,
			   rmi_u16 max_x, rmi_u16 max_y,
			   struct titan2_rmi_contact *contacts);
#endif
