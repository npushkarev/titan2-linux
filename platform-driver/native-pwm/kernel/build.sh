#!/bin/bash
# Builds titan2-pwm.ko against the running kernel's SDK in the builder container, with no network.
#   build.sh OUTPUT_DIR
set -eu
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
OUT=$(cd "$1" && pwd)
S=/var/lib/titan2-native-dev/$R/sdk
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp --tmpfs /tmp/w:rw,exec,size=1g \
	-v "titan2-sdk-$R:$S:ro" -v "$HERE:/src:ro" -v "$OUT:/out" "$IMAGE" bash -c "
		set -e
		cp /src/Kbuild /src/titan2-pwm.c /tmp/w/
		make -s -C $S O=$S ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= M=/tmp/w modules
		cp /tmp/w/titan2-pwm.ko /out/"
sha256sum "$OUT/titan2-pwm.ko"
