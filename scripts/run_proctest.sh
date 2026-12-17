#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU with a THROWAWAY initrd that carries proctest, run
# the process-server / kill test, then list processes and power off.
#
#   scripts/run_proctest.sh [i386|riscv64]
#
# The throwaway build lives in build/proctest-<arch>, so the normal build
# tree is untouched.  proctest is not in USER_PROGRAMS_SRC: it is packed
# into this image only (i386: mkmupixfs image; riscv64: the kernel's
# embedded initrd via R64_EXTRA_INITRD).
set -e

ARCH=${1:-i386}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

BD="build/proctest-$ARCH"
LOG="$BD/proctest.log"
mkdir -p "$BD"

# The test binary first: both arches need it in their initrd.
make ARCH="$ARCH" BUILD_DIR="$BD" \
    "$BD/$ARCH/user/proctest/proctest" >/dev/null

if [ "$ARCH" = "i386" ]; then
    make ARCH=i386 BUILD_DIR="$BD" proctest-initrd \
        "$BD/i386/kernel.bin" >/dev/null
    QEMU=(qemu-system-i386
        -kernel "$BD/i386/kernel.bin"
        -initrd "$BD/i386/proctest.img"
        -serial stdio -display none -no-reboot)
    BOOT_WAIT=6
else
    # riscv64 embeds its initrd in the kernel: a throwaway kernel packs
    # proctest through R64_EXTRA_INITRD.
    make ARCH=riscv64 BUILD_DIR="$BD" \
        R64_EXTRA_INITRD="$BD/riscv64/user/proctest/proctest" all >/dev/null
    QEMU=(qemu-system-riscv64 -M virt -m 128M -nographic
        -kernel "$BD/riscv64/kernel.bin")
    BOOT_WAIT=9
fi

{
    sleep "$BOOT_WAIT"
    printf 'proctest\n'
    sleep 20
    printf 'ps\n'
    sleep 4
    printf 'shutdown\n'
} | timeout 240 "${QEMU[@]}" 2>&1 | tee "$LOG" || true

echo ""
echo "---- checks ----"
grep -q 'proctest: PASS' "$LOG" || { echo "FAIL: proctest did not pass"; exit 1; }
grep -q 'proctest: FAIL' "$LOG" && { echo "FAIL: proctest reported failures"; exit 1; }
grep -q '^FAIL:' "$LOG" && { echo "FAIL: a check failed"; exit 1; }
grep -q 'procsrv' "$LOG" || { echo "FAIL: ps does not list the process server"; exit 1; }
echo "PASS: process server and kill test in QEMU ($ARCH)"
