#!/bin/bash
# Regenerates the module tree from the vendor source and builds every module against the running
# kernel's SDK, then packs them for the Ansible role. Runs on the Mac and does not touch the phone.
#   build.sh VENDOR_TREE OUTPUT_DIR
set -u
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
VENDOR=$1
OUT=$2
WORK=$(mktemp -d)
trap 'rm -rf "${WORK:?}"' EXIT
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
python3 -I -B "$HERE/port.py" "$VENDOR" "$WORK/src" "$HERE/compat" > "$WORK/port.log" 2>&1 || { tail -3 "$WORK/port.log"; exit 1; }
python3 -I -B "$HERE/port2.py" "$WORK/src" "$HERE" || exit 1
mkdir "$WORK/ko"
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp -v "titan2-sdk-$R:/var/lib/titan2-native-dev/$R/sdk:ro" -v "$WORK/src:/src:ro" -v "$WORK/ko:/out" "$IMAGE" bash -c '
	set -e
	mkdir -p /tmp/w && cp -R /src/. /tmp/w/
	S=/var/lib/titan2-native-dev/'"$R"'/sdk
	make -s -C "$S" "O=$S" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j"$(nproc)" M=/tmp/w modules
	cd /tmp/w
	find . -name "*.ko" -exec cp {} /out/ \;
' || exit 1
# GNU tar on Linux names the owner options differently from the Mac's bsdtar.
owner=$(tar --version 2>/dev/null | grep -q 'GNU tar' && echo '--owner=0 --group=0 --numeric-owner' || echo '--uid=0 --gid=0')
tar -C "$WORK/ko" --format=ustar $owner -czf "$OUT/modem-modules-$R.tar.gz" $(cd "$WORK/ko" && ls ./*.ko)
shasum -a 256 "$OUT/modem-modules-$R.tar.gz"
