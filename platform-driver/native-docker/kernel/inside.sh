#!/bin/bash
# Runs in the builder container. Everything here is the SDK's own source built out of tree, with the
# module forms of options that R89 has off. The -D flags and the veth header change nothing in any
# structure's layout: R89's other modules and these see the same kernel.
set -eu
T=/sdk
M="make -s -C $T O=$T ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j4"
W=$(mktemp -d)
mkdir -p "$W"/{veth,tun,llc,stp,br,ovl,fuse,mq}
cp $T/drivers/net/veth.c /port/t2-veth-compat.h "$W/veth/"
printf 'ccflags-y += -include $(src)/t2-veth-compat.h\nobj-m += veth.o\n' > "$W/veth/Kbuild"
cp $T/drivers/net/tun.c $T/drivers/net/tun_vnet.h "$W/tun/"
printf 'ccflags-y += -DCONFIG_TUN_MODULE=1\nobj-m += tun.o\n' > "$W/tun/Kbuild"
cp $T/net/llc/*.c "$W/llc/"
printf 'obj-m += llc.o\nllc-y := llc_core.o llc_input.o llc_output.o\n' > "$W/llc/Kbuild"
cp $T/net/802/stp.c "$W/stp/"
printf 'obj-m += stp.o\n' > "$W/stp/Kbuild"
cp $T/net/bridge/*.c $T/net/bridge/*.h "$W/br/"
printf 'ccflags-y += -DCONFIG_BRIDGE_MODULE=1\nobj-m += bridge.o\nbridge-y := br.o br_device.o br_fdb.o br_forward.o br_if.o br_input.o br_ioctl.o br_stp.o br_stp_bpdu.o br_stp_if.o br_stp_timer.o br_netlink.o br_netlink_tunnel.o br_arp_nd_proxy.o br_sysfs_br.o br_sysfs_if.o\n' > "$W/br/Kbuild"
cp $T/fs/overlayfs/*.c $T/fs/overlayfs/*.h "$W/ovl/"
cat $T/fs/overlayfs/Makefile > "$W/ovl/Kbuild"
cp $T/fs/fuse/*.c $T/fs/fuse/*.h "$W/fuse/"
cat $T/fs/fuse/Makefile > "$W/fuse/Kbuild"
cp /port/t2_mqueue_stub.c "$W/mq/"
printf 'obj-m += t2_mqueue_stub.o\n' > "$W/mq/Kbuild"
$M M="$W/veth" modules
$M M="$W/tun" modules
$M M="$W/llc" modules
$M M="$W/stp" KBUILD_EXTRA_SYMBOLS="$W/llc/Module.symvers" modules
$M M="$W/br" KBUILD_EXTRA_SYMBOLS="$W/llc/Module.symvers $W/stp/Module.symvers" modules
$M M="$W/ovl" CONFIG_OVERLAY_FS=m modules
$M M="$W/fuse" CONFIG_FUSE_FS=m modules
$M M="$W/mq" modules
cp "$W"/veth/veth.ko "$W"/tun/tun.ko "$W"/llc/llc.ko "$W"/stp/stp.ko "$W"/br/bridge.ko "$W"/ovl/overlay.ko "$W"/fuse/fuse.ko \
	"$W"/mq/t2_mqueue_stub.ko /out/
for k in /out/*.ko; do
	aarch64-linux-gnu-readelf -p .modinfo "$k" | sed -n "s|.*vermagic=\([^ ]*\) .*|$(basename "$k") \1|p"
done
