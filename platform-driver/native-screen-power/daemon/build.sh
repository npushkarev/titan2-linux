#!/bin/bash
# Build screen-powerd on the Mac in the project's arm64 builder image (Ubuntu 24.04, the phone's
# compiler and glibc). The image has libsystemd.so.0 and no headers, so the headers of the same
# systemd version are here. Output: the given directory, default build/ next to this script.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
output=${1:-$here/build}
image=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
mkdir -p "$output"
# docker -v takes a bare name for a volume.
output=$(cd "$output" && pwd)
docker run --rm --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$here:/src:ro" -v "$output:/out" "$image" \
	gcc -O2 -g0 -std=gnu11 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -I/src/include \
	-o /out/screen-powerd /src/screen-powerd.c /usr/lib/aarch64-linux-gnu/libsystemd.so.0
