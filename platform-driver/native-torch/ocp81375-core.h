/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_OCP81375_CORE_H
#define TITAN2_OCP81375_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
#endif

#define OCP81375_REG_ENABLE	0x01U
#define OCP81375_REG_TORCH1	0x05U
#define OCP81375_REG_DEVID	0x0cU

#define OCP81375_EXPECTED_DEVID	0x3aU
#define OCP81375_MAX_LEVEL	0x40U	/* ~90 mA torch current cap */
#define OCP81375_TORCH_LED1_ON	0x09U	/* torch mode (0b10 << 2) | LED1 enable (0b01) */
#define OCP81375_DEFAULT_LIMIT_S 600U

bool ocp81375_write_allowed(u8 reg);
bool ocp81375_device_id_valid(u8 devid);
u8 ocp81375_clamp_level(unsigned int brightness);
u8 ocp81375_enable_reg_value(u8 current_enable, bool on);

#endif /* TITAN2_OCP81375_CORE_H */
