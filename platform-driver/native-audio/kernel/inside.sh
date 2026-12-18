#!/bin/bash
# Runs in the builder container. See build.sh.
set -eu
S=/var/lib/titan2-native-dev/$R/sdk
V=/vendor
W=/tmp/w
K=/tmp/k
mkdir -p "$K/include/config" "$K/include/generated"
# Which options sound adds to this kernel's configuration: everything in one overlay, so every module sees the same.
export srctree=$S objtree=$K ARCH=arm64 SRCARCH=arm64 KERNELVERSION=7.2.0 PAHOLE_VERSION=125
export CC=aarch64-linux-gnu-gcc LD=aarch64-linux-gnu-ld HOSTCC=gcc HOSTCXX=g++ HOSTPKG_CONFIG=pkg-config RUSTC=rustc BINDGEN=bindgen PAHOLE=pahole
export NM=aarch64-linux-gnu-nm OBJCOPY=aarch64-linux-gnu-objcopy AS=aarch64-linux-gnu-as CLANG_FLAGS=
export CC_VERSION_TEXT="$(aarch64-linux-gnu-gcc --version 2>/dev/null | head -n 1 | sed 's/\([\$"\\\\]\)/\\\1/g')"
cd "$K"
cp "$S/.config" .config
cat >> .config <<X
CONFIG_SOUND=m
CONFIG_SND=m
CONFIG_SND_SOC=m
CONFIG_SND_DYNAMIC_MINORS=y
CONFIG_SND_MAX_CARDS=32
X
KCONFIG_CONFIG=$K/.config "$S/scripts/kconfig/conf" --syncconfig "$S/Kconfig" > "$K/log" 2>&1 || { tail "$K/log"; exit 1; }
diff <(sort "$S/include/config/auto.conf") <(sort include/config/auto.conf) | grep -E '^> CONFIG' | sed 's/^> //' > delta.conf || true
{
	echo '/* generated */'
	while IFS='=' read -r k v; do
		case "$v" in
		y) echo "#define $k 1" ;;
		m) echo "#define ${k}_MODULE 1" ;;
		*) echo "#define $k $v" ;;
		esac
	done < delta.conf
	cat <<X
#define CONFIG_DEVICE_MODULES_SND_SOC_MEDIATEK_MODULE 1
#define CONFIG_SND_SOC_MTK_SMART_PHONE_MODULE 1
#define CONFIG_SND_SOC_MTK_SRAM_MODULE 1
#define CONFIG_DEVICE_MODULES_SND_SOC_MT6878_MODULE 1
#define CONFIG_DEVICE_MODULES_SND_SOC_MT6878_MT6369_MODULE 1
#define CONFIG_DEVICE_MODULES_SND_SOC_MT6369_MODULE 1
#define CONFIG_MT6685_AUDCLK_MODULE 1
X
} > t2-sound-config.h
{
	sed -E 's/^([A-Z0-9_]+)=(.*)$/export \1 := \2/' delta.conf
	cat <<X
export CONFIG_DEVICE_MODULES_SND_SOC_MEDIATEK := m
export CONFIG_SND_SOC_MTK_SMART_PHONE := m
export CONFIG_SND_SOC_MTK_SRAM := m
export CONFIG_DEVICE_MODULES_SND_SOC_MT6878 := m
export CONFIG_DEVICE_MODULES_SND_SOC_MT6878_MT6369 := m
export CONFIG_DEVICE_MODULES_SND_SOC_MT6369 := m
X
} > t2-sound-config.mk

# One tree: the core and the vendor drivers.
mkdir -p "$W"
cp -R "$S/sound" "$W/sound"
cp "$K/t2-sound-config.h" "$K/t2-sound-config.mk" "$W/"
VW=$W/vendor
mkdir -p "$VW/sound/soc/mediatek" "$VW/sound/soc/codecs" "$VW/drivers/misc/mediatek" "$VW/drivers/mfd" "$VW/include" "$VW/stubs"
cp -R "$V/sound/soc/mediatek/common" "$V/sound/soc/mediatek/mt6878" "$V/sound/soc/mediatek/audio_dsp" "$V/sound/soc/mediatek/audio_scp" "$VW/sound/soc/mediatek/"
mkdir -p "$VW/sound/soc/mediatek/ultrasound"
cp -R "$V/sound/soc/mediatek/ultrasound/." "$VW/sound/soc/mediatek/ultrasound/"
cp "$V"/sound/soc/codecs/mt6369* "$VW/sound/soc/codecs/"
cp -R "$V/sound/soc/codecs/richtek" "$V/sound/soc/codecs/tfa98xx" "$VW/sound/soc/codecs/"
cp "$V/drivers/mfd/mt6685-audclk.c" "$VW/drivers/mfd/"
cp -R "$V/drivers/misc/mediatek/include" "$VW/drivers/misc/mediatek/include"
for d in audio_ipi adsp scp pbm; do
	cp -R "$V/drivers/misc/mediatek/$d" "$VW/drivers/misc/mediatek/" 2>/dev/null || true
done
cp -R "$V/include/." "$VW/include/" 2>/dev/null || true
find "$VW" -name Makefile -delete
cp -R /port/compat/. "$VW/stubs/"
cp /port/t2_aud_power.c "$VW/sound/soc/mediatek/mt6878/"
cp /port/t2-mt6369-pmif.c "$VW/sound/soc/codecs/"
cp /port/amp/t2-fs19.c /port/amp/t2_fs19_fw.c /port/amp/t2_fs19_fw.h /port/amp/t2_fs19_board.h /port/amp/t2-amp-id.c \
	/port/amp/t2_fw.c /port/amp/t2_fw_shim.h "$VW/sound/soc/codecs/"
cp /port/amp/t2_aud_apll2.c "$VW/sound/soc/mediatek/mt6878/"
python3 -I -B /port/port.py "$VW"

cat > "$W/Kbuild" <<X
include \$(src)/t2-sound-config.mk
subdir-ccflags-y += -include \$(src)/t2-sound-config.h
ccflags-y += -include \$(src)/t2-sound-config.h
obj-m += sound/
obj-m += vendor/
X
cat > "$VW/Kbuild" <<X
export DEVICE_MODULES_PATH := \$(src)
INC := -I\$(src)/stubs -include \$(src)/stubs/t2-audio-compat.h -I\$(src)/drivers/misc/mediatek/include -I\$(src)/drivers/misc/mediatek/include/mt-plat -I\$(src)/drivers/misc/mediatek/pbm -I\$(src)/drivers/misc/mediatek/audio_ipi/include -I\$(src)/drivers/misc/mediatek/adsp/include -I\$(src)/drivers/misc/mediatek/scp/include -I\$(src)/drivers/misc/mediatek/scp/rv -I\$(src)/sound/soc/mediatek/audio_dsp -I\$(src)/sound/soc/mediatek/common -I\$(src)/include
subdir-ccflags-y += \$(INC) -Wno-error -fmax-errors=0 -DSKIP_SB_USB_OFFLOAD -DSKIP_SB_PBM
obj-m += sound/soc/mediatek/common/ sound/soc/mediatek/mt6878/ sound/soc/codecs/
X
cat > "$VW/sound/soc/mediatek/common/Kbuild" <<X
obj-m += snd-soc-mtk-common.o mtk-afe-external.o mtk-sp-spk-amp.o
snd-soc-mtk-common-objs := mtk-afe-platform-driver.o mtk-afe-fe-dai.o mtk-mmap-ion.o mtk-sram-manager.o mtk-sp-pcm-ops.o mtk-afe-debug.o
X
cat > "$VW/sound/soc/mediatek/mt6878/Kbuild" <<X
obj-m += snd-soc-mt6878-afe.o mt6878-mt6369.o
snd-soc-mt6878-afe-objs := mt6878-afe-pcm.o mt6878-afe-clk.o mt6878-afe-gpio.o mt6878-dai-adda.o mt6878-afe-control.o mt6878-dai-i2s.o mt6878-dai-hw-gain.o mt6878-dai-src.o mt6878-dai-pcm.o mt6878-dai-hostless.o mt6878-misc-control.o mt6878-afe-cm.o t2_aud_power.o t2_aud_apll2.o
X
cat > "$VW/sound/soc/codecs/Kbuild" <<X
obj-m += snd-soc-mt6369.o t2-mt6369-pmif.o snd-soc-t2-fs19.o t2-amp-id.o
snd-soc-mt6369-objs := mt6369.o
snd-soc-t2-fs19-objs := t2-fs19.o t2_fs19_fw.o t2_fw.o
X
cd "$W"
make -k -s -C "$S" "O=$S" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j"$(nproc)" KBUILD_MODPOST_WARN=1 M="$W" modules > /tmp/build.log 2>&1 || true
grep -E 'error:|fatal error|undefined!' /tmp/build.log | cut -c1-200 | head -30 || true
find "$W" -name '*.ko' -exec cp {} /out/ \;
for name in soundcore snd snd-timer snd-pcm snd-soc-core mtk-afe-external snd-soc-mtk-common snd-soc-mt6878-afe t2-mt6369-pmif snd-soc-mt6369 mtk-sp-spk-amp snd-soc-t2-fs19 t2-amp-id mt6878-mt6369; do
	[ -f "/out/$name.ko" ] || { echo "missing $name.ko"; tail -20 /tmp/build.log | cut -c1-200; exit 1; }
done
