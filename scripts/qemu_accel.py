# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""Pick QEMU accelerator flags for the host this tree runs on.

Same architecture family as the host: KVM with the host CPU model (maximum
speed).  Different family: no accelerator, because KVM is tied to the host
architecture (an x86 host cannot KVM-accelerate riscv64).  QEMU then falls
back to TCG.

Usage as a script (the Makefile uses this form):

    python3 scripts/qemu_accel.py i386   -> "-accel kvm -cpu host" on x86_64
    python3 scripts/qemu_accel.py riscv64 -> "" on x86_64

MUPIX_QEMU_ACCEL overrides the accelerator choice, for example
MUPIX_QEMU_ACCEL=tcg for deterministic timing.
"""

import os
import sys

_X86_32 = {"i386", "i486", "i586", "i686", "x86"}
_X86_64 = {"x86_64", "amd64", "x64"}


def host_arch():
    return os.uname().machine.lower()


def family(arch):
    a = arch.lower()
    if a in _X86_32 or a in _X86_64:
        return "x86"
    if a.startswith("riscv"):
        return "riscv"
    if a.startswith("aarch64") or a.startswith("arm"):
        return "arm"
    if a.startswith("ppc") or a.startswith("powerpc"):
        return "ppc"
    return a


def kvm_usable():
    return (sys.platform.startswith("linux")
            and os.path.exists("/dev/kvm")
            and os.access("/dev/kvm", os.R_OK | os.W_OK))


def accel_args(guest_arch, host_cpu=True):
    """Return a QEMU argument list accelerating ``guest_arch`` on this host."""
    override = os.getenv("MUPIX_QEMU_ACCEL")
    host = host_arch()
    if override:
        args = ["-accel", override]
        if override == "kvm" and host_cpu and family(host) == "x86" \
                and family(guest_arch) == "x86":
            args += ["-cpu", "host"]
        return args
    if family(guest_arch) == family(host) and kvm_usable():
        args = ["-accel", "kvm"]
        # -cpu host is the fastest x86 model and is valid for both the
        # i386 and x86_64 QEMU targets.  RISC-V KVM has no such model.
        if host_cpu and family(host) == "x86":
            args += ["-cpu", "host"]
        return args
    return []


if __name__ == "__main__":
    guest = sys.argv[1] if len(sys.argv) > 1 else host_arch()
    print(" ".join(accel_args(guest)))
