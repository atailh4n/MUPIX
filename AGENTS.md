# MUPIX

32-bit x86 (i386) educational OS: kernel + freestanding userspace, built with clang/lld/nasm. Active branch is `feature/highhalf` with uncommitted WIP.

## Build & test

- Build kernel + initrd: `make ARCH=i386` (ARCH defaults to i386). Wrapper: `./build_i386.sh`.
- All generated files go under `build/` (objects, deps, binaries, host tools). Source tree stays clean; `make` leaves only `kernel.bin`/`mupixfs.img` symlinks at root.
- Clean: `make clean` (removes `build/` + root symlinks); `make distclean` also removes `mupix.iso`.
- Toggles: `make ARCH=i386 ENABLE_KMSG=0 ENABLE_VFS=0`.
- Run: `make run` (curses) / `make run-headless`; manual: `qemu-system-i386 -kernel kernel.bin -initrd mupixfs.img -serial stdio -display none -no-reboot`.
- ISO: `make iso` (needs grub-mkrescue or xorriso).
- Host tests: `make test-host` (runs `scripts/run_tests.sh`, compiles with host clang). `make test` = full build + host tests.
- Single host test: `clang -O2 -Wall -Wextra -std=c11 -I. tests/test_<name>.c -o /tmp/test_<name> && /tmp/test_<name>`.
- `make check` is not supported after out-of-tree migration; use clang-tidy directly.
- Do not use `CMakeLists.txt`: it is an IDE file list, not a real build.

## Architecture (only i386 is real)

- `arch/arm` and `arch/riscv` `make.config` are empty stubs; only `arch/i386` builds.
- Top-level `Makefile` is the source of truth. `arch/*/make.config` `ARCH_OBJS` is stale/overridden by the Makefile.
- Kernel (`--target=i386-elf`) and userspace (`-m32`, freestanding) are separate builds. `libc/src` is compiled into both; edits affect both and require rebuilding both.
- Boot flow: multiboot -> `arch_init` -> `kmain` -> `task_create(init_wrapper)` -> ELF-loads `init` from MUPIXFS -> `enter_user_mode`.
- Console: single output path is `console_*` (`kernel/console/console.c`); VGA/serial are backends. Legacy `tty_*`/`kprint` removed; do not reintroduce.
- Memory: PMM bitmap + frame pool, `kmalloc` first-fit heap, identity-mapped paging. `malloc.h` legacy wrappers removed; use `pmm.h`/`kmalloc.h`.
- Single task type: `task_t` is an alias for `sched_task_t`; one scheduler descriptor.
- FS: read-only MUPIXFS initrd, magic `MFF1`. `tools/mkmupixfs` packs `USER_PROGRAMS`; kernel fetches files by basename.
- Syscalls: `int 0x80` dispatch table in `arch/i386/kernel/syscall.c` (1=print ... 18=meminfo); user wrapper in `libc/src/syscall.c`.
- Input: PS/2 scancode set 1 with shift/ctrl/alt/caps tracking and symbol maps; combinations (Ctrl+letter) supported. Extend modifier handling rather than special-casing.

## Gotchas

- `docs/` is a symlink to `../mupix-docs`; may be absent. `PROJECT_CONTEXT.md` is large/untracked background.
- Host tests are standalone reimplementations of kernel logic; update them when PMM/FS/ELF/libc change. The runner does not auto-discover tests; add compile+run lines manually.
- Adding a userspace program: add to `USER_PROGRAMS` and add explicit compile/link rules in the Makefile (no generic rule).
- `serial_has_data` is a function, not a macro; guard calls accordingly.
- `ENABLE_KMSG=1` compiles `kernel/utility/kmsg.c`; otherwise excluded.
- Generated files are gitignored under `build/`; clean after branch switches.
- `libc/include/unistd.h` and kernel syscall table must stay in sync when adding syscalls.

## Direction (user-provided)

- Breaking changes are explicitly allowed; no backward-compat obligation.
- Prioritize a clear build chain, architecture, and solid foundation before POSIX features.
- Avoid incremental hacks in input/keyboard; redesign subsystems.
- Remove dead/legacy layers when cleaning up rather than preserving them.