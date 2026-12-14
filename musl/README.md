# musl on MUPIX (riscv64)

A port of [musl](https://musl.libc.org) to MUPIX's syscall ABI on the
riscv64 (LP64D) port.  This directory holds **only the port**: the musl
source itself is fetched into `build/tools/musl` and is never vendored.

Status: a static musl program starts, prints with `printf` (including
floating point), allocates with `malloc`, uses thread-local storage, does
file I/O through the MUPIX VFS, and creates real pthreads (clone +
futex).  There are no signals or dynamic linking (see "Limits").

## Pinned version and fetch

| What | Where |
|------|-------|
| musl 1.2.5 (`v1.2.5`) | `git clone --depth 1 --branch v1.2.5 https://git.musl-libc.org/git/musl build/tools/musl` |
| compiler-rt builtins (`llvmorg-23.1.6`) | sparse checkout of `compiler-rt/lib/builtins` from `https://github.com/llvm/llvm-project` into `build/tools/llvm-project` |

`musl/build.sh` fetches both on demand; `make clean` removes them and the
next build refetches.

## Building

```
make musl        # libc.a, crt1.o/crti.o/crtn.o and musl/examples/* in build/musl-rv64/bin
make musl-run    # the same, then boot a kernel whose initrd carries the examples
```

`make musl` is `./musl/build.sh`; it needs clang/lld with the riscv64 target
and git.  Everything it generates stays under `build/`.

The pipeline (`musl/build.sh`):

1. **fetch** musl 1.2.5 into `build/tools/musl` (skipped if present).
2. **configure** with
   `CC="clang --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d"
   AR=llvm-ar RANLIB=llvm-ranlib ./configure --target=riscv64-unknown-elf
   --disable-shared` (static only).
3. **patch** the source tree with `musl/patches/*.patch` (idempotent; a
   changed patch set resets the tree with `git checkout` and rebuilds).
4. **generate** musl's `obj/include/bits/syscall.h` from
   `musl/syscalls.mupix`, overwriting the file musl would have generated
   from `arch/riscv64/bits/syscall.h.in`.  A changed mapping forces a
   rebuild because every object includes that header.
5. **make** musl: `lib/libc.a`, `lib/crt1.o`, `lib/crti.o`, `lib/crtn.o`.
6. **build the compiler runtime**: clang has no riscv64 builtins archive
   in a stock install here, and musl's `printf` formats floats through
   `long double` (binary128 on riscv64), which lowers to `__addtf3`,
   `__multf3`, `__divtf3`, ...  The needed functions are compiled from
   compiler-rt sources into `build/musl-rv64/libbuiltins.a`.
7. **link** each example:
   `clang --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d -O2 -fno-pie`
   for the object, then
   `ld.lld -m elf64lriscv -T user/user64.ld -o <exe> crt1.o crti.o <exe>.o
   libc.a libbuiltins.a crtn.o` -- a static ELF64 riscv executable with no
   `PT_INTERP`.
8. **`--run`**: `make ARCH=riscv64 BUILD_DIR=build/musl-rv64
   R64_EXTRA_INITRD="..." build/musl-rv64/riscv64/kernel.bin` packs the
   examples into the riscv64 initrd (together with the in-tree userland),
   then QEMU boots it.  Nothing in `build/riscv64` is touched.

## Syscall mapping

`musl/syscalls.mupix` is the single mapping from the Linux syscall names
musl uses (`SYS_write`, `SYS_mmap`, ...) to MUPIX numbers
(`kernel/include/kernel/syscall.h`) or `STUB`.  A `STUB` becomes
`#define SYS_x 0`: syscall 0 is invalid, so the kernel prints one
diagnostic line and returns `-ENOSYS`, which is exactly what musl's
fallbacks expect.  Names that are not listed stay undefined so that
musl's `#ifdef SYS_...` alternatives compile.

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
| nanosleep | 68 nanosleep | | |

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
| `0004-crt-mupix-startup-abi.patch` | MUPIX passes `argc` in `a0` and has no argc word on the stack; `_start_c` wants `p[0] = argc`.  The crt stores argc in a stack slot and passes `p = &argc`. |
| `0005-tls-ignore-empty-pt-tls.patch` | lld always emits the declared `PT_TLS`, even an empty one (`p_align == 0`), which musl's alignment arithmetic would turn into a bogus TLS offset.  A zero-size `PT_TLS` is treated as absent. |
| `0006-getcwd-mupix-return-value.patch` | MUPIX `getcwd` returns 0 on success where Linux returns the length, and musl treats 0 as an error. |
| `0007-riscv64-mupix-syscall-abi.patch` | musl's riscv64 `clone.s`/`__unmapself.s` use Linux's syscall numbers and Linux's clone argument order.  MUPIX keeps the i386-style `clone(flags, stack, ptid, ctid, tls)` order and numbers clone 59, munmap 40, exit 5. |

## Startup and TLS

* `crt1.o` from musl is used.  The kernel already provides argc/argv/envp
  and the auxv; `AT_PHDR` is what matters (musl walks the program headers
  to find `PT_TLS`).
* `user/user64.ld` emits `PT_TLS` for `.tdata`/`.tbss` inside the data
  `PT_LOAD`, so musl's `static_init_tls()` finds it through `AT_PHDR`,
  copies it into its TLS block and sets `tp` in user space
  (`__set_thread_area`), which needs no kernel support: `tp` is
  user-owned on riscv64 and survives traps.
* `errno` and `_Thread_local` variables live in that block;
  `musl/examples/printf.c` checks both.

## Examples

| File | Checks |
|------|--------|
| `hello.c` | `write` + `exit`: startup, raw syscall path |
| `printf.c` | `printf` (integers, strings, floats), `malloc`/`free` (mallocng over `mmap`), thread-local storage, `errno` + `%m` |
| `fileio.c` | `open`/`read`/`close` through the VFS (`fileio hello.txt`) |
| `pthreads.c` | 4 pthreads: mutex counter, condvar handshake/broadcast, join, per-thread TLS |
| `clocktime.c` | `clock_gettime` (monotonic + realtime) and a 100 ms `nanosleep`, checking the measured monotonic delta |

## Limits

* Static executables only (`--disable-shared`, no dynamic loader).
* pthreads work (create/join, mutexes, condition variables), but there
  are no signals (`pthread_kill`, cancellation through signals and
  `sigwait` cannot work) and no `fork`+`wait` (wait4 is stubbed; `fork`
  itself is mapped).  Timed waits (`pthread_cond_timedwait`) now have
  `clock_gettime`; their resolution is the 100 Hz scheduler tick.
* Robust mutexes have no owner-death cleanup (`set_robust_list` stubbed).
* `stat`/`fstat` only translate the fields MUPIX has; timestamps, uid/gid,
  device numbers are zero.
* `fileio` and friends can only open paths, not a directory fd:
  `openat` supports `AT_FDCWD` only, exactly like `open`.
* `readv` reads the first segment only (a short read is legal).
* Clock resolution is one 100 Hz tick (10 ms) on i386 and the platform
  counter period on riscv64 (100 ns on QEMU); `CLOCK_REALTIME` is anchored
  to the boot RTC (or the Unix epoch when there is none), see `sdk/ABI.md`.
* `printf` floating point works, which is why the port builds a compiler
  runtime; any other `long double` math pulls in more of it as the link
  demands.
