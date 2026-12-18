#!/bin/bash
# One-time setup of a Linux PC (Ubuntu, x86_64) for developing the Titan 2 with the phone on its USB port.
# Run it as yourself, not as root: it asks for the sudo password for the three system steps. Running it
# again is safe. See LINUX-HOST.md.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CACHE=${TITAN2_CACHE:-$ROOT/platform-driver/.cache}
[ -d "$CACHE" ] || CACHE=$HOME/Documents/telefon/platform-driver/.cache
RELEASE=7.2.0-native-t2-vt-no-binder-native-front-r89
step() { printf '\n== %s\n' "$*"; }

[ "$(id -u)" != 0 ] || { echo "Run this as your own user, not with sudo." >&2; exit 1; }

step "arm64 emulation, so the project's arm64 builder image runs here"
# Ubuntu's package registers qemu for arm64 binaries at every boot. Docker uses it for --platform linux/arm64.
# Ubuntu 26.04 calls the static emulators qemu-user and registers them with qemu-user-binfmt (flags POF, which
# containers need); older releases have qemu-user-static.
if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
	sudo apt-get install -y qemu-user-binfmt || sudo apt-get install -y qemu-user-static
fi
if ! command -v dtc >/dev/null 2>&1; then
	sudo apt-get install -y device-tree-compiler
fi
docker run --rm --pull=missing --platform linux/arm64 ubuntu:24.04 uname -m

step "the phone's serial console"
if id -nG | tr ' ' '\n' | grep -qx dialout; then
	echo "already in dialout"
else
	sudo usermod -aG dialout "$(id -un)"
	echo "added to dialout: log out and in again for it to apply"
fi

step "the phone's USB network link"
# Ubuntu Desktop ships /usr/lib/NetworkManager/conf.d/10-globally-managed-devices.conf which leaves
# all wired/USB Ethernet interfaces unmanaged unless overridden. Tell NetworkManager to manage USB
# gadget NICs (cdc_ether/cdc_ncm/rndis_host) so the titan2-usb link-local profile activates automatically.
nm_conf=/etc/NetworkManager/conf.d/90-titan2-usb.conf
if [ ! -f "$nm_conf" ] || ! grep -q 'driver:cdc_ether' "$nm_conf"; then
	sudo tee "$nm_conf" >/dev/null <<'EOF'
[device-titan2-usb]
match-device=driver:cdc_ether;driver:cdc_ncm;driver:rndis_host
managed=1
EOF
	sudo nmcli general reload conf
	echo "installed $nm_conf and reloaded NetworkManager config"
else
	echo "$nm_conf already there"
fi
# ModemManager probes the composite ACM+ECM gadget (1d6b:0104), claims both ttyACM0 and the
# Ethernet interface as a failed broadband modem, and causes NetworkManager to drop the NIC.
mm_rule=/etc/udev/rules.d/77-titan2-usb-no-mm.rules
if [ ! -f "$mm_rule" ] || ! grep -q 'TITAN2*' "$mm_rule"; then
	sudo tee "$mm_rule" >/dev/null <<'EOF'
ACTION!="add|change|move|bind", GOTO="titan2_mm_ignore_end"
SUBSYSTEMS=="usb", ATTRS{idVendor}=="1d6b", ATTRS{idProduct}=="0104", ATTRS{serial}=="TITAN2*", ENV{ID_MM_DEVICE_IGNORE}="1"
LABEL="titan2_mm_ignore_end"
EOF
	sudo udevadm control --reload-rules
	sudo udevadm trigger --subsystem-match=usb --attr-match=idVendor=1d6b --attr-match=idProduct=0104
	echo "installed $mm_rule (ModemManager ignore for Titan 2 USB gadget)"
else
	echo "$mm_rule already there"
fi
# The phone's USB gadget is an NCM or ECM network device with a fixed link-local address. NetworkManager
# would try DHCP on it and give up. This profile gives such devices a link-local address instead.
if nmcli -t -f NAME connection show | grep -qx titan2-usb; then
	echo "profile titan2-usb already there"
else
	sudo nmcli connection add type ethernet con-name titan2-usb ifname '*' \
		match.driver 'cdc_ncm,cdc_ether,rndis_host' connection.autoconnect-priority 10 \
		ipv4.method link-local ipv6.method disabled
fi

step "the builder image, rebuilt here from its Dockerfiles"
for r in r4; do
	tag=telefon-native-arm64-kernel-builder:20261107-$r
	if docker image inspect "$tag" >/dev/null 2>&1; then
		echo "$tag already there"
	else
		docker build --platform linux/arm64 -t "$tag" "$ROOT/platform-driver/native-builder"
	fi
done

step "the SDK of the phone's kernel"
volume=titan2-sdk-$RELEASE
if docker volume inspect "$volume" >/dev/null 2>&1; then
	echo "$volume already there"
else
	docker volume create "$volume" >/dev/null
	docker run --rm --network=none -v "$volume:/sdk" \
		-v "$CACHE/native-r89-usable-root-full-kernel-root-r1/evidence/artifacts/sdk.tar.gz:/sdk.tar.gz:ro" \
		ubuntu:24.04 tar -xzf /sdk.tar.gz -C /sdk --no-same-owner
fi

step "a test build of one module"
out=$(mktemp -d)
"$ROOT/platform-driver/native-connectivity/probe/build.sh" "$out/probe.ko" >/dev/null
strings -a "$out/probe.ko" | grep -m1 '^vermagic='
rm -rf "$out"

printf '\nDone. Plug the phone in, then: python3 -I -B ansible/bin/titan2-native-inventory\n'
