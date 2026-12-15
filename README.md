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

A from-scratch operating system in C and assembly. It is a capability-based
hybrid kernel, not a microkernel: the kernel and the hardware drivers run in
ring 0, while the service layer runs in ring 3 as separate processes over IPC.
It has its own boot path, memory management, an object manager with capability
handles, IPC, a Unix-style VFS over FAT32, a preemptive SMP scheduler and a
freestanding userland.

Two architectures are supported:

- **i386** - the reference platform, complete userland
- **riscv64** - OpenSBI, Sv39, virtio devices, SMP; runs musl

---

## Ring 0 and ring 3

The split is by mechanism, not by ideology:

- **Ring 0 (kernel):** scheduling and processes, virtual memory and the PMM,
  the object manager and IPC, the VFS and file descriptors, the syscall layer,
  PCI enumeration, the virtio transports, and the device drivers (virtio-gpu,
  virtio-net, virtio-input, ATA, VGA, ...).
- **Ring 3 (userland):** init, the shell and programs, plus the servers that
  provide policy and multiplexing over IPC endpoints: console, block,
  filesystem, network, process and display.

So MUPIX is a hybrid: a kernel with its drivers in ring 0, surrounded by a
ring-3 service layer - not a microkernel with the drivers moved out.

---

## Documentation

- Site: https://mupix-docs.vercel.app
- ABI contract: [sdk/ABI.md](sdk/ABI.md) (version in [sdk/VERSION](sdk/VERSION))
- Changelog: [UPDATES.md](UPDATES.md)
- Architecture notes: [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) (background, may lag)

---

## Requirements

- `clang` + `ld.lld`
- `nasm` (i386 assembly)
- `qemu-system-i386` and/or `qemu-system-riscv64`
- Optional: `grub-mkrescue` + `xorriso` (`make iso`), `mkfs.fat` + `mtools`
  (`make disk`), `git` + network (`make musl`)

---

## Build and run

```bash
make ARCH=i386            # kernel + initrd (default)
make ARCH=riscv64         # kernel with the embedded initrd

make run                  # boot in QEMU
make run-headless         # serial only
make run-disk             # i386: boot with a FAT32 disk at /disk
make disk                 # build build/<arch>/disk.img
make iso                  # i386: bootable GRUB ISO
make usb                  # hybrid image for dd to a USB stick

make test-host            # host-side test suites
make test                 # full build + host tests
```

Everything is generated under `build/`; the source tree stays clean.

## Layout

```
arch/      architecture code (i386, riscv64)
kernel/    generic kernel: mm, fs, ipc, net, object, sched, syscall, ...
libc/      freestanding C library (kernel and userland)
user/      user programs, servers and init
musl/      the musl port overlay (musl itself is fetched at build time)
sdk/       ABI contract and examples
tests/     host-side test suites
tools/     host tools
iso/       GRUB ISO template
```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for commit and issue guidelines.

## License

GPL-2.0 - see [LICENSE.txt](LICENSE.txt).
