#!/usr/bin/env bash
# Build spidev.ko for AP firmware whose kernel lacks it: spidev-<firmware>.ko.
#
#   scripts/build-spidev.sh
#
# The R650's radio is on SPI. ZoneDirector 10.5.1.0.282 (Linux 4.4.60) has the bus but no spidev driver. This builds the
# driver of Linux 4.4.60 (spidev/spidev.c) against the headers of the QSDK kernel, pinned by commit.
#
# A module fits one kernel build, and the AP's kernel checks neither version nor signature: before adding a firmware,
# compare its options (spidev/options-<firmware>), structure offsets and stack size.
# Needs: apt install gcc-arm-linux-gnueabi make bc
#
# Output: out/spidev/
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CROSS="${CROSS:-arm-linux-gnueabi-}"
FIRMWARE=10.5.1.0.282
KERNEL_URL=https://git.codelinaro.org/clo/qsdk/oss/kernel/linux-msm.git
KERNEL_COMMIT=0284d50dcae4d697a6d783efc2e8e38a5493a41c
KERNEL="$ROOT/build/qsdk-kernel"
MODULE="$ROOT/build/spidev"
OUT="$ROOT/out/spidev"

command -v "${CROSS}gcc" >/dev/null || { echo "${CROSS}gcc not found: apt install gcc-arm-linux-gnueabi" >&2; exit 1; }

if [[ "$(git -C "$KERNEL" rev-parse HEAD 2>/dev/null)" != "$KERNEL_COMMIT" || ! -d "$KERNEL/.git" ]]; then
  rm -rf "$KERNEL"
  git init -q "$KERNEL"
  git -C "$KERNEL" fetch -q --depth 1 "$KERNEL_URL" "$KERNEL_COMMIT"
  git -C "$KERNEL" checkout -q FETCH_HEAD
fi

# This firmware's kernel has 16 KB stacks. Built for 8 KB, the module finds the wrong thread_info and copy_from_user fails.
git -C "$KERNEL" checkout -q -- arch/arm/include/asm/thread_info.h
sed -i 's/^#define THREAD_SIZE_ORDER\t1$/#define THREAD_SIZE_ORDER\t2/' "$KERNEL/arch/arm/include/asm/thread_info.h"
grep -q $'^#define THREAD_SIZE_ORDER\t2$' "$KERNEL/arch/arm/include/asm/thread_info.h"

rm -rf "$MODULE" "$OUT"
mkdir -p "$MODULE" "$OUT"
cp "$ROOT/spidev/spidev.c" "$ROOT/spidev/Makefile" "$MODULE/"

mk() {
  make -C "$KERNEL" -j"$(nproc)" ARCH=arm CROSS_COMPILE="$CROSS" LOCALVERSION= \
    HOSTCFLAGS='-std=gnu89 -fcommon -w -O2' \
    KCFLAGS="-std=gnu89 -w -fno-pie -g0 -ffile-prefix-map=$MODULE=. -ffile-prefix-map=$KERNEL=kernel" "$@" >/dev/null
}
KCONFIG_ALLCONFIG="$ROOT/spidev/options-$FIRMWARE" mk allnoconfig
if grep -v '^#' "$ROOT/spidev/options-$FIRMWARE" | grep -vxF -f "$KERNEL/.config"; then
  echo "the kernel configuration lacks the options above" >&2
  exit 1
fi
mk modules_prepare
mk M="$MODULE" modules

cp "$MODULE/spidev.ko" "$OUT/spidev-$FIRMWARE.ko"
"${CROSS}strip" --strip-debug "$OUT/spidev-$FIRMWARE.ko"
sha256sum "$OUT"/*.ko
