#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Guest test of the shutdown filesystem primitives (plan 0.10-03 B6c).
#
#   BUILD_DIR=<dir> scripts/run_fsynctest.sh [i386|amd64|riscv64]
#
# Boots a disposable FAT32 disk with fssrv started in --no-mount mode, so
# fsynctest owns the volume it tests: no kernel mount and no logd storage
# handle can keep it busy.  The guest test checks FS_OP_SYNC (block flush
# acknowledgement), FS_OP_UNMOUNT (-EBUSY with a handle count, then a real
# detach), OPEN after UNMOUNT (-ENODEV) and persistence on remount.
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1

ARCH=${1:-i386}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

WORK=$(mktemp -d "${BUILD_DIR%/}/fsynctest-${ARCH}.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

if [ "$ARCH" = "amd64" ]; then
    make -j4 ARCH=amd64 BUILD_DIR="$BUILD_DIR" uefi-img >/dev/null
elif [ "$ARCH" = "riscv64" ]; then
    make -j4 ARCH=riscv64 BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
else
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" all >/dev/null
fi

# The same kernel with fssrv serving no default mount: the test opens the
# volume itself through FS_OP_OPEN_VOLUME.
ALT_CONF="$WORK/services-nomount.conf"
sed 's/--device auto/--device auto --no-mount/' profiles/default.conf > "$ALT_CONF"
ALT_BUILD="$WORK/alt-build"
make -j4 ARCH="$ARCH" BUILD_DIR="$ALT_BUILD" INIT_PROFILE_SRC="$ALT_CONF" initrd >/dev/null

if [ "$ARCH" = "riscv64" ]; then
    ALT_INITRD="$ALT_BUILD/$ARCH/initrd/mupixfs.img"
else
    ALT_INITRD="$ALT_BUILD/$ARCH/mupixfs.img"
fi

python3 - "$ARCH" "$BUILD_DIR" "$WORK" "$ALT_INITRD" <<'PY'
import os, select, shutil, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path("scripts").resolve()))
from qemu_accel import accel_args
from mk_uefi_img import Fat32Builder

arch, build_dir, work_dir, alt_initrd = sys.argv[1:5]
work = Path(work_dir)
barch = Path(build_dir) / arch

FAILURES = (b"PANIC", b"[FAULT]", b"PAGE FAULT", b"[trap] user", b"stack smashing",
            b"fsynctest: FAIL")

def make_fat_disk(path: Path):
    fs = Fat32Builder(64 * 2048, 0, "SYNCDISK")
    fs.add_file("SEED.TXT", b"seed\n")
    with path.open("wb") as f:
        f.truncate(64 << 20)
        fs.write_to_file(f, 0)

def qemu_cmd(disk: Path):
    if arch == "i386":
        return ["qemu-system-i386", *accel_args("i386"),
                "-kernel", str(barch / "kernel.bin"),
                "-initrd", str(alt_initrd),
                "-drive", f"file={disk},format=raw,if=ide,index=0",
                "-serial", "stdio", "-display", "none", "-no-reboot"]
    if arch == "amd64":
        from run_amd64 import firmware
        qemu = shutil.which(os.getenv("QEMU_X86_64") or "qemu-system-x86_64")
        if not qemu:
            sys.exit("Missing qemu-system-x86_64")
        return [qemu, *accel_args("amd64"), "-M", "pc", "-m", "512M", "-smp", "2",
                *firmware(qemu),
                "-drive", f"file={disk},format=raw,if=ide,index=0",
                "-serial", "stdio", "-display", "none", "-no-reboot"]
    if arch == "riscv64":
        return ["qemu-system-riscv64", *accel_args("riscv64"),
                "-M", "virt", "-m", "128M", "-nographic",
                "-kernel", str(barch / "kernel-core.bin"),
                "-initrd", str(alt_initrd),
                "-drive", f"file={disk},format=raw,if=none,id=hd0",
                "-device", "virtio-blk-device,drive=hd0"]
    sys.exit(f"Unsupported arch {arch}")

print(f"\n=== fsynctest [{arch}] ===")
disk = work / "data.img"
if arch == "amd64":
    subprocess.run([
        sys.executable, "scripts/mk_uefi_img.py",
        str(disk), "48",
        f"EFI/BOOT/BOOTX64.EFI={barch / 'BOOTX64.EFI'}",
        "boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg",
        f"boot/kernel.bin={barch / 'kernel.bin'}",
        f"boot/mupixfs.img={Path(alt_initrd)}",
    ], check=True)
else:
    make_fat_disk(disk)

cmd = qemu_cmd(disk)
full = bytearray()
with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
    try:
        deadline = time.monotonic() + 90
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                sys.exit("Timed out waiting for MUPIX Shell")
            chunk = os.read(vm.stdout.fileno(), 4096)
            if not chunk:
                sys.exit("QEMU exited before the shell prompt")
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            full.extend(chunk)
            if any(s in full for s in FAILURES):
                sys.exit("Guest failure during boot")
            norm = bytes(full).replace(b"\r", b"")
            if b"mupix:/$ " in norm.partition(b"MUPIX Shell")[2]:
                break

        vm.stdin.write(b"fsynctest;echo @'sync-done'@\n")
        vm.stdin.flush()
        out = bytearray()
        deadline = time.monotonic() + 180
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                sys.exit("Timed out running fsynctest")
            chunk = os.read(vm.stdout.fileno(), 4096)
            if not chunk:
                sys.exit("QEMU exited while fsynctest ran")
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            full.extend(chunk)
            out.extend(chunk)
            if any(s in out for s in FAILURES):
                sys.exit("fsynctest reported a failure")
            norm = bytes(out).replace(b"\r", b"")
            if b"@sync-done@" in norm and b"mupix:/$ " in norm.partition(b"@sync-done@")[2]:
                break
    finally:
        vm.terminate()

text = bytes(full).replace(b"\r", b"")
assert b"[OK] vfs: /disk" not in text, "kernel auto-mounted /disk; the test needs --no-mount"
assert b"fsynctest: PASS" in text, "fsynctest did not pass"
print(f"\nPASS: FS_OP_SYNC / FS_OP_UNMOUNT in QEMU ({arch})")
PY
