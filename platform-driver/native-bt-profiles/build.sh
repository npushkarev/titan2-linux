#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Builds the Bluetooth RFCOMM (with TTY) and BNEP protocol modules against the running R89
# kernel SDK, with no change to the kernel or to the reviewed connectivity-modules archive.
#   build.sh [OUTPUT_DIR]
set -eu
R=${TITAN2_NATIVE_RELEASE:-7.2.0-native-t2-vt-no-binder-native-front-r89}
IMAGE=${TITAN2_NATIVE_BUILDER_IMAGE:-telefon-native-arm64-kernel-builder:20261107-r4}
OUT=${1:-"$HOME/.cache/titan2-native/bt-profiles"}
WORK=$(mktemp -d)
trap 'rm -rf "${WORK:?}"' EXIT
mkdir -p "$OUT" "$WORK/ko"
OUT=$(cd "$OUT" && pwd)

docker run --rm -i --network=none --user "$(id -u):$(id -g)" -e HOME=/tmp \
	--tmpfs /tmp/w:rw,exec,size=2g \
	-v "titan2-sdk-$R:/var/lib/titan2-native-dev/$R/sdk:ro" \
	-v "$WORK/ko:/out" -e "R=$R" "$IMAGE" bash -s <<'INSIDE'
set -eu
S="/var/lib/titan2-native-dev/$R/sdk"
W=/tmp/w
mkdir -p "$W/rfcomm" "$W/bnep"
cp -R "$S/net/bluetooth/rfcomm/." "$W/rfcomm/"
cp -R "$S/net/bluetooth/bnep/." "$W/bnep/"

# Scrub Bluetooth MAC address formats (%pMR/%pM/%pm) just like native-connectivity/kernel/port.py.
python3 -I -B - <<'PY'
import pathlib, re
for d in (pathlib.Path('/tmp/w/rfcomm'), pathlib.Path('/tmp/w/bnep')):
    for p in d.rglob('*.c'):
        s = p.read_text(errors='surrogateescape')
        t = re.sub(r'%p[mM][FR]?', '%p', s)
        if t != s:
            p.write_text(t, errors='surrogateescape')
PY

BT_DEFS="-DCONFIG_BT_MODULE=1 -DCONFIG_BT_BREDR=1 -DCONFIG_BT_LE=1 -DCONFIG_BT_LE_L2CAP_ECRED=1 \
	-DCONFIG_BT_RFCOMM_MODULE=1 -DCONFIG_BT_RFCOMM_TTY=1 \
	-DCONFIG_BT_BNEP_MODULE=1 -DCONFIG_BT_BNEP_MC_FILTER=1 -DCONFIG_BT_BNEP_PROTO_FILTER=1"
MAKEK="make -s -C $S O=$S ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j$(nproc)"

$MAKEK M="$W/rfcomm" CONFIG_BT_RFCOMM=m CONFIG_BT_RFCOMM_TTY=y \
	KBUILD_MODPOST_WARN=1 KCFLAGS="$BT_DEFS -Wno-error" modules
$MAKEK M="$W/bnep" CONFIG_BT_BNEP=m CONFIG_BT_BNEP_MC_FILTER=y CONFIG_BT_BNEP_PROTO_FILTER=y \
	KBUILD_MODPOST_WARN=1 KCFLAGS="$BT_DEFS -Wno-error" modules

for k in "$W/rfcomm/rfcomm.ko" "$W/bnep/bnep.ko"; do
	[ -f "$k" ] || { echo "missing $k" >&2; exit 1; }
	n=$(basename "$k" .ko)
	a=$(aarch64-linux-gnu-strings -a "$k" | grep -cE '%p[mM]' || true)
	[ "$a" = 0 ] || { echo "$n: $a address formats left" >&2; exit 1; }
	if aarch64-linux-gnu-nm -u "$k" | grep -qE ' panic$'; then
		echo "$n: imports panic()" >&2
		exit 1
	fi
	aarch64-linux-gnu-strip --strip-debug -o "/out/$n.ko" "$k"
	echo "$n: vermagic=$(aarch64-linux-gnu-readelf -p .modinfo "/out/$n.ko" | sed -n 's/.*vermagic=//p')"
done
INSIDE

owner=$(tar --version 2>/dev/null | grep -q 'GNU tar' && echo '--owner=0 --group=0 --numeric-owner' || echo '--uid=0 --gid=0')
tar -C "$WORK/ko" --format=ustar $owner -czf "$OUT/bt-profiles-$R.tar.gz" rfcomm.ko bnep.ko
sha256sum "$OUT/bt-profiles-$R.tar.gz"
