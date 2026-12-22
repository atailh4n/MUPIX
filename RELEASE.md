# MUPIX 0.8.0 “Hang VCN”

17 December 2026 · SDK ABI 0.19 · GPL-2.0-or-later

The boot images use the full profile. The first userspace program always
starts as PID 1. Idle contexts stay out of `ps`. Clean shell logouts no
longer exhaust the restart budget. To boot without the service manager,
build the source with `make ARCH=amd64 PROFILE=bare run`.

The full profile packages NVMe, SATA, xHCI, USB input and storage, Intel
e1000 and Intel HDA drivers alongside VirtIO Block. AMD64 Q35 tests check
five controller bindings and USB enumeration. These checks do not establish
physical hardware support, audio playback or network connectivity.

## Boot in QEMU

Run the command for your architecture from the extracted release directory.
These examples attach no host disks. Use the serial console to run
`version`, `svcctl status drvmgr`, `drvctl drivers` and `drvctl list`.

### AMD64 · UEFI, experimental

Python 3 and x64 OVMF are required. The bundled launcher looks for firmware
in the QEMU installation and common system directories. Set `OVMF` to a
combined firmware image or set both `OVMF_CODE` and `OVMF_VARS` for a split pair.

```sh
python3 run_amd64.py run-headless MUPIX-0.8.0-amd64-uefi.img
```

### i386 · BIOS

```sh
qemu-system-i386 -m 256M -smp 2 -cdrom MUPIX-0.8.0-i386.iso -boot d -display none -serial stdio -no-reboot
```

### RISC-V 64 · QEMU virt with OpenSBI

The ELF kernel includes its initial filesystem.

```sh
qemu-system-riscv64 -M virt -m 128M -smp 2 -kernel MUPIX-0.8.0-riscv64.elf -display none -serial stdio -no-reboot
```

## Scope and verification

The release targets QEMU. Physical hardware and sustained production
workloads have not been validated. MUPIX still runs the VFS and several
drivers in kernel space. A modern PC may need storage or input drivers
that are absent from this release.

Only use disposable images for `blktest --rw`. The default `blktest` probe
is read-only. The write test temporarily changes disk contents and a crash
can interrupt restoration.

Run `sha256sum -c SHA256SUMS` in the extracted directory. The source archive
contains the build system, tests and license. The SDK archive includes the
public headers, ABI notes and sample programs. Build the examples from
the source tree with `make ARCH=amd64 sdk-examples` or substitute `i386`
or `riscv64`. See README.md in the source tree for build dependencies.
