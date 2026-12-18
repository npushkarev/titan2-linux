#!/bin/bash
# Host test of screen-powerd in the arm64 builder image. It needs a directory with dbus-daemon,
# dbus-send, dbus-monitor, libdbus-1 and libapparmor extracted from their Ubuntu 24.04 arm64 debs,
# as the image has no D-Bus: run.sh SYSROOT [sanitize]. It shows logic and bus interface, not the
# kernel. With "sanitize" the daemon under test is an ASan and UBSan build, kept out of build/.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
sysroot=$1
"$here/build.sh"
docker run --rm --network=none -e HOME=/tmp -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
	-v "$here/..:/src:ro" -v "$here/build:/out" -v "$sysroot:/debs:ro" \
	-v "$here/../../../ansible/roles/titan2_native_session/files:/role:ro" \
	-e SANITIZE="${2:-}" \
	"${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}" bash -c '
		set -e
		gcc -O1 -Wall -Wextra -Werror -I/src/daemon/include -o /out/fake-shell \
			/src/daemon/test/fake-shell.c /usr/lib/aarch64-linux-gnu/libsystemd.so.0
		chown "$HOST_UID:$HOST_GID" /out/fake-shell
		useradd -u 4242 t2-lomiri
		mkdir -p /t
		daemon=/out/screen-powerd
		if [ -n "$SANITIZE" ]; then
			daemon=/t/screen-powerd-sanitized
			gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=gnu11 \
				-Wall -Wextra -Werror -I/src/daemon/include -o "$daemon" \
				/src/daemon/screen-powerd.c /usr/lib/aarch64-linux-gnu/libsystemd.so.0
		fi
		python3 -I /src/daemon/test/test_daemon.py "$daemon"'
