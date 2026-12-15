# musl on MUPIX (riscv64 and i386)

Ports of [musl](https://musl.libc.org) to MUPIX's syscall ABI on both
architectures: riscv64 (LP64D) and i386. This directory holds **only the
ports**: the musl source itself is fetched into `build/tools/musl` and is
never vendored.

Status: a static musl program starts, prints with `printf` (including
floating point), allocates with `malloc`, uses thread-local storage, does
file I/O through the MUPIX VFS, and creates real pthreads (clone + futex).
There are no signals or dynamic linking (see "Limits"). On i386, TLS is
`%gs` through the per-process LDT (`set_thread_area`).

## Pinned version and fetch

| What | Where |
|------|-------|
| musl 1.2.5 (`v1.2.5`) | `git clone --depth 1 --branch v1.2.5 https://git.musl-libc.org/git/musl build/tools/musl` |
| compiler-rt builtins (`llvmorg-23.1.6`) | sparse checkout of `compiler-rt/lib/builtins` from `https://github.com/llvm/llvm-project` into `build/tools/llvm-project` |

`musl/build.sh` fetches both on demand; `make clean` removes them and the
next build refetches.

## Building

```
make musl            # riscv64: libc.a, crt1.o/crti.o/crtn.o and musl/examples/* in build/musl-rv64/bin
make musl-run        # the same, then boot a riscv64 kernel whose initrd carries the examples
make musl-i386       # i386: the same artifacts in build/musl-i386/bin
make musl-run-i386   # the same, then boot an i386 kernel with the examples in its initrd
```

The Makefile targets are thin wrappers around
`./musl/build.sh [--arch=riscv64|i386] [--run]`; `--arch` defaults to
riscv64, the original port.  The script needs clang/lld with the target and
git.  Everything it generates stays under `build/`.

The pipeline (`musl/build.sh`), per architecture:

1. **fetch** musl 1.2.5 into `build/tools/musl` (skipped if present; the
   tree is shared, so switching architecture reconfigures it).
2. **configure** with
   `CC="clang --target=<triple> [...target flags]" AR=llvm-ar
   RANLIB=llvm-ranlib ./configure --target=<triple> --disable-shared`
   (static only): `riscv64-unknown-elf -march=rv64gc -mabi=lp64d` or
   `i386-unknown-elf`.
3. **patch** the source tree with `musl/patches/*.patch` (idempotent; a
   changed patch set resets the tree with `git checkout` and rebuilds).
   Every patch applies to both ports; the arch-specific ones only touch
   their own arch directory.
4. **generate** musl's `obj/include/bits/syscall.h` from
   `musl/syscalls.mupix`, overwriting the file musl would have generated
   from the arch's `bits/syscall.h.in`.  A changed mapping forces a
   rebuild because every object includes that header.
5. **make** musl: `lib/libc.a`, `lib/crt1.o`, `lib/crti.o`, `lib/crtn.o`.
6. **build the compiler runtime** from compiler-rt sources into
   `build/musl-<arch>/libbuiltins.a`: riscv64 needs the binary128 soft-float
   helpers (musl's `printf` formats floats through `long double`, which is
   binary128 there); i386 needs the 64-bit integer division/shift helpers
   (there is no installed i386 builtins archive either).
7. **link** each example:
   - riscv64: `clang --target=riscv64-unknown-elf -march=rv64gc
     -mabi=lp64d -O2 -fno-pie` then
     `ld.lld -m elf64lriscv -T user/user64.ld -o <exe> crt1.o crti.o
     <exe>.o libc.a libbuiltins.a crtn.o`
   - i386: `clang --target=i386-unknown-elf -O2 -fno-pie` then
     `ld.lld -m elf_i386 -T user/user.ld -o <exe> crt1.o crti.o <exe>.o
     libc.a libbuiltins.a crtn.o`

   Both are static ELF executables with no `PT_INTERP`.
8. **`--run`**: builds a kernel with the examples packed into the initrd
   (`make ARCH=<arch> BUILD_DIR=build/musl-<arch>` with
   `R64_EXTRA_INITRD` / `I386_EXTRA_INITRD`), then starts QEMU.  Nothing in
   `build/riscv64` or `build/i386` is touched.

## Syscall mapping

`musl/syscalls.mupix` is the single mapping from the Linux syscall names
musl uses (`SYS_write`, `SYS_mmap`, ...) to MUPIX numbers
(`kernel/include/kernel/syscall.h`) or `STUB`.  A `STUB` becomes
`#define SYS_x 0`: syscall 0 is invalid, so the kernel prints one
diagnostic line and returns `-ENOSYS`, which is exactly what musl's
fallbacks expect.  Names that are not listed stay undefined so that
musl's `#ifdef SYS_...` alternatives compile.

The same mapping serves both architectures: MUPIX numbers are
architecture-independent, and musl's per-arch asm either uses the
generated `SYS_*` macros or is patched to use the right number.

Mapped (MUPIX number):

| musl | MUPIX | musl | MUPIX |
|------|-------|------|-------|
| exit, exit_group | 5 exit | mmap | 39 mmap |
| fork | 4 fork | munmap | 40 munmap |
| execve | 6 execve | mprotect | 41 mprotect |
| getpid, gettid | 7 getpid | set_tid_address | 64 set_tid_address |
| clone | 59 clone | futex | 63 futex |
| read | 14 readfd | getcwd | 51 getcwd |
| write | 15 writefd | fchdir | 52 fchdir |
| close | 16 closefd | openat | 53 openat |
| lseek | 42 lseek | uname | 54 uname |
| fstat | 43 fstat | getuid, geteuid | 23 getuid |
| stat | 20 stat | getgid, getegid | 24 getgid |
| getdents64 | 48 getdents64 | setuid | 25 setuid |
| fcntl | 49 fcntl | setgid | 26 setgid |
| dup | 44 dup | getrandom | 37 getrandom |
| dup3 | 46 dup3 | sched_yield | 3 yield |
| pipe2 | 47 pipe2 | unlink | 21 unlink |
| brk | 38 brk | mkdir | 22 mkdir |
| clock_gettime | 65 clock_gettime | clock_getres | 66 clock_getres |
| clock_nanosleep | 69 clock_nanosleep | gettimeofday | 67 gettimeofday |
| nanosleep | 68 nanosleep | set_thread_area | 88 (i386) |
| | | get_thread_area | 89 (i386) |

Stubbed with `-ENOSYS` (the full list is in `syscalls.mupix`):
rt_sigaction/rt_sigprocmask/rt_sigreturn/..., ioctl, madvise, mremap,
statx/newfstatat, poll/ppoll, wait4, kill/tkill/tgkill, set_robust_list,
prlimit64, umask, getrusage, sched_getaffinity, membarrier, rseq,
readv/writev (emulated, see below), preadv/pwritev, and the Linux-only misc
interfaces (sockets, SysV IPC, epoll, inotify, fanotify, ptrace, mount, ...).

Notes on the important ones:

* `clone`/`futex`/`set_tid_address` are the thread trio.  `clone` creates
  musl's pthreads, `futex` backs mutexes and condition variables, and
  `set_tid_address` installs the tid word musl clears at thread exit.
  `CLONE_CHILD_CLEARTID` zeroes that word and wakes the joiner, which is
  how `pthread_join` returns.  `set_robust_list` stays stubbed: robust
  mutexes have no owner-death cleanup.
* `set_thread_area` is the i386 TLS entry point (see below); on riscv64
  it is not referenced.
* `ioctl` is stubbed: musl's first stdout write probes `TIOCGWINSZ`, gets
  `-ENOSYS` and falls back to line/unbuffered stdout.  Each stubbed call
  prints one `[ERROR] Unknown syscall: 0` line; a threaded run prints
  several (signal-mask and membarrier probes in the thread paths).

## Patches

musl's tree is only touched through `musl/patches/`:

| Patch | Why |
|-------|-----|
| `0001-fcntl-mupix-open-flags.patch` | MUPIX `O_*` flags differ from Linux's (`O_RDONLY` is `0x1`, not 0).  `openat()` translates, and `open()` now goes through it. |
| `0002-stat-mupix-stat-struct.patch` | The kernel fills its own 20-byte `struct mupix_stat`, not Linux's `struct stat`; `__fstatat()` translates (and uses `AT_FDCWD` only). |
| `0003-stdio-emulated-readv-writev.patch` | There is no `readv`/`writev` syscall: they are emulated over `read`/`write`, and stdio uses them. |
| `0004-crt-mupix-startup-abi.patch` | riscv64: MUPIX passes `argc` in `a0` and has no argc word on the stack; the crt reserves a slot and passes `p = &argc`.  (i386 uses the Linux-style stack layout, so its crt is unpatched.) |
| `0005-tls-ignore-empty-pt-tls.patch` | lld always emits the declared `PT_TLS`, even an empty one (`p_align == 0`), which musl's alignment arithmetic would turn into a bogus TLS offset.  A zero-size `PT_TLS` is treated as absent. |
| `0006-getcwd-mupix-return-value.patch` | MUPIX `getcwd` returns 0 on success where Linux returns the length, and musl treats 0 as an error. |
| `0007-riscv64-mupix-syscall-abi.patch` | riscv64: musl's `clone.s`/`__unmapself.s` use Linux's syscall numbers and clone argument order.  MUPIX keeps the i386-style `clone(flags, stack, ptid, ctid, tls)` order and numbers clone 59, munmap 40, exit 5. |
| `0008-i386-mupix-syscall-abi.patch` | i386: `syscall_arch.h` must always use `int $0x80` (there is no vsyscall page at `%gs:16`); `clone.s` uses MUPIX's clone order (tls/ctid swapped) and numbers 59/5; `__set_thread_area.s` calls 88 and computes the LDT selector `entry*8+7` (no `modify_ldt` fallback); `__unmapself.s` uses munmap 40 and exit 5. |

## Startup and TLS

* `crt1.o` from musl is used.  The kernel already provides argc/argv/envp
  and the auxv; `AT_PHDR` is what matters (musl walks the program headers
  to find `PT_TLS`).
* Both user linker scripts (`user/user64.ld`, `user/user.ld`) emit
  `PT_TLS` for `.tdata`/`.tbss` inside the data `PT_LOAD`, so musl's
  `static_init_tls()` finds it through `AT_PHDR`, copies it into its TLS
  block and sets up the thread pointer.
* **riscv64**: `__set_thread_area` writes `tp` in user space, which needs
  no kernel support: `tp` is user-owned and survives traps.
* **i386**: the thread pointer is `%gs`.  musl builds a `struct user_desc`
  (`base_addr` = the pthread/TCB, `entry_number = -1`) and calls
  `set_thread_area` (88); the kernel allocates an entry in the process's
  LDT, writes the entry number back and reloads `%gs` with the LDT selector
  `entry*8+7`.  `pthread_create` passes a user_desc through
  `clone(CLONE_SETTLS)` and the kernel gives the child its own LDT entry.
* `errno` and `_Thread_local` variables live in that block;
  `musl/examples/printf.c` checks both, and `musl/examples/pthreads.c`
  checks per-thread `errno` and TLS.

## Examples

| File | Checks |
|------|--------|
| `hello.c` | `write` + `exit`: startup, raw syscall path |
| `printf.c` | `printf` (integers, strings, floats), `malloc`/`free` (mallocng over `mmap`), thread-local storage, `errno` + `%m` |
| `fileio.c` | `open`/`read`/`close` through the VFS (`fileio hello.txt`) |
| `pthreads.c` | 4 pthreads: mutex counter, condvar handshake/broadcast, join, per-thread TLS **and per-thread errno** |
| `clocktime.c` | `clock_gettime` (monotonic + realtime) and a 100 ms `nanosleep`, checking the measured monotonic delta |

## Limits

* Static executables only (`--disable-shared`, no dynamic loader).
* pthreads work (create/join, mutexes, condition variables), but there
  are no signals (`pthread_kill`, cancellation through signals and
  `sigwait` cannot work) and no `fork`+`wait` (wait4 is stubbed; `fork`
  itself is mapped).  Timed waits (`pthread_cond_timedwait`) have
  `clock_gettime`; their resolution is the 100 Hz scheduler tick.
* i386 TLS uses one LDT entry per live thread: a process has 8 TLS slots
  (`LDT_TLS_COUNT`), so at most 8 threads can have TLS at the same time.
  Entries are reference-counted and freed when their last user exits; a
  9th concurrent TLS thread fails to be created (`EAGAIN` from
  `pthread_create`).
* Robust mutexes have no owner-death cleanup (`set_robust_list` stubbed).
* `stat`/`fstat` only translate the fields MUPIX has; timestamps, uid/gid,
  device numbers are zero.
* `fileio` and friends can only open paths, not a directory fd:
  `openat` supports `AT_FDCWD` only, exactly like `open`.
* `readv` reads the first segment only (a short read is legal).
* Clock resolution is one 100 Hz tick (10 ms) on i386 and the platform
  counter period on riscv64 (100 ns on QEMU); `CLOCK_REALTIME` is anchored
  to the boot RTC (or the Unix epoch when there is none), see `sdk/ABI.md`.
* `vfork` still goes through arch/i386/vfork.s's hard-coded Linux number
  190 (and is stubbed elsewhere): it is not usable in this port.
* `printf` floating point works on both ports; any other `long double`
  math pulls in more compiler runtime as the link demands.
