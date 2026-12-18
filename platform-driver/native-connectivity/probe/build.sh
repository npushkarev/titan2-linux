#!/bin/bash
# Builds the probe against the running kernel's SDK.   build.sh OUTPUT.ko
set -eu
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(cd "$(dirname "$1")" && pwd)
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp -v "titan2-sdk-$R:/var/lib/titan2-native-dev/$R/sdk:ro" -v "$HERE:/src:ro" -v "$OUT:/out" "$IMAGE" bash -c '
	set -e
	mkdir -p /tmp/w && cp /src/titan2-conn-probe.c /src/Makefile /tmp/w/
	S=/var/lib/titan2-native-dev/'"$R"'/sdk
	make -s -C "$S" "O=$S" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= M=/tmp/w modules
	cp /tmp/w/titan2-conn-probe.ko /out/'"$(basename "$1")"'
'
