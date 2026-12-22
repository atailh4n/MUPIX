#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU with a single disposable data disk owned exclusively
# by userspace (blksrv / standalone drv_virtio_blk), run blktest --rw (block.v2
# over IPC v2) and verify single-owner ownership and data restoration.
#
#   BUILD_DIR=<dir> scripts/run_blocktest.sh [i386|amd64|riscv64]
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1

ARCH=${1:-i386}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

WORK=$(mktemp -d "${BUILD_DIR%/}/blocktest-${ARCH}.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

DISK="$WORK/disk.img"
LOG="$WORK/blocktest.log"

if [ "$ARCH" = "amd64" ]; then
    make -j4 ARCH=amd64 BUILD_DIR="$BUILD_DIR" uefi-img >/dev/null
    cp "$BUILD_DIR/amd64/mupix-uefi.img" "$DISK"
    python3 - "$DISK" "$LOG" <<'PY'
import os, select, shutil, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path("scripts").resolve()))
from qemu_accel import accel_args
from run_amd64 import firmware

disk, log_path = sys.argv[1], sys.argv[2]
qemu = shutil.which(os.getenv("QEMU_X86_64") or "qemu-system-x86_64")
if not qemu:
    sys.exit("Missing qemu-system-x86_64")

args = [qemu, *accel_args("amd64"), "-M", "pc", "-m", "512M", "-smp", "2",
        *firmware(qemu),
        "-drive", f"file={disk},format=raw,if=ide,index=0",
        "-serial", "stdio", "-display", "none", "-no-reboot"]

def run_cmd(vm, cmd, out_log, timeout=60):
    vm.stdin.write(cmd + b";echo @'done'@\n")
    vm.stdin.flush()
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while True:
        rem = deadline - time.monotonic()
        if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
            sys.exit(f"Timed out during {cmd!r}")
        chunk = os.read(vm.stdout.fileno(), 4096)
        if not chunk:
            break
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        out_log.extend(chunk)
        buf.extend(chunk)
        norm = bytes(buf).replace(b"\r", b"")
        if b"@done@" in norm and b"mupix:/$ " in norm.partition(b"@done@")[2]:
            return norm

out = bytearray()
with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
    try:
        deadline = time.monotonic() + 60
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                sys.exit("Timed out waiting for MUPIX Shell")
            chunk = os.read(vm.stdout.fileno(), 4096)
            if not chunk:
                sys.exit("QEMU exited early")
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            out.extend(chunk)
            norm = bytes(out).replace(b"\r", b"")
            if b"mupix:/$ " in norm.partition(b"MUPIX Shell")[2]:
                break
        run_cmd(vm, b"blktest --rw", out, timeout=90)
        run_cmd(vm, b"blktest 9", out, timeout=20)
        run_cmd(vm, b"ls /disk", out, timeout=20)
        vm.stdin.write(b"shutdown\n")
        vm.stdin.flush()
        try:
            vm.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
    finally:
        vm.terminate()
Path(log_path).write_bytes(bytes(out))
PY
else
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" all >/dev/null
    python3 - "$DISK" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, str(Path("scripts").resolve()))
from mk_uefi_img import Fat32Builder
disk = Path(sys.argv[1])
fs = Fat32Builder(64 * 2048, 0, "BLKTEST")
fs.add_file("HELLO.TXT", b"MUPIX block test\n")
with disk.open("wb") as f:
    f.truncate(64 << 20)
    fs.write_to_file(f, 0)
PY

    ACCEL_I386=$(python3 "$ROOT/scripts/qemu_accel.py" i386)
    ACCEL_RISCV=$(python3 "$ROOT/scripts/qemu_accel.py" riscv64)
    if [ "$ARCH" = "i386" ]; then
        QEMU=(qemu-system-i386 $ACCEL_I386
            -kernel "$BUILD_DIR/i386/kernel.bin"
            -initrd "$BUILD_DIR/i386/mupixfs.img"
            -drive "file=$DISK,format=raw,if=ide,index=0"
            -serial stdio -display none -no-reboot)
        BOOT_WAIT=5
    else
        QEMU=(qemu-system-riscv64 $ACCEL_RISCV -M virt -m 128M -nographic
            -kernel "$BUILD_DIR/riscv64/kernel.bin"
            -drive "file=$DISK,format=raw,if=none,id=hd0"
            -device virtio-blk-device,drive=hd0)
        BOOT_WAIT=8
    fi

    {
        sleep "$BOOT_WAIT"
        printf 'blktest --rw\n'
        sleep 25
        printf 'blktest 9\n'
        sleep 3
        printf 'ls /disk\n'
        sleep 5
        printf 'shutdown\n'
    } | timeout 180 "${QEMU[@]}" 2>&1 | tee "$LOG" || true
fi

echo ""
echo "---- checks ----"
grep -q 'ATA PIO\|virtio-blk' "$LOG" || { echo "FAIL: no block server log line"; exit 1; }
grep -q 'blktest: PASS' "$LOG" || { echo "FAIL: block round trip"; exit 1; }
grep -q 'blktest: FAIL' "$LOG" && { echo "FAIL: blktest reported failures"; exit 1; }
grep -q 'restored last sector matches original' "$LOG" || { echo "FAIL: missing restoration check"; exit 1; }
grep -q 'no block server on fd 9' "$LOG" || { echo "FAIL: no fallback error"; exit 1; }
grep -q '\[OK\] vfs: /disk' "$LOG" && { echo "FAIL: kernel mounted /disk unexpectedly"; exit 1; }
echo "PASS: block server round trip in QEMU ($ARCH)"
