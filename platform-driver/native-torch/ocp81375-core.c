// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pure register policy and torch-only safety math for OCP81375 (LM3644-compatible).
 * Flash current and strobe registers are never writable.
 */
#include "ocp81375-core.h"

bool ocp81375_write_allowed(u8 reg)
{
	return reg == OCP81375_REG_ENABLE || reg == OCP81375_REG_TORCH1;
}

bool ocp81375_device_id_valid(u8 devid)
{
	return devid == OCP81375_EXPECTED_DEVID;
}

u8 ocp81375_clamp_level(unsigned int brightness)
{
	if (brightness > OCP81375_MAX_LEVEL)
		return OCP81375_MAX_LEVEL;
	return (u8)brightness;
}

u8 ocp81375_enable_reg_value(u8 current_enable, bool on)
{
	u8 upper = current_enable & 0xf0U;

	return on ? (u8)(upper | OCP81375_TORCH_LED1_ON) : upper;
}
