/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __TITAN2_GPUEB_H__
#define __TITAN2_GPUEB_H__

#include <linux/types.h>

int titan2_gpueb_opp_count(void);
unsigned int titan2_gpueb_opp_khz(int index);
int titan2_gpueb_commit(int index);
int titan2_gpueb_temperature(void);
int titan2_gpueb_power_on(void);
int titan2_gpueb_power_off(void);
u32 titan2_gpueb_shader_present(void);

#endif /* __TITAN2_GPUEB_H__ */
