#!/bin/bash
set -euxo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends build-essential ninja-build pkg-config bison flex \
  python3-mako python3-yaml python3-packaging python3-ply python3-pyparsing python3-setuptools git ca-certificates \
  glslang-tools libexpat1-dev zlib1g-dev libzstd-dev libelf-dev libdrm-dev libwayland-dev libwayland-bin \
  libwayland-egl-backend-dev libudev-dev llvm-20-dev libclang-20-dev libclang-cpp20-dev clang-20 libclc-20-dev \
  libpolly-20-dev spirv-tools libllvmspirvlib-20-dev meson-1.7 libglvnd-dev python3-pycparser >/dev/null
