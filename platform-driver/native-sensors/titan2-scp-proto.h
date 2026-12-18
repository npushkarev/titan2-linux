/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_SCP_PROTO_H
#define TITAN2_SCP_PROTO_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/compiler_attributes.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef int8_t s8;
typedef uint32_t u32;
typedef int32_t s32;
typedef int64_t s64;
#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#ifndef __aligned
#define __aligned(x) __attribute__((__aligned__(x)))
#endif
#endif

/*
 * MediaTek MT6878 SCP SensorHub (sensor/2.0) wire protocol structures and helpers.
 * Binary layouts verified against vendor drivers/misc/mediatek/sensor/2.0/sensorhub/.
 */

enum titan2_sh_ctrl_cmd {
	SH_CTRL_DISABLE = 0,
	SH_CTRL_ENABLE = 1,
	SH_CTRL_FLUSH = 2,
	SH_CTRL_CALI = 3,
	SH_CTRL_CONFIG = 4,
	SH_CTRL_SELF_TEST = 5,
	SH_CTRL_ENABLE_RAW = 6,
	SH_CTRL_DISABLE_RAW = 7,
	SH_CTRL_MASK_NOTIFY = 8,
	SH_CTRL_UNMASK_NOTIFY = 9,
	SH_CTRL_TIMESYNC = 10,
	SH_CTRL_SHARE_MEMORY = 11,
	SH_CTRL_DEBUG = 12,
};

enum titan2_sh_notify_cmd {
	SH_NOTIFY_DATA = 0,
	SH_NOTIFY_FULL = 1,
	SH_NOTIFY_SUPER_DATA = 2,
	SH_NOTIFY_SUPER_FULL = 3,
	SH_NOTIFY_READY = 4,
	SH_NOTIFY_LIST = 5,
	SH_NOTIFY_DEBUG = 6,
	SH_NOTIFY_CUSTOM = 7,
	SH_NOTIFY_FAST_CUST = 8,
};

enum titan2_sh_payload_type {
	SH_MEM_DATA = 0,
	SH_MEM_SUPER_DATA = 1,
	SH_MEM_LIST = 2,
	SH_MEM_DEBUG = 3,
	SH_MEM_CUSTOM_W = 4,
	SH_MEM_CUSTOM_R = 5,
	SH_MEM_MAX = 6,
};

/* Standard Android / MediaTek hf_sensor_type.h IDs */
enum titan2_sensor_type {
	T2_SENS_INVALID = 0,
	T2_SENS_ACCEL = 1,
	T2_SENS_MAG = 2,
	T2_SENS_ORIENTATION = 3,
	T2_SENS_GYRO = 4,
	T2_SENS_LIGHT = 5,
	T2_SENS_PRESSURE = 6,
	T2_SENS_PROXIMITY = 8,
	T2_SENS_GRAVITY = 9,
	T2_SENS_LINEAR_ACCEL = 10,
	T2_SENS_ROT_VEC = 11,
	T2_SENS_STEP_COUNTER = 19,
	T2_SENS_MAX = 128,
};

struct titan2_sh_batch {
	s64 delay_ns;
	s64 latency_ns;
} __packed __aligned(4);

/* Exact verbatim layout of vendor struct sensor_comm_share_mem (sizeof == 36, base_info @ 1) */
struct titan2_sh_share_mem_cfg {
	u8 available_num;
	struct {
		u8 payload_type;
		u32 payload_base;
	} __aligned(4) base_info[4];
} __packed __aligned(4);

struct titan2_sh_ack {
	u8 sequence;
	u8 sensor_type;
	u8 command;
	s8 ret_val;
	u8 crc8;
} __packed __aligned(4);

struct titan2_sh_notify {
	u8 sequence;
	u8 sensor_type;
	u8 command;
	u8 length;
	u8 crc8;
	u8 pad[3];
	s32 value[5];
} __packed __aligned(4);

struct titan2_sh_data_notify {
	s32 write_position;
	s64 scp_timestamp;
	s64 scp_archcounter;
} __packed __aligned(4);

struct titan2_sh_mem_hdr {
	u32 rp;
	u32 wp;
	u32 buffer_size;
	u32 item_size;
} __packed __aligned(4);

struct titan2_sh_mem_info {
	u8 sensor_type;
	u8 padding[3];
	u32 gain;
	char name[16];
	char vendor[16];
} __packed __aligned(4);

struct titan2_sh_mem_data {
	u8 sensor_type;
	u8 action;
	u8 accuracy;
	u8 padding;
	s64 timestamp;
	s32 value[6];
} __packed __aligned(4);

struct titan2_sh_mem_super_data {
	u8 sensor_type;
	u8 action;
	u8 accuracy;
	u8 padding;
	s64 timestamp;
	s32 value[16];
} __packed __aligned(4);

struct titan2_sh_mem_debug {
	u8 sensor_type;
	u8 padding[3];
	u32 written;
	u8 buffer[4032];
} __packed __aligned(4);

struct titan2_sh_mem_cmd {
	u8 command;
	u8 tx_len;
	u8 rx_len;
	u8 padding;
	s32 data[15];
} __packed __aligned(4);

/* SCP TCM + 0x4 region descriptor written by LK bootloader */
struct titan2_scp_region_info {
	u32 ap_loader_start;
	u32 ap_loader_size;
	u32 ap_firmware_start;
	u32 ap_firmware_size;
	u32 ap_dram_start;
	u32 ap_dram_size;
	u32 ap_dram_backup_start;
	u32 struct_size;
	u32 scp_log_thru_ap_uart;
	u32 task_context_ptr;
	u32 scpctl;
	u32 regdump_start;
	u32 regdump_size;
	u32 ap_params_start;
};

u8 titan2_sh_crc8(const u8 *ptr, u8 len);
bool titan2_sh_verify_notify(const struct titan2_sh_notify *n);
bool titan2_sh_verify_ack(const struct titan2_sh_ack *ack, u8 seq,
			  u8 sensor_type, u8 cmd);
size_t titan2_sh_build_ctrl(u8 *out, size_t out_cap, u8 seq,
			    u8 sensor_type, u8 cmd,
			    const void *payload, u8 payload_len);
void titan2_sh_build_notify(struct titan2_sh_notify *out, u8 seq,
			    u8 sensor_type, u8 cmd,
			    const s32 *values, u8 val_bytes);
u32 titan2_sh_ring_usable_bytes(u32 total_bytes, u32 item_size);
u32 titan2_sh_ring_available(u32 rp, u32 wp, u32 buf_size);

#endif /* TITAN2_SCP_PROTO_H */
