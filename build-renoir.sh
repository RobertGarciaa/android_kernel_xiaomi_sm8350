#!/bin/bash
# Standalone kernel-only build for Xiaomi Mi 11 Lite 5G (renoir / shima): Image.gz + DTBs.
# Usage: ./build-renoir.sh [out-dir]   (default /tmp/out-renoir-6.18)
set -e
SRC=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-/tmp/out-renoir-6.18}
PIXELOS=${PIXELOS:-/home/ccc/android/pixelos}
CLANG=${CLANG:-$PIXELOS/prebuilts/clang/host/linux-x86/clang-r596125/bin}
KBT=${KBT:-$PIXELOS/prebuilts/kernel-build-tools/linux-x86/bin}
export KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-localhost}
export PATH=$CLANG:$KBT:$PATH
M="make -C $SRC O=$OUT ARCH=arm64 LLVM=1 LLVM_IAS=1"
mkdir -p "$OUT"
$M gki_defconfig
$SRC/scripts/kconfig/merge_config.sh -m -O "$OUT" "$OUT/.config" \
	"$SRC/arch/arm64/configs/vendor/xiaomi_sm8350.config" \
	"$SRC/arch/arm64/configs/vendor/renoir.config" >/dev/null
$M olddefconfig
nice $M -j${JOBS:-$(nproc)} Image.gz dtbs
