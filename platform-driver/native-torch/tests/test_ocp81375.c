// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>

#include "ocp81375-core.h"

int main(void)
{
	/* Strict allowlist: only ENABLE (0x01) and TORCH1 (0x05) are writable. */
	assert(ocp81375_write_allowed(OCP81375_REG_ENABLE));
	assert(ocp81375_write_allowed(OCP81375_REG_TORCH1));
	assert(!ocp81375_write_allowed(0x03)); /* FLASH1 current forbidden */
	assert(!ocp81375_write_allowed(0x04)); /* FLASH2 current forbidden */
	assert(!ocp81375_write_allowed(0x08)); /* timing / strobe forbidden */
	assert(!ocp81375_write_allowed(OCP81375_REG_DEVID));

	assert(ocp81375_device_id_valid(0x3a));
	assert(!ocp81375_device_id_valid(0x00));
	assert(!ocp81375_device_id_valid(0xff));

	assert(ocp81375_clamp_level(0) == 0);
	assert(ocp81375_clamp_level(32) == 32);
	assert(ocp81375_clamp_level(64) == 0x40);
	assert(ocp81375_clamp_level(255) == 0x40);

	/* Enable bit manipulation preserves upper bits and never sets flash mode. */
	assert(ocp81375_enable_reg_value(0x80, true) == 0x89);
	assert(ocp81375_enable_reg_value(0x89, false) == 0x80);
	assert(ocp81375_enable_reg_value(0xf3, true) == 0xf9);
	assert(ocp81375_enable_reg_value(0xf9, false) == 0xf0);

	puts("test_ocp81375: PASS");
	return 0;
}
