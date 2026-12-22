# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""Boot the AMD64 UEFI image or exercise user processes over QEMU serial."""

import argparse
import os
from pathlib import Path
import shlex
import signal
import shutil
import subprocess
import sys

from qemu_accel import accel_args


def split_flash(code, variables):
    for path in (code, variables):
        if not Path(path).is_file():
            sys.exit(f"Missing OVMF flash file: {path}")
    # Keep the installed variable template pristine, including on concurrent runs.
    return ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={code}",
            "-drive", f"if=pflash,format=raw,unit=1,snapshot=on,file={variables}"]


def firmware(qemu):
    bios = os.getenv("OVMF")
    code = os.getenv("OVMF_CODE")
    variables = os.getenv("OVMF_VARS")
    if code or variables:
        if bios or not (code and variables):
            sys.exit("Set either OVMF or both OVMF_CODE and OVMF_VARS.")
        return split_flash(code, variables)
    if bios:
        if not Path(bios).is_file():
            sys.exit(f"Missing OVMF firmware: {bios}")
        return ["-bios", bios]

    # Search the QEMU installation prefix as well as system packages.
    for share in dict.fromkeys((Path(qemu).resolve().parents[1] / "share",
                                Path("/usr/share"), Path("/usr/local/share"))):
        for subdir in ("edk2/x64", "edk2/ovmf", "OVMF", "ovmf", "qemu"):
            directory = share / subdir
            for name in ("OVMF.4m.fd", "OVMF.fd"):
                if (directory / name).is_file():
                    return ["-bios", str(directory / name)]
            for suffix in ("_4M.fd", ".4m.fd", ".fd"):
                code = directory / ("OVMF_CODE" + suffix)
                variables = directory / ("OVMF_VARS" + suffix)
                if code.is_file() and variables.is_file():
                    return split_flash(code, variables)
    sys.exit("No x86-64 OVMF firmware found. Install OVMF or set OVMF=/path/to/OVMF.fd "
             "or OVMF_CODE=... OVMF_VARS=... for a matching flash pair.")


def test_ist(qemu, image):
    # GDB owns a private pipe to this VM. No network listener or real disk.
    gdb = shutil.which("gdb")
    if not gdb:
        sys.exit("test-ist requires GDB with x86-64 support")
    args = [qemu, "-accel", "tcg", "-M", "q35", "-smp", "1", "-m", "512M",
            *firmware(qemu), "-drive", f"format=raw,file={image},snapshot=on",
            "-display", "none", "-serial", "none", "-monitor", "none",
            "-no-reboot", "-S", "-gdb", "stdio"]
    kernel = Path(image).with_name("kernel.bin")
    script = Path(__file__).with_name("test_amd64_ist.gdb")
    command = [gdb, "-nx", "-batch", str(kernel),
               "-ex", "target remote | exec " + shlex.join(args), "-x", str(script)]
    with subprocess.Popen(command, start_new_session=True) as debugger:
        try:
            sys.exit(debugger.wait(timeout=60))
        except subprocess.TimeoutExpired:
            # Stop both GDB and the guest if a missing interrupt leaves
            # the debugger blocked in continue.
            os.killpg(debugger.pid, signal.SIGKILL)
            sys.exit("Timed out waiting for AMD64 exception delivery")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("run", "run-headless", "test-boot", "test-ist"))
    parser.add_argument("image")
    options = parser.parse_args()
    executable = os.getenv("QEMU_X86_64") or "qemu-system-x86_64"
    qemu = shutil.which(executable)
    if not qemu:
        sys.exit(f"Cannot run {executable!r}. Install QEMU for x86 and x64 OVMF, "
                 "or set QEMU_X86_64=/path/to/qemu-system-x86_64. "
                 "See README.md (AMD64 under QEMU).")
    if options.mode == "test-ist":
        test_ist(qemu, options.image)
    mem = os.getenv("QEMU_MEM", "512M")
    smp = os.getenv("QEMU_SMP", "2")
    args = [qemu, *accel_args("amd64"), "-M", "q35", "-m", mem, "-smp", smp,
            *firmware(qemu),
            "-drive", f"format=raw,file={options.image}", "-serial", "stdio"]
    cpu = os.getenv("QEMU_CPU")
    if cpu:
        args += ["-cpu", cpu]
    if options.mode != "run":
        args += ["-display", "none", "-no-reboot"]
    if options.mode == "test-boot":
        from test_boot import smoke_test
        smoke_test(args + ["-snapshot"])
    else:
        os.execv(qemu, args)


if __name__ == "__main__":
    main()
