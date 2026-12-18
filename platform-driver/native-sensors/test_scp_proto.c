/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "titan2-scp-proto.h"

static void test_struct_layouts(void)
{
	assert(sizeof(struct titan2_sh_batch) == 16);
	assert(sizeof(struct titan2_sh_share_mem_cfg) == 36);
	assert(offsetof(struct titan2_sh_share_mem_cfg, base_info) == 1);
	assert(offsetof(struct titan2_sh_share_mem_cfg, base_info[0].payload_base) == 5);
	assert(sizeof(struct titan2_sh_ack) == 8);
	assert(offsetof(struct titan2_sh_ack, crc8) == 4);
	assert(sizeof(struct titan2_sh_notify) == 28);
	assert(offsetof(struct titan2_sh_notify, value) == 8);
	assert(sizeof(struct titan2_sh_mem_hdr) == 16);
	assert(sizeof(struct titan2_sh_mem_info) == 40);
	assert(sizeof(struct titan2_sh_mem_data) == 36);
	assert(sizeof(struct titan2_sh_mem_super_data) == 76);
	assert(sizeof(struct titan2_sh_mem_debug) == 4040);
	assert(sizeof(struct titan2_sh_mem_cmd) == 64);
}

static void test_crc8_and_packets(void)
{
	uint8_t buf[64];
	struct titan2_sh_batch batch = { .delay_ns = 20000000LL, .latency_ns = 0 };
	size_t n = titan2_sh_build_ctrl(buf, sizeof(buf), 7, T2_SENS_ACCEL,
					SH_CTRL_ENABLE, &batch, sizeof(batch));
	assert(n == 24);
	assert(buf[0] == 7 && buf[1] == T2_SENS_ACCEL && buf[2] == SH_CTRL_ENABLE);
	assert(buf[3] == 16);
	assert(buf[4] == titan2_sh_crc8(buf, 4));

	struct titan2_sh_share_mem_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.available_num = 2;
	cfg.base_info[0].payload_type = SH_MEM_DATA;
	cfg.base_info[0].payload_base = 0x8eef2700U;
	cfg.base_info[1].payload_type = SH_MEM_LIST;
	cfg.base_info[1].payload_base = 0x8f1a6700U;
	n = titan2_sh_build_ctrl(buf, sizeof(buf), 1, 0, SH_CTRL_SHARE_MEMORY,
				 &cfg, sizeof(cfg));
	assert(n == 44);

	struct titan2_sh_ack ack = {
		.sequence = 7,
		.sensor_type = T2_SENS_ACCEL,
		.command = SH_CTRL_ENABLE,
		.ret_val = 0,
	};
	ack.crc8 = titan2_sh_crc8((const uint8_t *)&ack, 4);
	assert(titan2_sh_verify_ack(&ack, 7, T2_SENS_ACCEL, SH_CTRL_ENABLE));
	ack.crc8 ^= 1;
	assert(!titan2_sh_verify_ack(&ack, 7, T2_SENS_ACCEL, SH_CTRL_ENABLE));

	struct titan2_sh_notify ntf;
	int32_t vals[2] = { 123, -456 };
	titan2_sh_build_notify(&ntf, 3, T2_SENS_INVALID, SH_NOTIFY_READY, vals, 8);
	assert(titan2_sh_verify_notify(&ntf));
	assert(ntf.value[0] == 123 && ntf.value[1] == -456);
	ntf.command ^= 1;
	assert(!titan2_sh_verify_notify(&ntf));
}

static void test_ring_math(void)
{
	assert(titan2_sh_ring_usable_bytes(4096, 40) == 4080);
	assert(titan2_sh_ring_usable_bytes(16, 40) == 0);
	assert(titan2_sh_ring_available(0, 80, 4080) == 80);
	assert(titan2_sh_ring_available(4040, 40, 4080) == 80);
	assert(titan2_sh_ring_available(4080, 0, 4080) == 0);
	/* Verify expanded MTK SensorHub v2.0 sensor type IDs match live board inventory. */
	assert(T2_SENS_GRAVITY == 9);
	assert(T2_SENS_LINEAR_ACCEL == 10);
	assert(T2_SENS_ROT_VEC == 11);
	assert(T2_SENS_STEP_COUNTER == 19);
}

int main(void)
{
	test_struct_layouts();
	test_crc8_and_packets();
	test_ring_math();
	puts("titan2-scp-proto: all tests passed");
	return 0;
}
