# MUPIX (Micro, Unified, POSIX)

<p align="center">
  <a href="https://mupix-docs.vercel.app">
    <img src="https://mupix-docs.vercel.app/trademarks/logo.svg" width="256" />
  </a>
</p>

<p align="center">
  <a href="https://kreosus.com/atailh4n?utm_source=kreosus_embed&utm_medium=badge&utm_campaign=atailh4n">
    <img src="https://img.shields.io/endpoint?url=https%3A%2F%2Fkreosus.com%2Fbadge%2Fatailh4n.json&style=for-the-badge" alt="Kreosus">
  </a>
</p>

**MUPIX 0.8.0 “Hang VCN”** is a hybrid operating system written from scratch
in C and assembly. The default init supervises services and sessions as PID 1.
The driver manager matches devices to driver packages. The full profile
includes userspace drivers for VirtIO Block, NVMe, AHCI, xHCI, USB HID,
USB mass storage, Intel e1000 and HD Audio.
The kernel still handles the VFS, boot storage and several device drivers.
See the [release notes](RELEASE.md) for images and QEMU commands.

The project builds for three architectures.

- **i386** - the reference platform, complete userland
- **amd64** - experimental x86-64 port with UEFI, GRUB Multiboot2 and ELF64 userland
- **riscv64** - OpenSBI, Sv39, virtio devices, SMP; runs musl

---

## Ring 0 and ring 3

Ring 0 is the CPU mode with full access: all memory, I/O ports, page tables
and privileged instructions. Ring 3 is the restricted mode every user process
runs in; it reaches the kernel only through the syscall gate and interrupts, and
a fault there kills one process, not the machine. RISC-V has no rings: the
kernel runs in S-mode and user code in U-mode, which plays the role of ring 3.

The split below is what the code does **today**, by mechanism, not by ideology:

- **Ring 0 (kernel):** scheduling and processes, virtual memory and the PMM,
  the object manager and IPC, the VFS and file descriptors, the syscall layer,
  PCI enumeration, device grants, boot console, input and display backends.
- **Ring 3 (userland):** init and its optional [service registry](SERVICE_MODEL.md),
  sessions, programs, FAT32 mounting, network protocols and modular drivers.
  The default init passes a CALL-only discovery descriptor across exec.
  Its number is allocated at runtime. ABI 0.20 retires syscalls 85–87.
  Rebuild the kernel and user image together.

### Where it is going

The whole project moves to a microkernel level. Ring 0 keeps five mechanisms:
address spaces and memory, threads and the scheduler, IPC, the capability
table, and interrupt/MMIO/port/DMA grants. File systems, network, block, display
and input move out, and the proposed syscall table has 26 calls.
See [MICROKERNEL.md](MICROKERNEL.md) for the hierarchy, the call list and the
order of the migration.

One rule governs it: **nothing depends on anything it could do without, not
even on MUPIX's own parts.** The kernel does not know any service by name, path
or protocol, and is not built from `libc/`. The default servers (`fssrv`,
`netsrv`, ...) are written by this project but are only a reference
implementation; any program that speaks the same protocol version can replace
them, and the kernel boots with none of them present. The rule and the places
where the code still breaks it are listed in
[MICROKERNEL.md](MICROKERNEL.md#bağımlılık-kuralı).

---

## Documentation

- Site: https://mupix-docs.vercel.app
- ABI contract: [sdk/ABI.md](sdk/ABI.md) (version in [sdk/VERSION](sdk/VERSION))
- Changelog: [UPDATES.md](UPDATES.md)
- [Architecture](ARCHITECTURE.md) and [release plan](ROADMAP.md)
- [Microkernel target](MICROKERNEL.md): ring-0 core, syscall list, dependency rule, migration order
- 0.7 design notes for [IPC](IPC_V2.md), [services](SERVICE_MODEL.md) and [drivers](DRIVER_MODEL.md)
- Architecture notes: [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) (background, may lag)

---

## Requirements

- `clang`, `ld.lld` and `llvm-ar`
- `nasm` (i386 assembly)
- `qemu-system-i386` and/or `qemu-system-riscv64`
- For AMD64, Python 3 and `grub-mkstandalone` or `grub2-mkstandalone` with
  x86_64-efi modules. QEMU runs also require `qemu-system-x86_64` and x64 OVMF.
- Optional: `grub-mkrescue` + `xorriso` (`make iso`), `mkfs.fat` + `mtools`
  (`make disk`), `git` + network (`make musl`)

For an i386 BIOS ISO, install the GRUB i386-pc modules. If `mformat` is
missing, `make iso` selects those modules directly when available.
Set `GRUB_PC_DIR` for installations outside the usual GRUB directories.

---

## Build and run

```bash
make ARCH=i386            # kernel + initrd (default)
make ARCH=amd64 uefi-img  # build/amd64/mupix-uefi.img
make ARCH=riscv64         # kernel with the embedded initrd
make ARCH=amd64 PROFILE=full uefi-img  # include standalone driver packages

make run                  # boot in QEMU
make run-headless         # serial only
make run-disk             # i386: boot with a FAT32 disk at /disk
make disk                 # build build/<arch>/disk.img
make iso                  # i386: bootable GRUB ISO
make usb                  # hybrid image for dd to a USB stick

make test-host            # host-side test suites
make test                 # full build + host tests
```

Build products go under `build/`. The ISO target writes `mupix.iso` at the project root.

### Choose the first userspace program

The kernel starts the executable at `/init` in the MUPIXFS boot image. The
implementation chooses whether to run a service manager, a shell or a desktop.
The default profile uses [MUPIX init](user/init/init.c) with its own service
manager. The [bare profile](profiles/bare.mk) ships only a small
[rescue init](user/rescue/rescue.c), the shell, `ls` and `ps`. In this profile
`exit` closes the shell and Enter starts a new session.

```bash
make ARCH=amd64 PROFILE=bare run
make ARCH=amd64 kernel
make ARCH=amd64 PROFILE=bare INIT_ELF=path/to/my-init INITRD_EXTRA="path/to/my-app" initrd
```

With `PROFILE=bare INIT_ELF=...`, the image contains the supplied ELF as
`/init` and only the extra files you specify, each under its basename.
Use an executable built for the target architecture and MUPIX ABI. It starts
with the boot console on descriptors 0–2 and should stay alive and reap
children. The kernel reserves PID 1 for this program on every CPU configuration.
CPU-local idle tasks use ID 0 internally and stay out of `ps`. Other processes
and threads share the allocator starting at 2.

`make ARCH=... kernel initrd` builds the two parts separately. On x86 they
are `build/<arch>/kernel.bin` and `build/<arch>/mupixfs.img`. On RISC-V,
`make run` uses `build/riscv64/kernel-core.bin` with
`-initrd build/riscv64/initrd/mupixfs.img`. The RISC-V `all` target also
supports booting a single `kernel.bin` with an embedded image. A bootloader
initrd takes precedence over the embedded image.

### Source line counts

```bash
make loc                            # Whole repository, with component totals at the end
make loc LOC_ARGS=user              # Programs and services by directory
make loc LOC_ARGS='drivers --files' # Individual driver files and manifests
make loc LOC_ARGS=--json            # Totals, components and layers
make loc-kernel                     # All kernel sources, including shared code
make ARCH=amd64 loc                 # Files selected by the AMD64 kernel build
./scripts/kloc.py kernel              # The generic kernel directory alone
./scripts/kloc.py kernel/syscall --files
./scripts/kloc.py --arch riscv64 --no-headers --json
```

The repository report includes all architectures and optional components.
The two tables group the same files by directory and by component. Each
file counts once in the total, including all conditional compilation branches.

| Component | Sources |
| --- | --- |
| Kernel | `kernel/`, `arch/` |
| Userspace | `user/`, `drivers/`, `libc/`, userspace libraries in `libs/`, `musl/examples/` |
| Shared | `libs/virtio/` |
| Tests and SDK examples | `tests/` and `sdk/examples/` in separate rows |
| Tools and scripts | `scripts/`, `musl/build.sh` |
| Build and configuration | Makefiles, architecture settings, profiles, manifests, GRUB, musl syscall mappings and CI workflows |

Generated files under `build/`, symlinks, documentation, IDE files and
patches are excluded. Use `make loc-kernel` for the historical kernel count
including shared C, headers, assembly and linker scripts. Passing `ARCH`
on the Make command line selects a kernel-only report. Make and Clang
identify the source files and included headers without compiling the kernel.

The table shows physical lines per directory. Blank lines count separately.
A line containing both code and a comment counts as code. For scripts and
configuration files, lines starting with `#` after indentation count as comments.
Percentages use
the total line count and bars are relative to the largest row. Set
`NO_COLOR=1` for plain terminal output.

### Independent builds

`make ARCH=amd64 kernel` uses `Makefile`, `mk/kernel.mk`, `mk/libs.mk`,
`arch/`, `kernel/`, `libc/` and `libs/`. Booting into a session
also requires an initrd containing `/init`.

`make ARCH=amd64 initrd` builds the user image without `kernel/`.
The only file it reads under `arch/` is the selected target's `make.config`.
The servers link `libblock`, `libfat32` and `libnet` from
`build/<arch>/libs/user/`. These archives stay outside the kernel.

Run `make ARCH=amd64 test-kernel-only test-user-only` to check both directions
in fresh source trees. The userspace test builds the bare, default and full
profiles. All these targets also support i386 and riscv64.

### Boot tests

Run `make ARCH=amd64 QEMU_SMP=4 querytest` to check PID 1 protection,
process snapshots, child reaping and ten consecutive shell logouts. It
also restarts the console twice, kills it, then stops and starts it to
exercise direct console fallback. Five unrelated service PIDs must stay
unchanged. The same target supports i386 and riscv64 with two CPUs by default.

Run `make ARCH=amd64 test-hardware` to boot the full profile on Q35.
The test checks AHCI, NVMe, e1000, xHCI and HDA binding and uses `lsusb`
to find a keyboard, mouse and USB disk. It uses temporary disks and a
disconnected virtual NIC. It does not check audio output or network traffic.

Run `make ARCH=amd64 test-init` (also available for `i386` and `riscv64`)
to boot the default and headless profiles, verify a second rescue session,
and run a custom PID 1 without discovery. The test compares the standalone
kernels byte for byte.

Run `make ARCH=i386 test-boot`, `make ARCH=amd64 test-boot` or
`make ARCH=riscv64 test-boot` with the corresponding QEMU system emulator.
Each test boots with two CPUs, checks the VFS self-test result and exercises
processes, IPC, memory, threads, service discovery, driver inventory, DMA
mapping and live keyboard layout switching. The i386 run also covers LDT
TLS with `tlstest`. Guest faults, premature exits and timeouts fail the run.

Run `make ARCH=i386 test-drivers` (also available for `amd64` and `riscv64`)
to build an isolated full profile under `build/driver-tests/`. It adds a
virtual test bus, binds and rebinds `drv_null`, checks keyboard, disk and NIC
ownership, and verifies block I/O before and after restarting the block
service. Disk writes use disposable images. AMD64 uses the PC machine for
IDE in this test and keeps Q35 for the regular UEFI boot test. The i386 and
RISC-V runs also compare FAT32 files on two test disks. The x86 runs use
one legacy and one modern VirtIO PCI disk. All three exercise driver-manager
restart, disk rebinding and quarantine after driver death.

`blktest` defaults to read-only checks. Use `blktest --rw` only on disposable
test media. It temporarily overwrites the final sector, or the final two
sectors for an IPC v2 service. An interruption can prevent restoration.

`make test-profiles` inspects the contents of the minimal, headless, full
and default images. It also checks that disabling and restoring tests within
the full profile repacks the image without a clean build.

`vmtest` checks that protected pages reject syscall copies, including strings
and buffers crossing a page boundary. It also covers fork, restoring access,
unmapping and reusing the address, and read-only shared memory.

### AMD64 under QEMU

`make ARCH=amd64 run` opens a graphical console. Use `make ARCH=amd64 run-headless`
for serial input and output.

On Arch Linux the graphical run target needs `qemu-system-x86`, `qemu-ui-gtk`
and `edk2-ovmf`. On Debian and Ubuntu the corresponding packages are
`qemu-system-x86`, `qemu-system-gui` and `ovmf`. The launcher looks for
`qemu-system-x86_64` on `PATH`. For a custom installation, supply its
executable directly with `make ARCH=amd64 run QEMU_X86_64=/path/to/qemu-system-x86_64`.

With an x86-64 GDB installed, `make ARCH=amd64 test-ist` runs a separate
single-CPU TCG guest with a temporary disk snapshot. GDB injects NMIs
around `swapgs`, at user return and during double-fault handling. The test
deliberately invalidates the guest stack for the final return, checks the
dedicated double-fault stack and emergency serial path, then stops the VM.
The GDB connection uses a private pipe.

The launcher searches the QEMU installation prefix, `/usr/share` and
`/usr/local/share` for x64 firmware. For a custom installation, specify
one combined image or a matching pair of flash files. QEMU writes variable
changes to a temporary snapshot.

```sh
make ARCH=amd64 test-boot OVMF=/path/to/OVMF.fd
make ARCH=amd64 test-boot OVMF_CODE=/path/to/OVMF_CODE_4M.fd OVMF_VARS=/path/to/OVMF_VARS_4M.fd
```

## Layout

```
arch/      architecture code (i386, amd64, riscv64)
kernel/    generic kernel: mm, fs, ipc, object, sched, syscall, ...
libs/      block, FAT32 and network libraries, plus VirtIO queue definitions
libc/      freestanding C library for userspace
user/      user programs, servers and init
musl/      the musl port overlay (musl itself is fetched at build time)
sdk/       ABI contract and examples
tests/     host-side test suites
scripts/   host tools and test runners
iso/       GRUB ISO template
```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for commit and issue guidelines.

## License

GPL-2.0 - see [LICENSE.txt](LICENSE.txt).
