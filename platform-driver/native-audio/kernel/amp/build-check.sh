#!/bin/bash
# Compile trial: the whole sound set with port-amp.patch applied, on a copy, leaving the tree as it is. Once the patch
# is in the tree, ../build.sh does this by itself. Everything builds inside the container, and only the modules and the
# compiler's log come out.
#   build-check.sh VENDOR_TREE OUTPUT_DIR
set -eu
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
VENDOR=$1
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
COPY=$(mktemp -d)
trap 'rm -rf "${COPY:?}"' EXIT
mkdir -p "$COPY/platform-driver/native-audio"
cp -R "$ROOT/platform-driver/native-audio/kernel" "$COPY/platform-driver/native-audio/"
rm -rf "$COPY/platform-driver/native-audio/kernel/amp/out"
mkdir -p "$COPY/platform-driver/native-audio/owner" "$COPY/ansible/roles"
cp "$ROOT/platform-driver/native-audio/owner/"* "$COPY/platform-driver/native-audio/owner/"
cp -R "$ROOT/ansible/roles/titan2_native_audio" "$COPY/ansible/roles/"
(cd "$COPY" && patch -s -p1 < "$HERE/port-amp.patch")
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp -v "titan2-sdk-$R:/var/lib/titan2-native-dev/$R/sdk:ro" \
	-v "$VENDOR:/vendor:ro" -v "$COPY/platform-driver/native-audio/kernel:/port:ro" -v "$OUT:/out" -e "R=$R" "$IMAGE" \
	bash -c 'bash /port/inside.sh; status=$?; cp /tmp/build.log /out/build.log; exit $status'
