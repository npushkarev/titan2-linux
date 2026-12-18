#!/bin/bash
# Build Mesa 26.3 for the Titan 2 in an Ubuntu 24.04 arm64 container. Runs on the Mac; nothing touches the phone.
set -euxo pipefail
MESON=$(command -v meson-1.7 || command -v meson)
rm -rf /build/mesa /build/out
cp -a /src /build/mesa
cd /build/mesa
"$MESON" setup /build/out . --prefix=/opt/mesa-26.3 --libdir=lib --buildtype=release -Db_ndebug=true \
  -Dgallium-drivers=panfrost,llvmpipe -Dvulkan-drivers= -Dplatforms=wayland -Dglx=disabled -Degl=enabled -Dgbm=enabled \
  -Dgles1=disabled -Dgles2=enabled -Dopengl=true -Dglvnd=enabled -Dllvm=enabled -Dshared-llvm=enabled -Dvideo-codecs= \
  -Dgallium-va=disabled -Dgallium-rusticl=false -Dteflon=false -Dvalgrind=disabled \
  -Dlegacy-wayland=bind-wayland-display -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false 2>&1 | tail -40
ninja -C /build/out -j14
DESTDIR=/out/install ninja -C /build/out install
tar -C /out/install -czf /out/mesa-26.3-titan2.tar.gz opt
ls -la /out/mesa-26.3-titan2.tar.gz
find /out/install/opt/mesa-26.3 -maxdepth 2 | head -30
