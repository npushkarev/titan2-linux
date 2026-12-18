/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_SH366100_GAUGE_CORE_H
#define TITAN2_SH366100_GAUGE_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/* New driver policy, not a recovered stock polling interval. */
#define SH366100_CACHE_MS 1000ULL

enum sh366100_metric {
	SH366100_VOLTAGE,
	SH366100_CURRENT,
	SH366100_TEMPERATURE,
	SH366100_CAPACITY,
	SH366100_CHARGE_NOW,
	SH366100_CHARGE_FULL,
	SH366100_CHARGE_FULL_DESIGN,
	SH366100_CYCLE_COUNT,
	SH366100_METRIC_COUNT
};

enum sh366100_state {
	SH366100_ACTIVE,
	SH366100_PAUSED,
	SH366100_STOPPED
};

struct sh366100_sample {
	unsigned long long at_ms;
	int value;
	bool valid;
};

struct sh366100_core {
	/* Exactly one SMBus read-word operation, returning 0..65535 or errno.
	 * No write callback, command selector, calibration or reset API exists.
	 * The caller serializes every operation on this structure.
	 */
	int (*read_word)(void *context, unsigned char command);
	void *context;
	enum sh366100_state state;
	struct sh366100_sample sample[SH366100_METRIC_COUNT];
};

int sh366100_init(struct sh366100_core *core,
		  int (*read_word)(void *, unsigned char), void *context);
int sh366100_decode(enum sh366100_metric metric, int word, int *value);
int sh366100_get(struct sh366100_core *core, enum sh366100_metric metric,
		 unsigned long long now_ms, int *value);
int sh366100_pause(struct sh366100_core *core);
int sh366100_resume(struct sh366100_core *core);
void sh366100_stop(struct sh366100_core *core);

#endif
