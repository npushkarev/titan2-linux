// SPDX-License-Identifier: GPL-2.0-only
#include "gauge-core.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

/* Exact stock fauge.ko read-word commands (verified in contract.json & live SH366100). */
static const unsigned char commands[SH366100_METRIC_COUNT] = {
	0x08, 0x0c, 0x06, 0x2c, 0x10, 0x12, 0x3c, 0x2a
};

static bool metric_valid(enum sh366100_metric metric)
{
	return metric >= SH366100_VOLTAGE && metric < SH366100_METRIC_COUNT;
}

static void invalidate(struct sh366100_core *core)
{
	unsigned int i;

	for (i = 0; i < SH366100_METRIC_COUNT; ++i)
		core->sample[i].valid = false;
}

static int state_error(const struct sh366100_core *core)
{
	if (!core || !core->read_word)
		return -EINVAL;
	if (core->state == SH366100_STOPPED)
		return -ENODEV;
	if (core->state == SH366100_PAUSED)
		return -EHOSTDOWN;
	return core->state == SH366100_ACTIVE ? 0 : -EPROTO;
}

int sh366100_init(struct sh366100_core *core,
		  int (*read_word)(void *, unsigned char), void *context)
{
	if (!core || !read_word)
		return -EINVAL;
	*core = (struct sh366100_core){ .read_word = read_word,
		.context = context, .state = SH366100_ACTIVE };
	return 0;
}

int sh366100_decode(enum sh366100_metric metric, int word, int *value)
{
	int decoded;

	if (!value || !metric_valid(metric))
		return -EINVAL;
	if (word < 0)
		return word;
	if (word > 65535)
		return -EPROTO;
	switch (metric) {
	case SH366100_VOLTAGE:
		decoded = word * 1000; /* Stock consumer mV -> power_supply uV. */
		break;
	case SH366100_CURRENT:
		/* Avoid implementation-defined unsigned-to-signed narrowing. */
		decoded = (word < 32768 ? word : word - 65536) * 1000;
		break;
	case SH366100_TEMPERATURE:
		/* Stock uses signed16 - 2731, giving tenths of Celsius. Reject
		 * negative Kelvin rather than presenting an impossible reading.
		 * Do not replace the recovered 2731 offset with a guessed value.
		 */
		if (word >= 32768)
			return -ERANGE;
		decoded = word - 2731;
		break;
	case SH366100_CAPACITY:
		if (word > 100)
			return -ERANGE;
		decoded = word;
		break;
	case SH366100_CHARGE_NOW:
	case SH366100_CHARGE_FULL:
	case SH366100_CHARGE_FULL_DESIGN:
		decoded = word * 1000; /* mAh -> power_supply uAh. */
		break;
	case SH366100_CYCLE_COUNT:
		decoded = word;
		break;
	default:
		return -EINVAL;
	}
	*value = decoded;
	return 0;
}

int sh366100_get(struct sh366100_core *core, enum sh366100_metric metric,
		 unsigned long long now_ms, int *value)
{
	struct sh366100_sample *sample;
	int ret, decoded;

	if (!value || !metric_valid(metric))
		return -EINVAL;
	ret = state_error(core);
	if (ret)
		return ret;
	sample = &core->sample[metric];
	if (sample->valid && now_ms >= sample->at_ms &&
	    now_ms - sample->at_ms < SH366100_CACHE_MS) {
		*value = sample->value;
		return 0;
	}
	/* A failed refresh never returns the previous value as fresh. */
	sample->valid = false;
	ret = sh366100_decode(metric, core->read_word(core->context,
						      commands[metric]), &decoded);
	if (ret)
		return ret;
	*sample = (struct sh366100_sample){ .at_ms = now_ms,
		.value = decoded, .valid = true };
	*value = decoded;
	return 0;
}

int sh366100_pause(struct sh366100_core *core)
{
	int ret = state_error(core);

	if (ret && ret != -EHOSTDOWN)
		return ret;
	invalidate(core);
	core->state = SH366100_PAUSED;
	return 0;
}

int sh366100_resume(struct sh366100_core *core)
{
	int ret = state_error(core);

	if (ret && ret != -EHOSTDOWN)
		return ret;
	invalidate(core);
	core->state = SH366100_ACTIVE;
	return 0;
}

void sh366100_stop(struct sh366100_core *core)
{
	if (core) {
		invalidate(core);
		core->state = SH366100_STOPPED;
	}
}
