# MUPIX

From-scratch OS: kernel + freestanding userland in C and assembly, built with
clang/lld (and nasm on i386). Two architectures: **i386** (the reference
platform, complete userland) and **riscv64** (OpenSBI, Sv39, virtio, runs musl).

## Build & test

- Build: `make ARCH=i386` (default) or `make ARCH=riscv64`.
- All generated files go under `build/` (objects, deps, binaries, host tools,
  musl checkout). Source tree stays clean; i386 leaves `kernel.bin`/`mupixfs.img`
  symlinks at the root.
- Clean: `make clean` (removes `build/` + root symlinks); `make distclean` also
  removes `mupix.iso`.
- Toggles: `ENABLE_KMSG`, `ENABLE_EXEC_TRACE`, `ENABLE_EXIT_TRACE`,
  `ENABLE_DAG_DEMO`, `ENABLE_DISPLAY_DEMO`, `ENABLE_KERNEL_NET` (all default
  off except KMSG; KERNEL_NET defaults to 1 on i386 and 0 on riscv64).
- Run: `make run` / `make run-headless` / `make run-disk`; manual i386:
  `qemu-system-i386 -kernel build/i386/kernel.bin -initrd build/i386/mupixfs.img -serial stdio -display none -no-reboot`.
  riscv64: `qemu-system-riscv64 -M virt -m 128M -nographic -kernel build/riscv64/kernel.bin`.
- ISO (i386): `make iso` (needs grub-mkrescue). USB image: `make usb`.
- Host tests: `make test-host` (runs `scripts/run_tests.sh`, host clang).
  `make test` = full build + host tests. ALWAYS run it before committing.
- `make check` is not supported; use clang-tidy directly.
- Do not use `CMakeLists.txt`: it is an IDE file list, not a real build.

## Architecture

- `arch/i386` and `arch/riscv64` are both real. Generic code in `kernel/`,
  `libc/` must not depend on one arch; each arch provides the same-named
  headers (`memlayout`, `percpu`, `paging`, `task`, `console` backend, ...).
- Top-level `Makefile` is the source of truth for object lists and flags.
- Kernel and userland are separate builds; `libc/src` is compiled into both.
- Boot: multiboot -> `arch_init` (i386) or OpenSBI -> `riscv64_main` (riscv),
  each filling `boot_info_t` and calling `kernel_main()` (kernel/main.c), which
  does objects, initrd, mounts, the boot self-test and `arch_start_init()`.
- Memory: higher half on both arches (i386 linked at 0xC0100000, riscv at
  0xFFFFFFFF80000000), direct map through `phys_to_virt`/`virt_to_phys`
  (`arch/*/include/arch/memlayout.h`), per-process page directories with a
  shared kernel half, base-relative PMM bitmap, first-fit `kmalloc`.
- Tasks: `sched_task_t` is a THREAD belonging to a `process_t` (address
  space, handle table, fds, credentials, cwd, VMAs). SMP scheduler with
  per-CPU run queues; `switch_to_task` + finish-switch/on_cpu discipline.
- Console: single output path `console_*` (`kernel/console/console.c`); the
  arch backend is VGA+serial (i386), SBI or virtio-gpu framebuffer (riscv).
  Legacy `tty_*`/`kprint` removed; do not reintroduce.
- Syscalls: one generic dispatcher (`kernel/syscall/syscall.c`) with the table
  and all `sys_*` handlers; arch glue only builds the argument array (i386
  `int 0x80`, riscv `ecall`). Returns are negative errno (`kernel/include/kernel/errno.h`,
  Linux numbers on purpose - musl uses the same). Keep `libc/include/unistd.h`
  and `kernel/include/kernel/syscall.h` in sync.
- Object manager (`kernel/object/object.c`): NT-style objects, weak names,
  `(slot, generation)` handles, `parse`/`destroy`, owner+mode checked at open.
- IPC (`kernel/ipc/ipc.c`): endpoint objects, send/recv/call/reply, four
  register-passed words, one transferred capability per message.
- FS: MUPIXFS initrd (`MFF1`) at `/`, FAT32 at `/disk` through the Unix VFS
  (`kernel/fs/`). MUPIXFS is read-only; FAT32 supports read and write.
- Networking: generic stack (`kernel/net/`) with virtio-net on riscv64;
  i386 has no NIC driver yet.
- NIC ownership: one NIC, one driver. The kernel's virtio-net init is gated
  on `CONFIG_KERNEL_NET` (`kernel/include/kernel/config.h`; Make toggle
  `ENABLE_KERNEL_NET`): default 1 on i386 (netsrv cannot reach PCI config
  space from ring 3), default 0 on riscv64 (the ring-3 `netsrv` owns the
  device; the kernel still publishes `/devices/virtio-net`, its own `ping`
  then reports no device, and `nettest` pings through the server).
- Input: i386 PS/2 scancode set 1; riscv SBI console / virtio-input.

## Gotchas

- `docs/` is a symlink to the external docs repo (`../mupix-docs`); do not
  edit it from this repo unless asked. `PROJECT_CONTEXT.md` is background and
  may lag behind the code.
- Host tests: some compile the real kernel sources, others mirror the logic;
  see `tests/README.md`. The runner does not auto-discover tests - add
  compile+run lines to `scripts/run_tests.sh`.
- Adding a userspace program: add to `USER_PROGRAMS_SRC` and add explicit
  compile/link rules in the Makefile (no generic rule).
- 64-bit division on i386 is a compiler-rt builtin we provide ourselves
  (`kernel/utility/int64_div.c`) - a build can fail on a different clang
  version if a new `uint64_t / x` appears. Prefer shifts or 32-bit math.
- Check CI after every push (`gh run list`); a local clang may hide a link
  error that CI's clang exposes.

## Direction (user-provided)

- Breaking changes are explicitly allowed; no backward-compat obligation.
- Prioritize a clear build chain, architecture and solid foundation.
- Avoid incremental hacks in input/keyboard; redesign subsystems.
- Remove dead/legacy layers when cleaning up rather than preserving them.
