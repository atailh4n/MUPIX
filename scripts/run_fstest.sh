#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# End-to-end QEMU verification of the 0.9-C userspace filesystem stack on
# i386, amd64 (UEFI GPT), and riscv64 (VirtIO-MMIO).
#
#   BUILD_DIR=<dir> scripts/run_fstest.sh [i386|amd64|riscv64]
#
# Runs three automated QEMU checks on disposable images (never touches host
# disks or root build/ release artifacts):
#   Boot 1: default profile (/disk) -> fstest (POSIX + fork + execve + IPC v2)
#           + fstest --write-persist + shell `echo ... > /disk/sh.txt`
#   Boot 2: reboot on the SAME disposable disk -> fstest --check-persist
#           + `cat /disk/sh.txt` + `rm /disk/sh.txt` (persistence across reboot!)
#   Boot 3: custom mount profile (/data instead of /disk) on the BYTE-IDENTICAL
#           kernel -> verifies `active mount=/data`, `ls /` shows `data`, and
#           `/disk` is absent!
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1

ARCH=${1:-i386}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

WORK=$(mktemp -d "${BUILD_DIR%/}/fstest-${ARCH}.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

if [ "$ARCH" = "amd64" ]; then
    make -j4 ARCH=amd64 BUILD_DIR="$BUILD_DIR" uefi-img >/dev/null
elif [ "$ARCH" = "riscv64" ]; then
    make -j4 ARCH=riscv64 BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
else
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" all >/dev/null
fi

# Build a custom initrd with /services.conf mounting at /data on the SAME kernel.
ALT_CONF="$WORK/services-data.conf"
sed 's/--mount \/disk/--mount \/data/' profiles/default.conf > "$ALT_CONF"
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
            b"fstest: FAIL")

def make_fat_disk(path: Path):
    fs = Fat32Builder(64 * 2048, 0, "MUPIXFS")
    fs.add_file("HELLO.TXT", b"Hello from userspace FAT32\n")
    with path.open("wb") as f:
        f.truncate(64 << 20)
        fs.write_to_file(f, 0)

def qemu_cmd(disk: Path, initrd_override: Path | None = None):
    if arch == "i386":
        initrd = initrd_override or (barch / "mupixfs.img")
        return ["qemu-system-i386", *accel_args("i386"),
                "-kernel", str(barch / "kernel.bin"),
                "-initrd", str(initrd),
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
        initrd = initrd_override or (barch / "initrd" / "mupixfs.img")
        return ["qemu-system-riscv64", *accel_args("riscv64"),
                "-M", "virt", "-m", "128M", "-nographic",
                "-kernel", str(barch / "kernel-core.bin"),
                "-initrd", str(initrd),
                "-drive", f"file={disk},format=raw,if=none,id=hd0",
                "-device", "virtio-blk-device,drive=hd0"]
    sys.exit(f"Unsupported arch {arch}")

def run_session(cmd, commands, label):
    print(f"\n=== fstest [{arch}] {label} ===")
    full = bytearray()
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
        try:
            deadline = time.monotonic() + 60
            while True:
                rem = deadline - time.monotonic()
                if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                    sys.exit(f"[{label}] Timed out waiting for MUPIX Shell")
                chunk = os.read(vm.stdout.fileno(), 4096)
                if not chunk:
                    sys.exit(f"[{label}] QEMU exited before shell prompt")
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                full.extend(chunk)
                if any(s in full for s in FAILURES):
                    sys.exit(f"[{label}] Guest failure during boot")
                norm = bytes(full).replace(b"\r", b"")
                if b"mupix:/$ " in norm.partition(b"MUPIX Shell")[2]:
                    break

            for c in commands:
                vm.stdin.write(c + b";echo @'done'@\n")
                vm.stdin.flush()
                out = bytearray()
                deadline = time.monotonic() + 90
                while True:
                    rem = deadline - time.monotonic()
                    if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                        sys.exit(f"[{label}] Timed out on {c!r}")
                    chunk = os.read(vm.stdout.fileno(), 4096)
                    if not chunk:
                        sys.exit(f"[{label}] QEMU exited during {c!r}")
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    full.extend(chunk)
                    out.extend(chunk)
                    if any(s in out for s in FAILURES):
                        sys.exit(f"[{label}] Guest failure during {c!r}")
                    norm = bytes(out).replace(b"\r", b"")
                    if b"@done@" in norm and b"mupix:/$ " in norm.partition(b"@done@")[2]:
                        break

            vm.stdin.write(b"shutdown\n")
            vm.stdin.flush()
            try:
                vm.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pass
        finally:
            vm.terminate()
    return bytes(full).replace(b"\r", b"")

# Prepare primary disposable disk (on amd64, a writable copy of the UEFI GPT FAT32 image).
disk = work / "data.img"
if arch == "amd64":
    shutil.copyfile(barch / "mupix-uefi.img", disk)
else:
    make_fat_disk(disk)

# Boot 1: default /disk mount, full POSIX + IPC v2 fstest + write persistence markers.
log1 = run_session(qemu_cmd(disk), [
    b"fstest",
    b"fstest --write-persist",
    b"dactest",
    b"historytest",
    b"echo shell-reboot-marker > /disk/sh.txt",
    b"cat /disk/sh.txt",
], "Boot 1: /disk CRUD + persistence write")

assert b"[OK] vfs: /disk" not in log1, "Kernel must NOT auto-mount /disk"
assert b"fssrv: FAT32 mounted at /disk" in log1, "fssrv did not mount /disk"
assert b"fstest: PASS" in log1, "fstest did not pass in Boot 1"
assert b"dactest: PASS" in log1, "DAC identity boundary did not pass in Boot 1"
assert b"HISTORYTEST RESULT: PASS" in log1, "historytest did not pass on /disk"
assert b"shell-reboot-marker" in log1, "shell redirection to /disk/sh.txt failed"

# Boot 2: cold reboot on the EXACT SAME disk image -> verify persistence!
log2 = run_session(qemu_cmd(disk), [
    b"fstest --check-persist",
    b"cat /disk/sh.txt",
    b"rm /disk/sh.txt",
], "Boot 2: reboot persistence verification")

assert b"PASS: persist: marker bytes survived reboot" in log2, "persist.txt lost across reboot"
assert b"shell-reboot-marker" in log2, "sh.txt lost across reboot"
assert b"fstest: PASS" in log2, "fstest --check-persist failed"

# Boot 3: custom mount point (/data) on the BYTE-IDENTICAL kernel!
alt_disk = work / "alt-data.img"
if arch == "amd64":
    subprocess.run([
        sys.executable, "scripts/mk_uefi_img.py",
        str(alt_disk), "48",
        f"EFI/BOOT/BOOTX64.EFI={barch / 'BOOTX64.EFI'}",
        "boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg",
        f"boot/kernel.bin={barch / 'kernel.bin'}",
        f"boot/mupixfs.img={Path(alt_initrd)}",
    ], check=True)
    alt_cmd = qemu_cmd(alt_disk)
else:
    make_fat_disk(alt_disk)
    alt_cmd = qemu_cmd(alt_disk, Path(alt_initrd))

log3 = run_session(alt_cmd, [
    b"ls /",
    b"fstest",
    b"ls /disk",
], "Boot 3: custom /data mount on byte-identical kernel")

assert b"fssrv: FAT32 mounted at /data" in log3, "fssrv did not mount custom /data"
assert b"fstest: active mount=/data" in log3, "fstest did not discover /data"
assert b"fstest: PASS" in log3, "fstest failed on /data mount"
assert b"ls: /disk: no such file or directory" in log3, "/disk should not exist when mounted at /data"

print(f"\nPASS: userspace filesystem round trip, persistence & custom mount in QEMU ({arch})")
PY
