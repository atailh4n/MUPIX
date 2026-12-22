# MUPIX

From-scratch OS: hybrid kernel + freestanding userland in C and assembly, built
with clang/lld (and nasm on i386). Three architectures: **i386** (reference
platform, complete userland), **amd64** (UEFI/GRUB Multiboot2, ELF64 userland)
and **riscv64** (OpenSBI, Sv39, virtio, SMP; runs musl).

## Build & test

- Build: `make ARCH=i386` (default), `make ARCH=amd64`, `make ARCH=riscv64`.
- Profiles: `PROFILE=bare|minimal|headless|default|full|debug`, selected in
  `profiles/*.mk`. `default` is the standard developer image; `full` adds the
  standalone `drivers/` packages and merges their manifests.
- Build system: the top-level `Makefile` includes `arch/$(ARCH)/make.config`,
  `mk/kernel.mk`, `mk/libs.mk`, `mk/user.mk` and `mk/drivers.mk`; object lists
  live there, not in one monolithic Makefile. Generated files stay under
  `build/`; the source tree stays clean.
- Drivers: standalone packages under `drivers/<pkg>/` with `driver.mk` and an
  optional `manifest.conf` are auto-discovered. They link only public
  libc/SDK headers (never `-Ikernel/include`).
- Toggles: `ENABLE_EXEC_TRACE`, `ENABLE_EXIT_TRACE`,
  `ENABLE_DAG_DEMO`, `ENABLE_DISPLAY_DEMO`, `ENABLE_DEBUG`, `ENABLE_PROBES`
  (all default off). `PROFILE=debug` turns on category-gated
  diagnostics (`KDEBUG_*`, `kernel/include/kernel/debug.h`) and probe points
  (`user/probe` over `SYS_PROBE`, `kernel/debug/probe.c`). Network protocol
  handling is in ring 3 now; there is no kernel-net toggle.
- Run: `make ARCH=... run` / `make run-headless`. amd64: `make ARCH=amd64
  uefi-img` then `run`/`run-headless` needs Python 3, `grub-mkstandalone`
  with x86_64-efi modules and OVMF; `scripts/run_amd64.py` auto-detects the
  combined/split Debian/Fedora layouts, or set `OVMF`, or both `OVMF_CODE`
  and `OVMF_VARS`. `make iso` (i386 BIOS), `make usb`, `make disk`.
- Tests: `make test` = full build + host tests; `make test-host` runs
  `scripts/run_tests.sh`. QEMU targets: `test-boot`, `test-init`,
  `test-profiles`, `test-drivers`, `test-hardware` (amd64), `blocktest`,
  `fstest`, `nettest`, `querytest`. ALWAYS run the relevant tests before
  committing.
- `make check` is not supported; use clang-tidy directly.

## Architecture

- `arch/i386`, `arch/amd64` and `arch/riscv64` are all real. Generic code in
  `kernel/`, `libs/` and `libc/` must not depend on
  one architecture; each arch provides the same-named headers (`memlayout`,
  `percpu`, `paging`, `task`, `console` backend, ...).
- Kernel and userland are separate builds over one shared C library source
  tree. The kernel compiles the freestanding pieces it needs from `libc/src/`
  (string, font8x8) into its own objects and never links the libc archive;
  userland links the full `libc/`. Shared userspace storage and network
  protocol libraries live in `libs/libblock`, `libs/libfat32` and
  `libs/libnet`, and the kernel links none of them (`test-kernel-only`,
  `test-user-only`).
- Boot: i386 Multiboot -> `kernel_main()`; amd64 UEFI GRUB Multiboot2 ->
  `kernel_main()`; riscv64 OpenSBI -> `riscv64_main()` -> `kernel_main()`
  (`kernel/main.c`), which sets up the object manager, initrd, mounts and
  enters `/init` in ring 3 / U-mode. The first user process is PID 1;
  per-CPU idle tasks have internal PID 0 and stay out of `ps`.
- Memory: higher half on all arches (i386 at 0xC0100000, riscv64/amd64 at
  0xFFFFFFFF80000000), direct map through `phys_to_virt`/`virt_to_phys`,
  per-process page directories with a shared kernel half, dynamic
  base-relative PMM bitmap, 16-bin segregated first-fit `kmalloc`, VMA list
  and user heap.
- Tasks: `sched_task_t` is a THREAD belonging to a `process_t` (address
  space, handle table, fds, credentials, cwd, VMAs). SMP scheduler with
  per-CPU run queues, spinlocks and generation-ACK TLB shootdown;
  `switch_to_task` + finish-switch/on_cpu discipline; `clone`, futex,
  per-thread TLS/errno and musl pthreads.
- Console/input: `kernel/console/` is the single console path; input events
  come from `kernel/input/` (PS/2 scancode core and USB HID via
  `drivers/usb_hid`) with keymaps in `kernel/input/keymap.c`. Legacy
  `tty_*`/`kprint` removed; do not reintroduce.
- Syscalls: one generic dispatcher `kernel/syscall/syscall.c` with an explicit
  `SYS_*`-indexed table, dispatching to `kernel/syscall/{process,memory,ipc,
  filesystem,device,time,console,system}.c`; shared `usercopy.c` validates all
  user pointers. Arch glue only builds the argument array (i386 `int 0x80`,
  riscv `ecall`, amd64 `syscall`). Syscall handlers return negative errno.
  ABI 0.20 retires kernel-side storage/network calls; keep
  `libc/include/unistd.h` and `kernel/include/kernel/syscall.h` in sync and
  bump `sdk/VERSION` + update `sdk/ABI.md` on breaking changes.
- Object manager (`kernel/object/object.c`): NT-style objects, weak names,
  `(slot, generation)` handles, `parse`/`destroy`, owner+mode checked at open.
- IPC (`kernel/ipc/`): endpoint objects, send/recv/call/reply, register-passed
  words, capability transfer, shared memory, futex/pipe; services are ring-3
  processes (`user/init` manager, `drvmgr`, `consrv`, `blksrv`, `fssrv`,
  `netsrv`, `procsrv`, `dispsrv`) discovered through the init registry.
- FS: MUPIXFS initrd (`MFF1`) read-only at `/` in `kernel/fs/`; FAT32 is in
  ring 3 (`libs/libfat32` + `user/fssrv`), block layer in `libs/libblock` +
  `user/blksrv` over `drivers/virtio_blk`, `drivers/nvme`, `drivers/ahci`.
- Networking: `libs/libnet` (Ethernet/ARP/IPv4/ICMP/UDP/DNS/TCP) and
  `user/netsrv`, with NIC drivers `drivers/virtio_net` and `drivers/e1000`;
  clients `ping`/`httpget`.
- Driver model: one device, one driver. `drvmgr` matches `/drivers.conf`
  manifests (`drivers/*/manifest.conf`); binding grants scoped MMIO/port/DMA/
  IRQ capabilities and hotplug/restart paths are covered by host suites.
- Hardening: W^X, SMEP/SMAP on amd64, stack ASLR/canaries, exception-table
  usercopy, user-pointer validation, negative-errno returns.
- SPDX: `GPL-2.0-only` headers on source/build files (the public-domain
  `font8x8` data is exempt). Respect `MAINTAINERS`; use
  `scripts/format_check.py` and `scripts/get_maintainer.py` (the `docs/`
  symlink points to the external docs repo - do not edit it from here).

## Gotchas

- `PROJECT_CONTEXT.md` is background and may lag behind the code.
- Host tests: real kernel/user sources are compiled where possible; the
  runner does not auto-discover tests - add compile+run lines to
  `scripts/run_tests.sh`.
- Adding a userspace program: add it to the component lists/rules in
  `mk/user.mk`, not directly to the top-level Makefile.
- Adding a kernel source: add it to `mk/kernel.mk`; arch objects live in
  `arch/*/make.config`.
- 64-bit division on i386 is a compiler-rt builtin we provide ourselves
  (`kernel/utility/int64_div.c`) - a build can fail on a different clang version
  if a new `uint64_t / x` appears. Prefer shifts or 32-bit math.
- Standalone driver code must not include kernel headers; public libc/SDK
  headers only.
- Never commit `build/`, `__pycache__/`, generated images or logs. Check CI
  after every push (`gh run list`); a local clang may hide a link error that
  CI's clang exposes.

## Direction (user-provided)

- Breaking changes are explicitly allowed; no backward-compat obligation.
- Prioritize a clear build chain, architecture and solid foundation.
- Avoid incremental hacks in input/keyboard; redesign subsystems.
- Remove dead/legacy layers when cleaning up rather than preserving them.
