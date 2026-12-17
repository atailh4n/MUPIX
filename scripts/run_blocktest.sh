#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU with the normal /disk image plus a second data disk,
# run the block-server round trip in the shell and check the transcript.
#
#   scripts/run_blocktest.sh [i386|riscv64]
#
# The second disk is the one the user-space block server owns (hdc on the
# ATA secondary channel, vdb on virtio-mmio), so the kernel's /disk mount
# keeps its own device and driver.  The shell starts blksrv at boot; the
# script then types `blktest`, lists /disk (the in-kernel mount must still
# work) and powers off.
set -e

ARCH=${1:-i386}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

make ARCH="$ARCH" disk >/dev/null

DISK2="build/$ARCH/disk2.img"
rm -f "$DISK2"
truncate -s 64M "$DISK2"
mkfs.fat -F 32 "$DISK2" >/dev/null

LOG="build/$ARCH/blocktest.log"

if [ "$ARCH" = "i386" ]; then
    QEMU=(qemu-system-i386
        -kernel build/i386/kernel.bin
        -initrd build/i386/mupixfs.img
        -drive "file=build/i386/disk.img,format=raw,if=ide,index=0"
        -drive "file=$DISK2,format=raw,if=ide,index=2"
        -serial stdio -display none -no-reboot)
    BOOT_WAIT=5
else
    QEMU=(qemu-system-riscv64 -M virt -m 128M -nographic
        -kernel build/riscv64/kernel.bin
        -drive "file=build/riscv64/disk.img,format=raw,if=none,id=hd0"
        -device virtio-blk-device,drive=hd0
        -drive "file=$DISK2,format=raw,if=none,id=hd1"
        -device virtio-blk-device,drive=hd1)
    BOOT_WAIT=8
fi

{
    sleep "$BOOT_WAIT"
    printf 'blktest\n'
    sleep 25
    printf 'blktest 9\n'
    sleep 3
    printf 'ls /disk\n'
    sleep 5
    printf 'shutdown\n'
} | timeout 180 "${QEMU[@]}" 2>&1 | tee "$LOG" || true

echo ""
echo "---- checks ----"
# The console server interleaves output at message boundaries, so the
# server's log line can be split by the shell banner: match its stable part.
grep -q 'ATA PIO\|virtio-blk' "$LOG" || { echo "FAIL: no block server log line"; exit 1; }
grep -q 'blktest: PASS' "$LOG" || { echo "FAIL: block round trip"; exit 1; }
grep -q 'blktest: FAIL' "$LOG" && { echo "FAIL: blktest reported failures"; exit 1; }
# Fallback: a descriptor with no server behind it is reported, not waited on.
grep -q 'no block server on fd 9' "$LOG" || { echo "FAIL: no fallback error"; exit 1; }
echo "PASS: block server round trip in QEMU ($ARCH)"
