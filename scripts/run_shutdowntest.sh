#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# End-to-end shutdown coordinator tests (plan 0.10-03 B6d) on one arch.
#
#   BUILD_DIR=<dir> scripts/run_shutdowntest.sh [i386|amd64|riscv64]
#
# Four QEMU scenarios:
#   dry-run  powerctl quiesce --dry-run lists bindings and changes nothing
#   quiesce  the whole chain runs to DMA_VERIFY in phase order and returns
#            a summary instead of powering off
#   poweroff write a file, power off (QEMU exits), boot again and read it
#            back: the sync ran before fs/block were stopped
#   reboot   powerctl reboot resets the machine: the boot banner appears
#            a second time
# Every scenario also fails on an ABORT record or a guest fault.
set -euo pipefail

ARCH=${1:-i386}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

WORK=$(mktemp -d "${BUILD_DIR%/}/shutdowntest-${ARCH}.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

KERNEL=""
INITRD=""
UEFI=""
case "$ARCH" in
    i386)
        make -j4 ARCH=i386 BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
        KERNEL="$BUILD_DIR/i386/kernel.bin"
        INITRD="$BUILD_DIR/i386/mupixfs.img"
        ;;
    riscv64)
        make -j4 ARCH=riscv64 BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
        KERNEL="$BUILD_DIR/riscv64/kernel-core.bin"
        INITRD="$BUILD_DIR/riscv64/initrd/mupixfs.img"
        ;;
    amd64)
        make -j4 ARCH=amd64 BUILD_DIR="$BUILD_DIR" uefi-img >/dev/null
        UEFI="$BUILD_DIR/amd64/mupix-uefi.img"
        ;;
    *)
        echo "shutdowntest: unsupported architecture $ARCH" >&2
        exit 1
        ;;
esac

python3 - "$ARCH" "$WORK" "$KERNEL" "$INITRD" "$UEFI" <<'PY'
import os
import re
import select
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path("scripts").resolve()))
from qemu_accel import accel_args
from mk_uefi_img import Fat32Builder

arch, work_dir, kernel, initrd, uefi = sys.argv[1:6]
work = Path(work_dir)

FAILURES = (b"PANIC", b"[FAULT]", b"PAGE FAULT", b"[trap] user",
            b"stack smashing", b"ABORT at",
            b"powerctl: poweroff aborted", b"powerctl: reboot aborted",
            b"powerctl: quiesce aborted")


def make_data_disk(path: Path):
    fs = Fat32Builder(64 * 2048, 0, "SHUTDOWN")
    fs.add_file("SEED.TXT", b"seed\n")
    with path.open("wb") as f:
        f.truncate(64 << 20)
        fs.write_to_file(f, 0)


def qemu_cmd(data_disk, no_reboot):
    if arch == "i386":
        cmd = ["qemu-system-i386", *accel_args("i386"), "-m", "256M",
               "-smp", "2", "-kernel", kernel, "-initrd", initrd]
        if data_disk:
            cmd += ["-drive", f"file={data_disk},format=raw,if=ide,index=0"]
        cmd += ["-serial", "stdio", "-display", "none"]
    elif arch == "riscv64":
        cmd = ["qemu-system-riscv64", *accel_args("riscv64"), "-M", "virt",
               "-m", "128M", "-smp", "2", "-nographic",
               "-kernel", kernel, "-initrd", initrd]
        if data_disk:
            cmd += ["-drive", f"file={data_disk},format=raw,if=none,id=hd0",
                    "-device", "virtio-blk-device,drive=hd0"]
    else:
        from run_amd64 import firmware
        qemu = shutil.which(os.getenv("QEMU_X86_64") or "qemu-system-x86_64")
        if not qemu:
            sys.exit("Missing qemu-system-x86_64")
        # -M pc keeps the UEFI image on legacy IDE, which the in-kernel ATA
        # driver serves: the ESP is also the FAT32 volume fssrv mounts, so a
        # copy of the image is the boot disk and the persistent data disk.
        cmd = [qemu, *accel_args("amd64"), "-M", "pc", "-m", "512M",
               "-smp", "2", *firmware(qemu),
               "-drive", f"file={data_disk},format=raw,if=ide,index=0",
               "-serial", "stdio", "-display", "none"]
    if no_reboot:
        cmd += ["-no-reboot"]
    return cmd


class Session:
    def __init__(self, cmd):
        self.vm = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE)
        self.out = bytearray()

    def read(self, timeout):
        if not select.select([self.vm.stdout], [], [], timeout)[0]:
            return False
        chunk = os.read(self.vm.stdout.fileno(), 4096)
        if not chunk:
            return False
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        self.out.extend(chunk)
        return True

    def text(self):
        return bytes(self.out).replace(b"\r", b"").decode(errors="replace")

    def wait_for_prompt(self, timeout=90):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.read(0.5)
            if "MUPIX Shell" in self.text() and "mupix:/$ " in self.text():
                return
            if self.vm.poll() is not None:
                sys.exit("QEMU exited before the shell prompt")
        sys.exit("Timed out waiting for the shell prompt")

    def send(self, line):
        self.vm.stdin.write(line.encode() + b"\n")
        self.vm.stdin.flush()

    def run(self, line, expect, timeout=120, expect_exit=False,
            min_matches=1):
        """Send @line and read until every regex in @expect matched."""
        self.send(line)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            exited = self.vm.poll() is not None
            if not exited:
                self.read(0.5)
            text = self.text()
            if any(f.decode() in text for f in FAILURES):
                sys.exit(f"Guest failure during {line!r}")
            matched = all(len(re.findall(p, text)) >= min_matches
                          for p in expect)
            if matched and (not exited or expect_exit):
                return
            if exited:
                sys.exit(f"QEMU exited unexpectedly during {line!r}")
        sys.exit(f"Timed out waiting for {expect!r} after {line!r}")

    def close(self):
        if self.vm.poll() is None:
            self.vm.terminate()
        try:
            self.vm.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.vm.kill()


PHASES = ["FREEZE", "SESSIONS_DOWN", "SYNC", "UNMOUNT", "STOP_FS",
          "FLUSH_BLOCK", "STOP_BLOCK", "UNBIND", "DMA_VERIFY"]


def check_phase_order(text, *, final=None):
    idx = []
    for phase in PHASES:
        match = re.search(r"\[init\] shutdown " + phase + r":", text)
        if not match:
            sys.exit(f"Missing shutdown phase {phase} in the guest log")
        idx.append(match.start())
    if idx != sorted(idx):
        sys.exit("Shutdown phases are out of order")
    if final is not None:
        if "[init] shutdown " + final + ":" not in text:
            sys.exit(f"Missing final shutdown phase {final}")


def run_scenario(name, data_disk, line, expect, *, no_reboot=True,
                 expect_exit=False, min_matches=1, phases=None,
                 final=None, timeout=120):
    print(f"\n=== shutdowntest [{arch}] {name} ===")
    s = Session(qemu_cmd(data_disk, no_reboot))
    try:
        s.wait_for_prompt()
        s.run(line, expect, timeout=timeout, expect_exit=expect_exit,
              min_matches=min_matches)
        text = s.text()
        if phases:
            check_phase_order(text, final=final)
        if "shutdown ABORT" in text:
            sys.exit(f"{name}: the coordinator aborted")
    finally:
        s.close()
    print(f"PASS: {name}")


data = work / "data.img"
if arch != "amd64":
    make_data_disk(data)
else:
    data = work / "uefi.img"
    shutil.copyfile(uefi, data)

run_scenario("dry-run", data, "powerctl quiesce --dry-run;drvctl list",
             [r"powerctl: quiesce dry-run \(read-only\)",
              r"no state changed", r"ID  GEN"])

# On amd64 the session runs on the display terminal, which the chain stops:
# powerctl's own summary is then written to a dead endpoint and only init's
# records remain visible on the serial console.
quiesce_expect = [r"\[init\] shutdown DMA_VERIFY: quiesce complete"]
if arch != "amd64":
    quiesce_expect += [r"powerctl: quiesce complete at DMA_VERIFY",
                       r"powerctl: quiesce verify bound=0"]
run_scenario("quiesce", data, "powerctl quiesce", quiesce_expect,
             phases=True, final="DMA_VERIFY")

# A fresh disk for the persistence pair: the first boot powers off, the
# second one reads the file back from the same image.
persist = work / "persist.img"
if arch != "amd64":
    make_data_disk(persist)
else:
    persist = work / "uefi-persist.img"
    shutil.copyfile(uefi, persist)

run_scenario("poweroff", persist,
             "echo SHUTDOWN-MARK > /disk/SD.TXT;powerctl poweroff",
             [r"\[init\] shutdown FINAL_LOG:"], expect_exit=True,
             phases=True, final="FINAL_LOG")

print(f"\n=== shutdowntest [{arch}] persistence after poweroff ===")
s = Session(qemu_cmd(persist, True))
try:
    s.wait_for_prompt()
    s.run("cat /disk/SD.TXT", [r"SHUTDOWN-MARK"])
finally:
    s.close()
print("PASS: persistence")

run_scenario("reboot", data, "powerctl reboot", [r"Kernel loaded\."],
             no_reboot=False, min_matches=2, timeout=180)

print(f"\nPASS: shutdown coordinator in QEMU ({arch})")
PY
