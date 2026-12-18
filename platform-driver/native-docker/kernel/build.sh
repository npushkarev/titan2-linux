#!/bin/bash
# Builds what Docker needs and R89 lacks, against the running kernel's SDK, with no change to the kernel.
#   build.sh OUTPUT_DIR
set -u
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$1
WORK=$(mktemp -d)
trap 'rm -rf "${WORK:?}"' EXIT
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
mkdir "$WORK/ko"
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp -v "titan2-sdk-$R:/sdk:ro" -v "$HERE:/port:ro" -v "$WORK/ko:/out" "$IMAGE" \
	bash /port/inside.sh || { echo "build failed"; exit 1; }
# GNU tar on Linux names the owner options differently from the Mac's bsdtar.
owner=$(tar --version 2>/dev/null | grep -q 'GNU tar' && echo '--owner=0 --group=0 --numeric-owner' || echo '--uid=0 --gid=0')
tar -C "$WORK/ko" --format=ustar $owner -czf "$OUT/docker-modules-$R.tar.gz" $(cd "$WORK/ko" && ls ./*.ko)
shasum -a 256 "$OUT/docker-modules-$R.tar.gz"
