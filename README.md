# <img src="https://avatars.githubusercontent.com/u/87649216?v=4" width="32" height="32" /> MUPIX (Micro, Unified, PosIX)
<p align="center">
    <img src="https://mupix-docs.vercel.app/trademarks/type-dark.png" width="128" height="128" />
    <br/>
    <img src="https://mupix-docs.vercel.app/images/mupix_screenshoot.png" width="640" height="360" />
<p/>
<p align="center">
  <img src="https://img.shields.io/github/license/atailh4n/mupix-kernel?style=flat-square" alt="GitHub License">
  <img src="https://img.shields.io/github/last-commit/atailh4n/mupix-kernel?display_timestamp=author&style=flat-square" alt="GitHub last commit">
</p>

A from-scratch operating system written in C and assembly: its own boot path,
physical and virtual memory management, an object manager with capability
handles, synchronous IPC, a Unix-style VFS over a real FAT32 filesystem, a
preemptive SMP scheduler, and a freestanding userland. Two architectures are
supported: **i386** (the reference platform, including a full userland) and
**riscv64** (OpenSBI, Sv39, virtio devices, and a userland that runs musl).

*Notes update by update: [UPDATES.md](UPDATES.md). Architecture reference:
[PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) (background notes, may lag).*

---

## Documentation

https://mupix-docs.vercel.app

The in-repo ABI contract lives in [sdk/ABI.md](sdk/ABI.md) (version in
[sdk/VERSION](sdk/VERSION)); it is what an external developer builds against.

---

## Requirements

- `clang` + `ld.lld` (the kernel and both userlands are built with LLVM)
- `nasm` (i386 assembly)
- `qemu-system-i386` and/or `qemu-system-riscv64` to run it
- `grub-mkrescue` + `xorriso` only for `make iso`
- `mkfs.fat` + `mtools` only for `make disk`
- For the musl examples: `git` and network access to fetch musl (see
  [musl/README.md](musl/README.md))

---

## Build

```bash
make ARCH=i386        # kernel + initrd for i386 (default ARCH)
make ARCH=riscv64     # kernel for riscv64 (embedded initrd)
```

Everything is generated under `build/`; the source tree stays clean (only
`kernel.bin`/`mupixfs.img` symlinks appear at the root for i386).

## Run

```bash
make run              # i386: QEMU, curses display
make run-headless     # i386: QEMU, serial only
make run-disk         # i386: boot with a FAT32 disk image at /disk
make run              # riscv64: qemu-system-riscv64 -M virt -nographic
make disk             # build build/<arch>/disk.img (FAT32 with kernel/initrd)
make iso              # i386: bootable GRUB ISO (mupix.iso)
make usb              # copy the hybrid ISO to build/mupix-usb.img for dd
```

Manual i386 launch:

```bash
qemu-system-i386 -kernel build/i386/kernel.bin -initrd build/i386/mupixfs.img -serial stdio -display none -no-reboot
```

## Tests

```bash
make test-host        # 24 host-side suites (PMM, object, FAT32, VFS, DAG, ...)
make test             # full build + host tests
```

The host suites compile the real kernel sources where possible; see
[tests/README.md](tests/README.md) for which suite tests real code and which
mirrors it.

## Layout

```
arch/        architecture-specific code (i386, riscv64)
kernel/      generic kernel: mm, fs, ipc, net, object, sched, syscall, ...
libc/        freestanding C library used by the kernel and the userland
user/        user programs (shell, utilities, servers) and init
musl/        the musl port overlay (build files only; musl itself is fetched)
sdk/         the ABI contract and example programs
tests/       host-side test suites
tools/       host tools (mkmupixfs)
iso/         the GRUB ISO template
```

## License

GPL-3.0 (see [LICENSE.txt](LICENSE.txt)).
