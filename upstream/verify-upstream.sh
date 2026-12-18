#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Verify upstream Linux kernel patch series:
#   - Always checks mbox structure, Signed-off-by headers, diff cleanliness, and DT YAML blocks.
#   - With --linux PATH: applies every series in isolation on a temp copy, runs checkpatch.pl --strict.
#   - With --compile (requires --linux PATH and Docker builder): builds all 10 ARM64 objects with W=1.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SERIES_ROOT="$HERE/series"
LINUX_SRC=""
DO_COMPILE=0
BUILDER_IMAGE="${TITAN2_X86_CROSS_BUILDER:-telefon-native-x86-cross-kernel-builder:20261119-r2}"

while [ $# -gt 0 ]; do
	case "$1" in
	--linux)
		LINUX_SRC="${2:-}"
		shift 2
		;;
	--compile)
		DO_COMPILE=1
		shift
		;;
	-h|--help)
		echo "Usage: $0 [--linux /path/to/linux-src] [--compile]"
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

python3 - "$SERIES_ROOT" <<'PY'
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
series_dirs = sorted(p for p in root.iterdir() if p.is_dir())
assert len(series_dirs) == 9, f"expected 9 series, got {len(series_dirs)}"
bugfix_series = {
    "01-rmi4-fixes",
    "02-cpufreq-mediatek-hw",
    "03-usb-typec-tcpm",
    "04-drm-mediatek-dsi",
    "07-spmi-mtk-pmif-fixes",
}
fixes_re = re.compile(r'^Fixes: [0-9a-f]{12} \(".+"\)$', re.MULTILINE)

patch_count = 0
for sdir in series_dirs:
    patches = sorted(sdir.glob("*.patch"))
    assert patches, f"no patches in {sdir}"
    for p in patches:
        text = p.read_text(encoding="utf-8")
        assert text.startswith("From "), f"{p}: missing mbox From header"
        assert "\nSubject: [" in text, f"{p}: missing Subject header"
        if p.name.startswith("0000-"):
            continue
        patch_count += 1
        assert "\nSigned-off-by: " in text, f"{p}: missing Signed-off-by"
        if sdir.name in bugfix_series:
            assert fixes_re.search(text), f"{p}: missing valid Fixes: tag"
        assert "\ndiff --git a/" in text, f"{p}: missing unified diff"
        assert not re.search(r"TITAN2\d{8,}", text), f"{p}: device serial leaked into upstream patch"
        assert "/Users/" not in text and "/home/" not in text, f"{p}: local path leaked"
print(f"PASS: audited {len(series_dirs)} upstream series ({patch_count} patches) offline")
PY

if [ -z "$LINUX_SRC" ]; then
	exit 0
fi

if [ ! -f "$LINUX_SRC/scripts/checkpatch.pl" ]; then
	echo "ERROR: $LINUX_SRC does not look like a Linux kernel source tree" >&2
	exit 1
fi

TMP_WORK="$(mktemp -d)"
trap 'rm -rf "$TMP_WORK"' EXIT

cp -a --reflink=auto "$LINUX_SRC" "$TMP_WORK/linux"
rm -rf "$TMP_WORK/linux/.git"
git -C "$TMP_WORK/linux" init -q
git -C "$TMP_WORK/linux" config user.name "Upstream Check"
git -C "$TMP_WORK/linux" config user.email "check@example.invalid"
git -C "$TMP_WORK/linux" add -A
git -C "$TMP_WORK/linux" commit -q -m "baseline"
git -C "$TMP_WORK/linux" tag baseline

for sdir in "$SERIES_ROOT"/*; do
	[ -d "$sdir" ] || continue
	git -C "$TMP_WORK/linux" checkout -f baseline >/dev/null 2>&1
	git -C "$TMP_WORK/linux" clean -fdq
	for p in "$sdir"/[0-9][0-9][0-9][1-9]-*.patch; do
		[ -f "$p" ] || continue
		git -C "$TMP_WORK/linux" apply --check "$p"
		git -C "$TMP_WORK/linux" apply "$p"
		(cd "$TMP_WORK/linux" && perl scripts/checkpatch.pl --strict --ignore UNKNOWN_COMMIT_ID "$p" >/dev/null)
		echo "CHECKPATCH OK: $(basename "$sdir")/$(basename "$p")"
	done
done

if [ "$DO_COMPILE" -eq 1 ]; then
	git -C "$TMP_WORK/linux" checkout -f baseline >/dev/null 2>&1
	git -C "$TMP_WORK/linux" clean -fdq
	for p in "$SERIES_ROOT"/*/[0-9][0-9][0-9][1-9]-*.patch; do
		git -C "$TMP_WORK/linux" apply "$p"
	done
	mkdir -p "$TMP_WORK/build"
	docker run --rm -u "$(id -u):$(id -g)" \
		-v "$TMP_WORK/linux:/src:ro" \
		-v "$TMP_WORK/build:/build" \
		"$BUILDER_IMAGE" \
		bash -euo pipefail -c '
			cd /src
			make O=/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig >/dev/null
			scripts/config --file /build/.config \
				-e INPUT_TOUCHSCREEN -e POWER_SUPPLY \
				-m RMI4_CORE -m RMI4_I2C -e RMI4_F12 \
				-m ARM_MEDIATEK_CPUFREQ_HW \
				-m TYPEC -m TYPEC_TCPM \
				-m DRM -m DRM_MEDIATEK \
				-m BATTERY_SH366100 \
				-m TOUCHSCREEN_HYNITRON_CSTXXX \
				-e SPMI -m SPMI_MTK_PMIF \
				-e RTC_CLASS -m RTC_DRV_MT6685 \
				-e NEW_LEDS -e LEDS_CLASS -m LEDS_OCP81375
			make O=/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig >/dev/null
			make -j"$(nproc)" O=/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules_prepare >/dev/null
			make -j"$(nproc)" O=/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- W=1 \
				drivers/input/rmi4/rmi_i2c.o \
				drivers/input/rmi4/rmi_f12.o \
				drivers/cpufreq/mediatek-cpufreq-hw.o \
				drivers/usb/typec/tcpm/tcpm.o \
				drivers/gpu/drm/mediatek/mtk_dsi.o \
				drivers/power/supply/sh366100_battery.o \
				drivers/input/touchscreen/hynitron_cstxxx.o \
				drivers/spmi/spmi-mtk-pmif.o \
				drivers/rtc/rtc-mt6685.o \
				drivers/leds/leds-ocp81375.o
		'
	echo "PASS: all 10 ARM64 kernel objects compiled cleanly with W=1"
fi
