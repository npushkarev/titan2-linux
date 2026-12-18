#!/bin/bash
# Runs in the builder container. See build.sh. Each module gets its own make, because the vendor's Kbuild files expect
# that, and hands its symbols to the next.
set -eu
S=/var/lib/titan2-native-dev/$R/sdk
V=/vendor
W=/tmp/w
L=$W/log
C=$W/vendor/mediatek/kernel_modules/connectivity
A=$W/connadp
INC=$W/inc
mkdir -p "$L" "$C/wlan/core" "$A" "$INC" "$W/plat" "$W/cfg80211" "$W/bluetooth" "$W/vhci" "$W/crypto"

E=$V/external-modules/connectivity
cp -R "$E/conninfra" "$E/connfem" "$E/common" "$E/bt" "$C/"
cp -R "$E/wlan/adaptor" "$C/wlan/"
cp -R "$E/wlan/core/gen4m" "$C/wlan/core/"
cp -R "$V/device-modules/drivers/misc/mediatek/connectivity/." "$A/"
cp -R "$S/net/wireless/." "$W/cfg80211/"
cp -R "$S/net/bluetooth/." "$W/bluetooth/"
cp "$S/drivers/bluetooth/hci_vhci.c" "$W/vhci/"
cp "$S/crypto/kpp.c" "$S/crypto/ecc.c" "$S/crypto/ecdh.c" "$S/crypto/ecdh_helper.c" "$S/crypto/ecc_curve_defs.h" "$W/crypto/"
cp /port/t2-conn-plat.c "$W/plat/"
python3 -I -B /port/port.py "$C" "$A" "$W/cfg80211" "$W/bluetooth" "$S" "$INC/netdevice-r89.h"
NV=$INC/netdevice-r89.h

MAKEK="make -k -s -C $S O=$S ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j$(nproc)"
VENDOR="TOP=$W DEVICE_MODULES_PATH=$V/device-modules"
# MODPOST_WARN: a vendor module may name a symbol of the next one. Undefined symbols are counted at the end.
FLAGS="-I/port/compat -include /port/compat/t2-conn-compat.h -idirafter $V/device-modules/include -idirafter $V/device-modules/drivers/gpu/drm/mediatek/mediatek_v2 -Wno-error -Wno-missing-prototypes -Wno-missing-braces -fmax-errors=0"
build() { # name directory make-arguments...
	local name=$1 dir=$2
	shift 2
	if ! (cd "$dir" && $MAKEK M="$PWD" "$@" modules) > "$L/$name.log" 2>&1; then
		echo "$name: make failed"
	fi
	echo "$name: errors $(grep -c ' error:' "$L/$name.log" || true), warnings $(grep -c ' warning:' "$L/$name.log" || true)"
	grep -E ' error:|fatal error' "$L/$name.log" | cut -c1-200 | head -30 || true
}

# Every field of net_device must sit where R89 has it, in both views, or everything that touches an interface is wrong.
mkdir -p "$W/layout"
cd "$W/layout"
cat > a.c <<X
#include <linux/module.h>
#include <linux/netdevice.h>
const unsigned long t2_layout[] = { sizeof(struct net_device), offsetof(struct net_device, ml_priv),
	offsetof(struct net_device, dev), offsetof(struct net_device, priv_len), offsetof(struct net_device, name),
	offsetof(struct net_device, dev_addr), offsetof(struct net_device, rtnl_link_ops), offsetof(struct net_device, watchdog_timeo) };
MODULE_LICENSE("GPL");
X
cp a.c b.c
cat > Kbuild <<X
obj-m += a.o b.o
CFLAGS_b.o := -include $NV -DCONFIG_CFG80211_MODULE=1
X
$MAKEK M="$PWD" modules > "$L/layout.log" 2>&1
aarch64-linux-gnu-objcopy -O binary --only-section=.rodata a.o a.bin
aarch64-linux-gnu-objcopy -O binary --only-section=.rodata b.o b.bin
cmp a.bin b.bin || { echo "the ml_priv union changed net_device's layout"; exit 1; }
echo "net_device: $(od -A n -t u8 a.bin | tr -s ' \n' ' ')"

# The rails, the domain and the file reader, first because everything depends on them.
cd "$W/plat"
echo 'obj-m += t2-conn-plat.o' > Kbuild
build t2-conn-plat "$PWD"
P=$W/plat/Module.symvers

build connadp "$A" CONFIG_MTK_COMBO=m $VENDOR KBUILD_EXTRA_SYMBOLS="$P" KBUILD_MODPOST_WARN=1 \
	KCFLAGS="$FLAGS -I$A/common -I$A/power_throttling"
ADP=$A/Module.symvers
build connfem "$C/connfem" CONFIG_MTK_COMBO_CHIP_CONSYS_6878=y $VENDOR KBUILD_EXTRA_SYMBOLS="$P" KBUILD_MODPOST_WARN=1 KCFLAGS="$FLAGS"
FEM=$C/connfem/Module.symvers
# The C define matters: the 6878 entries of apconninfra_of_ids hold NULL without it, and conninfra then has no device.
# The log path define is stock's. Without it the Wi-Fi firmware's own text goes to the kernel log, addresses and all.
build conninfra "$C/conninfra" CONFIG_MTK_COMBO_CHIP_CONSYS_6878=y $VENDOR KBUILD_EXTRA_SYMBOLS="$P $ADP" KBUILD_MODPOST_WARN=1 \
	KCFLAGS="$FLAGS -DCONFIG_MTK_COMBO_CHIP_CONSYS_6878=1 -DCONFIG_MTK_CONNSYS_DEDICATED_LOG_PATH=1"
INF=$C/conninfra/Module.symvers
aarch64-linux-gnu-readelf -rW "$C/conninfra/conn_drv/connv2/platform/consys_hw_plat_data.o" | grep -q mt6878_6637_plat_data ||
	{ echo "apconninfra_of_ids has no 6637 data"; exit 1; }

# Bluetooth core, out of tree: the crypto it needs, then the core, then the virtual controller and the vendor's driver.
cd "$W/crypto"
cat > Kbuild <<X
obj-m += kpp.o ecc.o ecdh_generic.o
ecdh_generic-y := ecdh.o ecdh_helper.o
X
build crypto "$PWD" KCFLAGS="-I$S/crypto -Wno-error"
CR=$W/crypto/Module.symvers
BT_DEFS="-DCONFIG_BT_MODULE=1 -DCONFIG_BT_BREDR=1 -DCONFIG_BT_LE=1 -DCONFIG_BT_LE_L2CAP_ECRED=1"
build bluetooth "$W/bluetooth" CONFIG_BT=m CONFIG_BT_BREDR=y CONFIG_BT_LE=y CONFIG_BT_LE_L2CAP_ECRED=y CONFIG_BT_DEBUGFS=n \
	KBUILD_EXTRA_SYMBOLS="$CR" KCFLAGS="$BT_DEFS -Wno-error"
BLU=$W/bluetooth/Module.symvers
cd "$W/vhci"
echo 'obj-m += hci_vhci.o' > Kbuild
build hci_vhci "$PWD" KBUILD_EXTRA_SYMBOLS="$BLU" KCFLAGS="$BT_DEFS -Wno-error"
# TARGET_BUILD_VARIANT=user here and in gen4m: anything else builds gen4m's ASSERT as panic(), which stock's has not got,
# and R89 does not restart after a panic. conninfra stays as it is, because stock's writes build mode 0 to the firmware.
build bt_drv_6878 "$C/bt/mt66xx/6878" BT_PLATFORM=6878 LOG_TAG='[BT_Drv][btif]' TARGET_BUILD_VARIANT=user CONFIG_MTK_COMBO_CHIP_CONSYS_6878=y $VENDOR \
	KBUILD_EXTRA_SYMBOLS="$BLU $INF $FEM $ADP $P" KBUILD_MODPOST_WARN=1 KCFLAGS="$FLAGS $BT_DEFS -DCONFIG_MTK_COMBO_CHIP_CONSYS_6878=1"

# Wi-Fi: cfg80211 and gen4m both see the union header. No regulatory.db: gen4m applies its own table.
build wmt_chrdev_wifi "$C/wlan/adaptor" CONNAC_VER=2_0 MODULE_NAME=wmt_chrdev_wifi_connac2 $VENDOR \
	KBUILD_EXTRA_SYMBOLS="$INF $ADP $P" KBUILD_MODPOST_WARN=1 KCFLAGS="$FLAGS"
CHR=$C/wlan/adaptor/Module.symvers
# No CRDA either: nothing here would answer it, and the core would ask again every three seconds, for good.
build cfg80211 "$W/cfg80211" CONFIG_CFG80211=m KCFLAGS="-include $NV -DCONFIG_CFG80211_MODULE=1 -I$S/net/wireless -Wno-error"
CFG=$W/cfg80211/Module.symvers
build gen4m "$C/wlan/core/gen4m" SEGMENT=SP MODULE_NAME=wlan_drv_gen4m_6878 WM_RAM=mobile TARGET_BUILD_VARIANT=user CONFIG_MTK_ADVANCED_80211_MLO=y \
	CONFIG_MTK_CONNSYS_DEDICATED_LOG_PATH=y $VENDOR KBUILD_EXTRA_SYMBOLS="$CFG $CHR $INF $FEM $ADP $P" KBUILD_MODPOST_WARN=1 \
	KCFLAGS="-include $NV -DCONFIG_CFG80211_MODULE=1 $FLAGS"

KOS="$W/plat/t2-conn-plat.ko $A/connadp.ko $C/connfem/connfem.ko $C/conninfra/conninfra.ko
	$W/crypto/kpp.ko $W/crypto/ecc.ko $W/crypto/ecdh_generic.ko $W/bluetooth/bluetooth.ko $W/vhci/hci_vhci.ko
	$C/bt/mt66xx/6878/bt_drv_6878.ko $C/wlan/adaptor/wmt_chrdev_wifi_connac2.ko $W/cfg80211/cfg80211.ko
	$C/wlan/core/gen4m/wlan_drv_gen4m_6878.ko"
cat "$S/Module.symvers" "$P" "$ADP" "$FEM" "$INF" "$CR" "$BLU" "$CHR" "$CFG" | cut -f2 | sort -u > "$L/known"
status=0
for k in $KOS; do
	[ -f "$k" ] || { echo "missing $k"; status=1; continue; }
	n=$(basename "$k" .ko)
	aarch64-linux-gnu-nm -u "$k" | awk '{print $2}' | sort -u > "$L/$n.und"
	comm -23 "$L/$n.und" "$L/known" > "$L/$n.missing"
	echo "$n: $(wc -l < "$L/$n.und") imports, $(wc -l < "$L/$n.missing") undefined; $(aarch64-linux-gnu-readelf -p .modinfo "$k" | sed -n 's/.*\(depends=.*\)/\1/p')"
	sed 's/^/  undefined: /' "$L/$n.missing"
	[ -s "$L/$n.missing" ] && status=1
	# Nothing here may print an address. A format left in a header would show here.
	a=$(aarch64-linux-gnu-strings -a "$k" | grep -cE '%p[mM]' || true)
	[ "$a" = 0 ] || { echo "  $a address formats left"; aarch64-linux-gnu-strings -a "$k" | grep -E '%p[mM]' | cut -c1-100 | head -5; status=1; }
	# Nor a fuse word, nor a panic: each of these has happened here by leaving out a flag.
	a=$(aarch64-linux-gnu-strings -a "$k" | grep -cE 'efuse = \[|Chip info = |slop_molecule=' || true)
	[ "$a" = 0 ] || { echo "  $a fuse log formats left"; status=1; }
	if aarch64-linux-gnu-nm -u "$k" | grep -qE ' panic$'; then echo "  this module can panic the phone"; status=1; fi
	aarch64-linux-gnu-strip --strip-debug -o "/out/$n.ko" "$k"
done
aarch64-linux-gnu-nm "$C/conninfra/conninfra.ko" | grep -q conninfra_dbg_set_fw_log_mode || { echo "firmware text goes to the kernel log"; status=1; }
for k in "$C/conninfra/conninfra.ko" "$C/bt/mt66xx/6878/bt_drv_6878.ko" "$C/wlan/core/gen4m/wlan_drv_gen4m_6878.ko"; do
	if aarch64-linux-gnu-nm "$k" | grep -q ' cleanup_module$'; then echo "$k can still be unloaded"; status=1; fi
done
# A mismatch here would change struct cfg80211_ops on one side only.
if grep -rl --include='*.cmd' -e '-DCONFIG_NL80211_TESTMODE' "$C/wlan/core/gen4m" | head -1 | grep -q .; then
	echo "gen4m has NL80211_TESTMODE and cfg80211 does not"
	status=1
fi
echo "vermagic: $(aarch64-linux-gnu-readelf -p .modinfo "$W/plat/t2-conn-plat.ko" | sed -n 's/.*vermagic=//p')"
exit $status
