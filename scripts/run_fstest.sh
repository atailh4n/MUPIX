#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU with the normal /disk image plus a second FAT32 disk,
# run the user-space filesystem stack (blksrv -> fssrv -> fstest), and check
# the transcript.
#
#   scripts/run_fstest.sh [i386|riscv64]
#
# The second disk is the one the user-space block server owns (hdc on the
# ATA secondary channel, vdb on virtio-mmio), so the kernel's /disk mount
# keeps its own device and in-kernel driver.  Both images carry the same
# hello.txt: fstest reads it through the ring-3 stack and through /disk and
# compares the bytes.  The shell starts blksrv and fssrv at boot; the script
# then types `fstest`, lists /disk (the in-kernel mount must still work) and
# powers off.
set -e

ARCH=${1:-i386}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

make ARCH="$ARCH" disk >/dev/null

DISK2="build/$ARCH/disk2.img"
rm -f "$DISK2"
truncate -s 64M "$DISK2"
mkfs.fat -F 32 "$DISK2" >/dev/null

# The same file on both volumes: two independent driver stacks, one content.
HELLO="build/$ARCH/hello.txt"
printf 'Hello from FAT32 through two driver stacks\n' > "$HELLO"
mcopy -o -i "build/$ARCH/disk.img" "$HELLO" ::/hello.txt
mcopy -o -i "$DISK2" "$HELLO" ::/hello.txt

LOG="build/$ARCH/fstest.log"

if [ "$ARCH" = "i386" ]; then
    QEMU=(qemu-system-i386
        -kernel build/i386/kernel.bin
        -initrd build/i386/mupixfs.img
        -drive "file=build/i386/disk.img,format=raw,if=ide,index=0"
        -drive "file=$DISK2,format=raw,if=ide,index=2"
        -serial stdio -display none -no-reboot)
    BOOT_WAIT=5
    TEST_WAIT=60
else
    QEMU=(qemu-system-riscv64 -M virt -m 128M -nographic
        -kernel build/riscv64/kernel.bin
        -drive "file=build/riscv64/disk.img,format=raw,if=none,id=hd0"
        -device virtio-blk-device,drive=hd0
        -drive "file=$DISK2,format=raw,if=none,id=hd1"
        -device virtio-blk-device,drive=hd1)
    BOOT_WAIT=8
    TEST_WAIT=60
fi

{
    sleep "$BOOT_WAIT"
    printf 'fstest\n'
    sleep "$TEST_WAIT"
    printf 'ls /disk\n'
    sleep 5
    printf 'shutdown\n'
} | timeout 300 "${QEMU[@]}" 2>&1 | tee "$LOG" || true

echo ""
echo "---- checks ----"
# The shell waits for each server's readiness handshake before starting the
# next one, and libc writes a line at a time, so whole lines are expected;
# the substrings below stay tolerant of extra text around them.
grep -q 'fssrv: FAT32 mounted' "$LOG" || { echo "FAIL: fs server did not mount"; exit 1; }
grep -q 'fstest: PASS' "$LOG" || { echo "FAIL: fstest did not pass"; exit 1; }
grep -q 'fstest: FAIL' "$LOG" && { echo "FAIL: fstest reported failures"; exit 1; }
grep -q 'PASS: hello.txt: fs server matches' "$LOG" || { echo "FAIL: no hello.txt cross-check"; exit 1; }
# The in-kernel FAT32 mount must still be alive in the same boot.
grep -q 'hello.txt' "$LOG" || { echo "FAIL: /disk listing has no hello.txt"; exit 1; }
echo "PASS: filesystem server round trip in QEMU ($ARCH)"
