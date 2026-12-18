#!/bin/bash
# The small files the drivers read from /lib/firmware, from the stock vendor partition extracted in the titan2-mesa
# container. They are the same on every Titan 2 and hold no per-device data, and they stay exactly stock's.
# conninfra.cfg must not set pre_cal_mode: 1 is PRE_CAL_ALL_DISABLED in conninfra_core.c, and gen4m will not switch
# Wi-Fi on until a pre-calibration has run (is_cal_flow_finished() in pre_cal.c). With stock's mode 0 the
# pre-calibration starts once both Bluetooth and Wi-Fi have registered with conninfra, so bt_drv_6878 must be loaded
# before Wi-Fi gets its NVRAM record. Measured on R89 on 2026-11-07: with mode 1, "1" on /dev/wmtWifi timed out after
# 10 s ("Timeout, pre_cal_flow: 0") and nothing was powered.
#   config.sh OUTPUT_DIR
set -eu
OUT=$1
mkdir -p "$OUT"
for f in BT_FW.cfg connfem.cfg wifi.cfg conninfra.cfg; do
	docker exec titan2-mesa cat "/tmp/vfull/firmware/$f" > "$OUT/$f"
done
shasum -a 256 "$OUT"/*.cfg
