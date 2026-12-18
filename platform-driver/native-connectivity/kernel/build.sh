#!/bin/bash
# Builds the connectivity modules against the running kernel's SDK, with no change to the kernel: cfg80211, Bluetooth and
# their helpers from the SDK's own tree, MediaTek's drivers from the vendor source, ported by port.py.
#   build.sh VENDOR_SOURCES OUTPUT_DIR
# VENDOR_SOURCES holds device-modules and external-modules. Everything is built in the container's tmpfs, and only the
# finished modules come out.
set -u
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
VENDOR=$(cd "$1" && pwd)
OUT=$2
WORK=$(mktemp -d)
trap 'rm -rf "${WORK:?}"' EXIT
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
mkdir "$WORK/ko"
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp --tmpfs /tmp/w:rw,exec,size=8g -v "titan2-sdk-$R:/var/lib/titan2-native-dev/$R/sdk:ro" \
	-v "$VENDOR:/vendor:ro" -v "$HERE:/port:ro" -v "$WORK/ko:/out" -e "R=$R" "$IMAGE" bash /port/inside.sh || { echo "build failed"; exit 1; }
# GNU tar on Linux names the owner options differently from the Mac's bsdtar.
owner=$(tar --version 2>/dev/null | grep -q 'GNU tar' && echo '--owner=0 --group=0 --numeric-owner' || echo '--uid=0 --gid=0')
tar -C "$WORK/ko" --format=ustar $owner -czf "$OUT/connectivity-modules-$R.tar.gz" $(cd "$WORK/ko" && ls ./*.ko)
shasum -a 256 "$OUT/connectivity-modules-$R.tar.gz"
