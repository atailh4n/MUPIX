# MUPIX Application Binary Interface

**ABI version: 0.18** (see `sdk/VERSION`)

This document is the authoritative contract between the MUPIX kernel and
userland programs, and therefore between MUPIX and an external developer or
ecosystem partner. It is derived from the implementation, not from a wish
list: every statement below is traceable to the sources named in
Appendix B. Where the code does not pin something down, the item is marked
**EXPERIMENTAL** or **UNSPECIFIED** instead of being guessed.

`FROZEN` items may not change without a major ABI version bump. Everything
else may change in a minor release. See "Stability policy" at the end.

---

## 1. Scope and terminology

MUPIX is a 32/64-bit OS with an i386 kernel and a riscv64 port. The ABI is
defined in terms of **machine words**:

| Term | Meaning |
|------|---------|
| machine word | `uintptr_t`: 32 bits on i386, 64 bits on riscv64 |
| handle / fd | an fd is a small non-negative `int` indexing the process descriptor table; the object handle behind it is kernel-internal |
| user pointer | an address in the caller's user-accessible mapping |
| interface | syscalls, handle encoding, `struct mupix_stat`, open flags |

The syscall layer is architecture-independent (`kernel/syscall/syscall.c`);
each architecture only translates its trap frame into the generic
convention (`arch/i386/kernel/syscall.c`, `arch/riscv64/kernel/trap.c`).

---

## 2. Supported platforms and calling convention

### 2.1 i386 (ILP32)

* 32-bit kernel and 32-bit freestanding userland (ELF32), built with
  `--target=i386-elf` / `-m32`.
* Instruction: `int 0x80` (vector 0x80).
* Registers:

  | Role | Register |
  |------|----------|
  | syscall number | `eax` |
  | argument 0..5 | `ebx`, `ecx`, `edx`, `esi`, `edi`, `ebp` |
  | result | `eax` |

* All six argument registers are part of the ABI. `send` and `call` use all
  six (the last argument travels in `ebp`), `clone` uses five,
  `clock_nanosleep` and `reply` four, everything else at most three.
* The kernel saves and restores the general registers around the call
  (`popad`); only `eax` is changed by the ABI.

### 2.2 riscv64 (LP64 kernel, LP64D userland)

* Kernel: RV64GC, `-mabi=lp64`, ELF64.
* Userland: RV64GC, `-mabi=lp64d`, ELF64 (`user/user64.ld`).
* Instruction: `ecall` from U-mode.
* Registers:

  | Role | Register |
  |------|----------|
  | syscall number | `a7` |
  | argument 0..5 | `a0`..`a5` |
  | result | `a0` |

* The trap handler returns to `sepc + 4` (the `ecall` encoding is 4 bytes on
  RV64GC).

### 2.3 Common rules

* At most six machine-word arguments; exactly one machine-word result.
* Arguments are positional and unsigned machine words; pointers, lengths,
  descriptors and flags are all passed this way.
* The ABI does not constrain the stack alignment or the contents of
  registers other than the result register at syscall entry/exit.
  **UNSPECIFIED**.
* User pointers must point into user-accessible mappings. The kernel
  validates every range before accessing it
  (`paging_user_range_ok()`), so a bad pointer yields `-EFAULT`, never a
  kernel fault. Kernel addresses and unmapped pages are rejected.
* Strings are NUL-terminated and copied with a bound:
  * `print` (1): 1024 bytes including the terminator.
  * path arguments (`execve`, `open`, `stat`, `unlink`, `mkdir`): a
    256-byte buffer. A string longer than 255 bytes is **truncated**, not
    rejected (the copy helper always terminates).
  * `execve` additionally limits `argv`/`envp` (see 2.4): i386 allows 16
    entries per vector, 256 bytes per string including the NUL, 2048
    argument bytes and 1024 environment bytes; riscv64 allows 32 entries
    per vector, 2048 argument bytes and 1024 environment bytes.

### 2.4 Initial process stack: argc, argv, envp, auxv

On a successful `execve`, the kernel copies `argv`/`envp` into kernel memory
and builds the new program's initial user stack from them. `_start` in the C
runtime then calls `main(argc, argv, envp)`; a program that declares fewer
parameters simply ignores the rest.

Both architectures place the strings (the executed path, then the `argv`
and `envp` strings), the 16 `AT_RANDOM` bytes and the startup block at the
top of the mapped stack. The startup block is contiguous and in the same
increasing-address order on both: `argc`, `argv[]`, `envp[]`, `auxv[]`.

```
i386 (esp = argc, 16-byte aligned)
high  strings (path, argv, envp)
      16 random bytes                 (AT_RANDOM)
      auxv: {type, value} pairs, AT_NULL last
      envp[envc-1] ... envp[0], NULL
      argv[argc-1] ... argv[0], NULL
low   argc                          <- esp

riscv64 (a0 = argc, a1 = argv, a2 = envp; sp 16-byte aligned)
high  strings (path, argv, envp)
      16 random bytes                 (AT_RANDOM)
      auxv: {type, value} pairs, AT_NULL last
      envp[envc-1] ... envp[0], NULL
      argv[argc-1] ... argv[0], NULL
low   sp                            <- no argc word (it is in a0)
```

* **i386**: `_start` reads `argc = [esp]`, `argv = esp + 4`,
  `envp = argv + (argc + 1) * 4`, `auxv = envp + (envc + 1) * 4`.
* **riscv64**: `a1`/`a2` are `argv`/`envp`, `sp` is 16-byte aligned just
  below the arrays, and `a2` is `0` when `envc == 0` -- the `envp`
  terminator word is still written, so `auxv` is always found by walking
  `argv` past its NULL to the `envp` NULL and reading the next word.

Kernel callers that do not supply a vector (the first exec of `init`) get
`argv = { path, NULL }` and `envp = { NULL }` synthesized, so `argc >= 1` and
`argv[0]` is always the program name. The vectors are a snapshot: the new
program cannot see later changes to the caller's strings, and there is no
automatic `environ` beyond the `envp` array itself.

Limits (a violation fails `execve` with `-E2BIG`/`-EFAULT` and leaves the old
process untouched): 16 entries per vector on i386 (32 on riscv64), 256 bytes
per string including the NUL on i386, 2048 argument bytes and 1024
environment bytes on both. riscv64 truncates a string that does not fit the
remaining argument buffer; i386 rejects it.

#### 2.4.1 Auxiliary vector

After `envp` the kernel writes an array of `{uintptr_t type; uintptr_t value;}`
pairs terminated by `AT_NULL` (`type == 0`). The numbers are Linux's `AT_*`
values, so a runtime written for Linux reads them unchanged. Both
architectures emit the same pairs in this order:

| Type | Name | Value |
|------|------|-------|
| 6 | `AT_PAGESZ` | 4096 |
| 3 | `AT_PHDR` | address of the program headers in the new image (see below) |
| 4 | `AT_PHENT` | `e_phentsize` (32 on i386, 56 on riscv64) |
| 5 | `AT_PHNUM` | `e_phnum` |
| 9 | `AT_ENTRY` | `e_entry` |
| 7 | `AT_BASE` | 0 (static executable; no dynamic loader) |
| 25 | `AT_RANDOM` | address of 16 bytes from the kernel CSPRNG on the stack |
| 11 | `AT_UID` | effective uid of the task |
| 12 | `AT_EUID` | effective uid of the task |
| 13 | `AT_GID` | effective gid of the task |
| 14 | `AT_EGID` | effective gid of the task |
| 23 | `AT_SECURE` | 0 (no setuid transition yet) |
| 31 | `AT_EXECFN` | address of the executed path string on the stack |
| 16 | `AT_HWCAP` | 0 on both current ports |
| 17 | `AT_CLKTCK` | 100 (`USER_HZ`, matching the 100 Hz timer) |
| 0 | `AT_NULL` | 0 (terminator) |

`AT_PHDR` is the virtual address where the program header table is mapped.
The user linker scripts (`user/user.ld`, `user/user64.ld`) place the ELF and
program headers inside the first `PT_LOAD` (`FILEHDR PHDRS`), so the kernel
finds the `PT_LOAD` segment whose file range `[p_offset, p_offset +
p_filesz)` contains `e_phoff` and reports `p_vaddr + (e_phoff - p_offset)`
(checked against `readelf -l`). If the headers were ever not covered by a
segment, `AT_PHDR` would be 0 and a runtime could not read the phdrs -- which
is exactly what a TLS-initializing libc (musl reads `PT_TLS` through them)
needs for thread-local storage.

#### 2.4.2 Thread pointer and TLS

Thread-local storage is not part of the kernel ABI yet; the two ports differ:

* **riscv64**: `tp` is user-owned. The kernel uses `tp` as the per-CPU
  pointer while it runs (`this_cpu()`), but trap entry saves the user `tp`
  in the trap frame and reloads the per-CPU pointer, and the return path
  restores the user value before `sret`. A program may therefore keep TLS
  state in `tp` and it survives traps and preemption (a user-managed
  thread pointer; there is no `__tls_get_addr` support in the kernel).
  `clone(CLONE_SETTLS, ..., tls)` sets the child thread's `tp` to `tls`,
  which is how a runtime gives each thread its own TLS block.
  The user linker script (`user/user64.ld`) emits a `PT_TLS` segment for
  `.tdata`/`.tbss` inside the data `PT_LOAD`; the kernel does not
  interpret it, but a libc finds it through `AT_PHDR` and sets `tp`
  itself (musl does exactly that, see `musl/README.md`).
* **i386**: TLS is `%gs` through a per-process LDT. Every process owns an
  LDT (fork copies it, the threads of one process share it) with a fixed
  layout: entry 0 null, 1 user code, 2 user data, then 8 thread-local
  storage slots (entries 3..10). The LDT itself is GDT entry 6, so `lldt`
  takes selector `0x30`; LDT entry `n` is loaded with selector
  `n<<3 | 4 | 3 = n*8 + 7` (TI=1 selects the LDT, RPL=3), so the first TLS
  entry (3) is `0x1F`, then `0x27`, ... `0x57`. A thread's `%gs` is its TLS
  entry's selector, or `0x23` (user data) when it has none.
  `set_thread_area` (88) and `get_thread_area` (89) manage the entries
  (section 3.1) using the 16-byte Linux `struct user_desc` (section 11.6).
  The GDT's LDT descriptor is per CPU and is rewritten when a CPU switches
  to another process; because the CPU caches segment descriptors, the
  kernel reloads `%gs` on every return to user mode.
  `clone(CLONE_SETTLS, ..., tls)` takes a `struct user_desc *` (what musl
  builds on the child stack) and installs it as a fresh entry of the
  child's LDT.

---

## 3. Syscall table

Numbers are defined in `kernel/include/kernel/syscall.h` and dispatched by
the table in `kernel/syscall/syscall.c`. Number `0` is reserved as invalid.
The table is **append-only**: a number is never reused or renumbered.

Legend: *(no wrapper)* means the in-tree libc has no named function; callers
use the raw `syscall()` helper. The Failure column is the raw syscall result:
a negative errno. The libc wrappers translate it to the C convention
(`-1` with the positive value in `errno`), so source code written against
libc keeps its `< 0` tests.

| # | Name | libc wrapper | Arguments (a0..a5) | Success | Failure |
|---|------|--------------|--------------------|---------|---------|
| 1 | `print` | *(no wrapper)* | string | `0` | `-errno` |
| 2 | `clear` | *(no wrapper)* | — | `0` | — |
| 3 | `yield` | *(no wrapper)* | — | `0` | — |
| 4 | `fork` | `fork` | — | child pid (parent) / `0` (child) | `-errno` |
| 5 | `exit` | `exit` | status | does not return | does not return |
| 6 | `execve` | `execve` | path, argv, envp | does not return | `-errno` |
| 7 | `getpid` | `getpid` | — | pid | — |
| 8 | `sleep` | `sleep` | ticks | `0` | — |
| 9 | `reboot` | *(no wrapper)* | — | does not return | — |
| 10 | `wait` | `wait` | `int *status` (may be NULL) | child pid | `-errno` |
| 11 | `read` (key) | none (used by `gets`) | buf, size | `1` | `-errno` |
| 12 | `dmesg` | `dmesg` | buf, capacity | bytes copied | `-errno` |
| 13 | `open` | `open` | path, flags | fd | `-errno` |
| 14 | `readfd` | `read` | fd, buf, len | bytes read | `-errno` |
| 15 | `writefd` | `write` | fd, buf, len | bytes written | `-errno` |
| 16 | `closefd` | `close` | fd | `0` | `-errno` |
| 17 | `ps` | `ps` | — | `0` | — |
| 18 | `meminfo` | `meminfo` | — | `0` | — |
| 19 | `readdir` | `readdir` | fd, name, cap | `0` | `-errno` |
| 20 | `stat` | `stat` | path, `struct mupix_stat *` | `0` | `-errno` |
| 21 | `unlink` | `unlink` | path | `0` | `-errno` |
| 22 | `mkdir` | `mkdir` | path (mode ignored) | `0` | `-errno` |
| 23 | `getuid` | `getuid` | — | uid | — |
| 24 | `getgid` | `getgid` | — | gid | — |
| 25 | `setuid` | `setuid` | uid | `0` | `-errno` |
| 26 | `setgid` | `setgid` | gid | `0` | `-errno` |
| 27 | `shutdown` | `shutdown` | — | does not return | `-errno` |
| 28 | `endpoint_create` | `endpoint_create` | — | fd | `-errno` |
| 29 | `send` | `send` | ep, m0..m3, cap | `0` | `-errno` |
| 30 | `recv` | `recv` | ep, buf[4], cap_out | `0` | `-errno` |
| 31 | `call` | `call` | ep, m0..m3, out[4] | `0` | `-errno` |
| 32 | `reply` | `reply` | m0..m3 | `0` | `-errno` |
| 33 | `shm_create` | `shm_create` | size | fd | `-errno` |
| 34 | `shm_map` | `shm_map` | fd, vaddr, flags | `0` | `-errno` |
| 35 | `shm_unmap` | `shm_unmap` | vaddr | `0` | `-errno` |
| 36 | `restrict` | `cap_restrict` | fd, mask | new fd | `-errno` |
| 37 | `getrandom` | `getrandom` | buf, len | bytes written | `-errno` |
| 38 | `brk` | `brk`/`sbrk` | addr (0 = query) | new break | never fails; returns the current break |
| 39 | `mmap` | `mmap` | addr, len, prot, flags, fd, offset | address | `-errno` |
| 40 | `munmap` | `munmap` | addr, len | `0` | `-errno` |
| 41 | `mprotect` | `mprotect` | addr, len, prot | `0` | `-errno` |
| 42 | `lseek` | `lseek` | fd, offset, whence | new offset | `-errno` |
| 43 | `fstat` | `fstat` | fd, `struct mupix_stat *` | `0` | `-errno` |
| 44 | `dup` | `dup` | fd | new fd | `-errno` |
| 45 | `dup2` | `dup2` | oldfd, newfd | new fd | `-errno` |
| 46 | `dup3` | `dup3` | oldfd, newfd, flags | new fd | `-errno` |
| 47 | `pipe2` | `pipe2` | `int fds[2]`, flags | `0` | `-errno` |
| 48 | `getdents64` | `getdents64` | fd, buf, len | bytes written | `-errno` |
| 49 | `fcntl` | `fcntl` | fd, cmd, arg | command-specific | `-errno` |
| 50 | `chdir` | `chdir` | path | `0` | `-errno` |
| 51 | `getcwd` | `getcwd` | buf, size | `0` | `-errno` |
| 52 | `fchdir` | `fchdir` | fd | — | `-ENOTSUP` |
| 53 | `openat` | `openat` | dirfd, path, flags, mode | fd | `-errno` |
| 54 | `uname` | `uname` | `struct mupix_utsname *` | `0` | `-errno` |
| 55 | `display_info` | `display_info` | fd, `struct mupix_display_info *` | `0` | `-errno` |
| 56 | `display_map` | `display_map` | fd, vaddr, writable | `0` | `-errno` |
| 57 | `display_flush` | `display_flush` | fd, x, y, w, h | `0` | `-errno` |
| 58 | `display_read_input` | `display_read_input` | fd, buf, len | `1` (one byte) | `-errno` |
| 59 | `clone` | `clone` | flags, stack, ptid, ctid, tls | child tid (parent) / `0` (child) | `-errno` |
| 60 | `gettid` | `gettid` | — | thread id | — |
| 61 | `exit_group` | `exit_group` | status | does not return | does not return |
| 62 | `getcpu` | `getcpu` | — | CPU index | — |
| 63 | `futex` | *(no wrapper)* | uaddr, op, val, timeout, uaddr2, val3 | op-specific (0, woken count) | `-errno` |
| 64 | `set_tid_address` | *(no wrapper)* | `int *tidptr` | thread id | `-errno` |
| 65 | `clock_gettime` | `clock_gettime` | clockid, `struct mupix_timespec *` | `0` | `-errno` |
| 66 | `clock_getres` | `clock_getres` | clockid, `struct mupix_timespec *` (may be NULL) | `0` | `-errno` |
| 67 | `gettimeofday` | `gettimeofday` | `struct mupix_timeval *tv`, `void *tz` | `0` | `-errno` |
| 68 | `nanosleep` | `nanosleep` | `const struct mupix_timespec *req`, `struct mupix_timespec *rem` | `0` | `-errno` |
| 69 | `clock_nanosleep` | `clock_nanosleep` | clockid, flags, `const struct mupix_timespec *req`, `struct mupix_timespec *rem` | `0` | `-errno` |
| 70 | `net_resolve` | `net_resolve` | name, `uint32_t *ip_out` | `0` | `-errno` |
| 71 | `net_ping` | `net_ping` | ip, seq, `uint32_t *rtt_ns_out` (may be NULL) | `0` | `-errno` |
| 72 | `net_connect` | `net_connect` | ip, port | `0` | `-errno` |
| 73 | `net_send` | `net_send` | buf, len | bytes sent | `-errno` |
| 74 | `net_recv` | `net_recv` | buf, max, timeout_ticks | bytes (0 = orderly close) | `-errno` |
| 75 | `net_disconnect` | `net_disconnect` | — | `0` | `-errno` |
| 76 | `mmio_map` | `mmio_map` | dev_fd, vaddr | `0` | `-errno` |
| 77 | `io_in` | `io_in` | dev_fd, port, width | value | `-errno` |
| 78 | `io_out` | `io_out` | dev_fd, port, value, width | `0` | `-errno` |
| 79 | `dma_create` | `dma_create` | size | fd | `-errno` |
| 80 | `dma_phys` | `dma_phys` | fd | physical address | `-errno` |
| 81 | `device_open` | `device_open` | name, access | fd | `-errno` |
| 83 | `kill` | `kill` | pid, sig | `0` | `-errno` |
| 84 | `proc_list` | `proc_list` | `struct mupix_proc_info *`, max | rows | `-errno` |
| 85 | `object_publish` | `object_publish` | fd, name | `0` | `-errno` |
| 86 | `object_unpublish` | `object_unpublish` | name | `0` | `-errno` |
| 87 | `service_open` | `service_open` | name, access | fd | `-errno` |
| 88 | `set_thread_area` | `set_thread_area` | `struct user_desc *` | `0` | `-errno` |
| 89 | `get_thread_area` | `get_thread_area` | `struct user_desc *` | `0` | `-errno` |

### 3.1 Per-syscall details

**1 `print(string)`** writes a NUL-terminated user string to the console.
Arguments `a1`/`a2` are ignored (historical color/newline hints).

**2 `clear()`** clears the console. On i386 it clears VGA; on riscv64 it is a
documented no-op that still returns `0`.

**3 `yield()`** yields the CPU to the next runnable task.

**4 `fork()`** duplicates the calling process. The parent receives the
child's pid, the child receives `0`. The child's descriptor table is copied
(independent fd entries referencing the same objects), credentials are
copied, the VMA list (heap, anonymous mmap, stack) is cloned together with
the eagerly copied address space, and shared-memory mappings are **not**
inherited.

**5 `exit(status)`** terminates the caller with an `int` status. The task
becomes a zombie until its parent reaps it with `wait`. It prints a line to
the console and never returns.

**6 `execve(path, argv, envp)`** replaces the image and never returns on
success. On i386 the path is looked up by exact basename in MUPIXFS; on
riscv64 it is resolved through the VFS. On both, `argv`/`envp` are copied
into the new image and placed on its initial stack (section 2.4); `NULL`
vectors are synthesized as `{ path, NULL }` / `{ NULL }`. A bad pointer is
`-EFAULT`, an oversized vector `-E2BIG`, a missing image `-ENOENT` and an
invalid ELF `-ENOEXEC` (riscv64 currently reports `-ENOENT` for all of
these). Handles survive exec unless they are marked `FD_CLOEXEC` (section
5.4), in which case they are closed before the new image starts.

**7 `getpid()`** returns the caller's pid.

**8 `sleep(ticks)`** sleeps for a number of scheduler ticks.

**9 `reboot()`** resets the machine; does not return on a working platform.

**10 `wait(status)`** reaps one exited child. If `status` is non-NULL it must
be a writable `int` and receives the child's exit status. Returns the child
pid, or `-ECHILD` when the caller has no children. A bad `status` pointer
is rejected with `-EFAULT` before a child is reaped.

**11 `read(buf, size)`** reads one console character into `buf` (`size >= 1`)
and returns `1`. It yields while no input is pending. It returns
`-ENODEV` only when the arch hook reports that there is no input source at
all; both current ports report "nothing pending" as `0`, so the call blocks
until a byte arrives. On riscv64 input comes from the SBI legacy console
and may block forever if none is available.

**12 `dmesg(buf, cap)`** copies the kernel log ring into `buf` and returns
the number of bytes copied (the NUL terminator is included in the copy but
not in the count). Requires `cap > 1` and a writable range. Returns
`-ENOSYS` when the kernel was built without the log ring (`CONFIG_KMSG=0`,
which is the case for the riscv64 build).

**13 `open(path, flags)`** resolves `path` and installs a descriptor. Flags
are the `O_*` bits of section 10.3; `flags == 0` is accepted as read-only.
Returns the lowest free fd (0, 1, 2, ... are ordinary numbers) or a negative
errno (`-ENOENT`, `-EACCES`, `-EROFS`, `-EISDIR`, `-EINVAL`, `-EMFILE`, ...).

**14 `readfd(fd, buf, len)`** reads at most `len` bytes from an open
descriptor into `buf` and returns the byte count. Requires `fd >= 0`, a
writable buffer and `len > 0`. `read(0, ...)` reads console input when fd 0
is the console object, or whatever fd 0 has been redirected to (a file, a
pipe, an endpoint - section 6.3.1, ...).

**15 `writefd(fd, buf, len)`** writes `len` bytes through the descriptor.
There is no console special case: fd 1 and 2 are ordinary descriptors that
normally refer to console objects (installed at user-mode entry), so
`write(1, ...)` prints and `dup2(file, 1)` redirects it. Writing to an
endpoint fd sends IPC messages (section 6.3.1). Returns the byte count or
a negative errno.

**16 `closefd(fd)`** closes any descriptor (file, endpoint, shm, pipe end,
console, restricted capability). Returns `0`, or `-EBADF` for an invalid
descriptor. Double close fails with `-EBADF`.

**17 `ps()` / 18 `meminfo()`** print kernel state to the console. Their
output is human-readable text, not machine-readable: **EXPERIMENTAL**.

**19 `readdir(fd, name, cap)`** copies the next directory entry name
(NUL-terminated) into `name` and returns `0`; returns `-ENOENT` at the end
of the directory or another negative errno on error. `cap` is clamped to
`VFS_NAME_MAX + 1` (256). The whole `cap` range must be writable.

**20 `stat(path, st)`** fills `struct mupix_stat` (section 11). Returns `0`
or a negative errno.

**21 `unlink(path)`** removes a file. **22 `mkdir(path)`** creates a
directory; the mode argument is ignored (FAT32 has no permission bits).
Both require write and execute permission on the parent directory.

**23/24 `getuid()` / `getgid()`** return the effective ids.

**25/26 `setuid(uid)` / `setgid(gid)`** apply the rule in section 8.

**27 `shutdown()`** powers off; returns `-ENOSYS` only if the platform
cannot.

**28..32 IPC** and **33..36 shared memory / restriction** are specified in
sections 6 and 7. **37 `getrandom(buf, len)`** fills `buf` from the kernel
CSPRNG; `len` is capped at 4096, `len == 0` returns `0`, and the whole
(capped) range must be writable.

**38 `brk(addr)`** queries (with `0`) or moves the program break. It never
returns an error: a request outside `[heap_start, heap_limit]` leaves the
break unchanged, POSIX style. Growing maps fresh zeroed writable pages;
shrinking unmaps and frees them. Returns the resulting break (not
necessarily page-aligned).

**39 `mmap(addr, len, prot, flags, fd, offset)`** maps anonymous private
memory; **40 `munmap`** and **41 `mprotect`** operate on the result. See
section 7.1.

**42 `lseek(fd, offset, whence)`** repositions the offset of an open file
(`whence` 0 = start, 1 = current, 2 = end) and returns the new offset.
A negative result or a position past the end of the file is `-EINVAL`
(the VFS is read-only, so such a position could never hold data); a pipe
or endpoint is `-ESPIPE`. The offset belongs to the open file, so every
`dup`/`dup2`/`fork` handle shares it.

**43 `fstat(fd, st)`** fills `struct mupix_stat` (section 11) from the
open file behind `fd`. A non-file descriptor is `-EBADF`.

**44..46 `dup`/`dup2`/`dup3`** duplicate descriptors; see section 5.5.

**47 `pipe2(fds, flags)`** creates a pipe; see section 6.6.

**48 `getdents64(fd, buf, len)`** fills `buf` with Linux `dirent64` records
(8-byte aligned, `d_type` = `DT_UNKNOWN` because the VFS readdir returns
only a name and an inode number) and returns the byte count, `0` at the
end of the directory. The file offset is the entry index, so entries are
consumed exactly when they are delivered: a record that does not fit is
put back for the next call. A non-directory is `-ENOTDIR`; a buffer too
small for even one record is `-EINVAL`.

**49 `fcntl(fd, cmd, arg)`** implements `F_DUPFD` (0), `F_GETFD` (1),
`F_SETFD` (2), `F_GETFL` (3), `F_SETFL` (4) and `F_DUPFD_CLOEXEC` (1030);
anything else is `-EINVAL`. `F_DUPFD*` returns the lowest free descriptor
`>= arg`; `F_GETFD`/`F_SETFD` read and write the `FD_CLOEXEC` bit (1);
`F_GETFL` reports the access mode, `O_APPEND` and `O_NONBLOCK`;
`F_SETFL` changes **only** `O_NONBLOCK` (other bits are ignored).

**50 `chdir(path)`** changes the caller's working directory. The path is
resolved against the current directory (absolute paths start at `/`),
looked up, and must name a directory: a regular file is `-ENOTDIR` and a
missing path `-ENOENT`. The canonical normalized path is stored, so
`getcwd` never returns `.`, `..` or repeated separators.

**51 `getcwd(buf, size)`** copies the working directory including the NUL
terminator into the writable `buf`. If `size` is smaller than the path
plus terminator it returns `-ERANGE` and writes nothing. Returns `0` on
success (the libc wrapper returns `buf`). A NULL or invalid buffer is
`-EFAULT`.

**52 `fchdir(fd)`** validates the descriptor (a non-file handle is
`-EBADF`, a regular file `-ENOTDIR`) and then returns `-ENOTSUP`: the VFS
keeps no path in an inode and the filesystems have no parent links, so an
open directory's path cannot be reconstructed. Use `chdir(path)`.

**53 `openat(dirfd, path, flags, mode)`** is `open(path, flags)` with an
explicit directory descriptor. Only `AT_FDCWD` (`-100`) is accepted, and it
means exactly what `open` does: a relative path resolves against the
caller's working directory. Any other `dirfd` is `-EBADF` (same reason as
`fchdir`: an fd cannot be turned back into a path). `flags` are the `O_*`
bits of section 10.3, `mode` is ignored (FAT32 has no permission bits),
and the result is the new fd or a negative errno. Added for the musl port,
which routes `open()` through `openat()`.

**54 `uname(buf)`** fills the caller's `struct mupix_utsname` (section
11.3) with static values: `sysname` "MUPIX", `nodename` "mupix",
`release` the kernel version string and `version` the full version with
codename plus " kernel" (both from `kernel/include/kernel/version.h`),
`machine` the architecture name (`i386` or `riscv64`) and an empty
`domainname`. The whole 390-byte
struct is written (padding is zero) and the buffer must be writable;
otherwise `-EFAULT`. Added for the musl port, whose `uname()` uses it.

**55 `display_info(fd, info)`** fills `struct mupix_display_info`
(section 7.2) from the display capability `fd` and returns `0`. The fd
must be a display descriptor with read access and `info` a writable
buffer; anything else is `-EINVAL` / `-EFAULT`.

**56 `display_map(fd, vaddr, writable)`** maps the framebuffer frames into
the caller at `vaddr` (page-aligned, free, below the user limit). The
mapping is a shared-memory VMA holding a reference on the adopted shm
object, so `shm_unmap` and process teardown handle it. `writable` is a
boolean; a writable mapping needs write access on the fd. The first
successful mapping detaches the kernel font console. Returns `0` or
`-EINVAL`.

**57 `display_flush(fd, x, y, w, h)`** clamps the rectangle to the screen
and pushes it to the display: a no-op on i386 (directly visible memory),
a virtio-gpu transfer+flush on riscv64. Needs write access on `fd`.
Returns `0` or `-EINVAL`.

**58 `display_read_input(fd, buf, len)`** is the blocking console input
path through the display capability: it yields until one character is
available and writes it to the first byte of `buf` (`len >= 1`, that byte
writable), returning `1`. Needs read access on `fd`; returns `-ENODEV`
when the platform has no input source, `-EINVAL` / `-EFAULT` for bad
arguments.

**59 `clone(flags, stack, ptid, ctid, tls)`** creates a thread
(`CLONE_THREAD`) or a process. The child resumes after the syscall with
`0` as its result and on `stack` as its user stack (`0` inherits the
parent's); the parent gets the child's tid. The understood flags are
Linux's: `CLONE_VM` 0x100, `CLONE_FS` 0x200, `CLONE_FILES` 0x400,
`CLONE_SIGHAND` 0x800, `CLONE_THREAD` 0x10000, `CLONE_SYSVSEM` 0x40000
(ignored), `CLONE_SETTLS` 0x80000, `CLONE_PARENT_SETTID` 0x100000,
`CLONE_CHILD_CLEARTID` 0x200000, `CLONE_DETACHED` 0x400000 (ignored),
`CLONE_CHILD_SETTID` 0x1000000, plus `SIGCHLD` 0x11 in the low byte.
The values are Linux's; the two child-tid bits were swapped in an earlier
MUPIX release and were corrected in ABI 0.10 so a Linux libc's flag word
means the same thing here.

* `CLONE_THREAD` requires `VM|FS|FILES|SIGHAND` and forbids a termination
  signal; the child joins the caller's process (shared address space,
  descriptor table, cwd, credentials) and the two threads have different
  `gettid()` but the same `getpid()`.
* Without `CLONE_THREAD` it is fork-like: a new process with a private
  copy of the address space and a duplicated descriptor table. TH1
  limitation: `CLONE_VM`/`CLONE_FS`/`CLONE_FILES` without `CLONE_THREAD`
  do not share across processes, they fall back to the copy.
* `stack` is the child's user stack pointer; the kernel stack is always
  allocated fresh, so two threads never share one.
* `CLONE_SETTLS`: on riscv64 the child's `tp` is set to `tls` (the kernel
  preserves the user `tp` across traps). On i386 `tls` is a pointer to a
  `struct user_desc` (section 11.6), as in Linux's i386 clone ABI -- musl
  builds one on the child's stack -- and the kernel installs it as a fresh
  TLS entry of the child's LDT; a null `tls` inherits the parent's `%gs`
  entry.
* `CLONE_PARENT_SETTID` writes the child tid to `*ptid` in the parent
  (before the child can run, so a fast-exiting child cannot clear it
  afterwards); `CLONE_CHILD_SETTID` writes it to `*ctid` when the child
  first runs; `CLONE_CHILD_CLEARTID` records `ctid` and, at thread exit
  (or `exec`), zeroes it and wakes futex waiters on that word. That wake
  is the join protocol: a joiner blocks in `futex(ctid, WAIT, tid)` and is
  released when the thread exits. `set_tid_address` (64) installs the
  same pointer for the calling thread.
* Every user pointer is validated; an invalid one is `-EFAULT`, an
  unsupported flag combination `-EINVAL`.

**60 `gettid()`** returns the calling thread's unique id. **7 `getpid()`**
returns the thread-group id (the leader's tid), which is shared by all
threads of a process.

**61 `exit_group(status)`** terminates every thread of the process with
`status`; the process becomes waitable. **5 `exit(status)`** terminates
only the calling thread -- the process exits when its last thread does,
with the last exit status unless `exit_group` set one.

**62 `getcpu()`** returns the index of the CPU executing the caller. It
is diagnostic only (the scheduler may migrate the caller immediately
after), used by the SMP thread test. **EXPERIMENTAL**.

**63 `futex(uaddr, op, val, timeout, uaddr2, val3)`** is the kernel half of
user-space locks (implemented in `kernel/ipc/futex.c`). `uaddr` must be a
4-byte aligned, mapped, readable 32-bit word. Wait queues are keyed by the
**physical** address of the word (page frame + offset), so threads and
processes that share a frame -- `CLONE_THREAD`, an shm mapping, a display
mapping -- meet on the same queue even when their virtual addresses differ.
The address is translated through the caller's page tables; an unmapped
word is `-EFAULT`.

Operations (the low 7 bits of `op`):

| op | Name | Behaviour |
|----|------|-----------|
| 0 | `FUTEX_WAIT` | If `*uaddr != val` return `-EAGAIN` at once. Else block; return `0` when woken, `-ETIMEDOUT` when the relative timeout expires. |
| 1 | `FUTEX_WAKE` | Wake at most `val` waiters; return the number woken. |
| 3 | `FUTEX_REQUEUE` | Wake up to `val` waiters, then move up to the `timeout` argument (Linux `val2`) remaining waiters to `uaddr2`'s queue; return the number woken. An extension used by musl's private condition variables. |
| 9 | `FUTEX_WAIT_BITSET` | Like WAIT, but the waiter matches only wake operations whose bitset intersects `val3` (non-zero). The timeout is **absolute**. |
| 10 | `FUTEX_WAKE_BITSET` | Wake at most `val` waiters whose bitset intersects `val3` (non-zero). |

`FUTEX_PRIVATE_FLAG` (128) is accepted and behaves exactly like the shared
form: the physical key already distinguishes private memory. Other flag
bits (`FUTEX_CLOCK_REALTIME` 256 included) are `-EINVAL`; any other
operation (`FUTEX_FD`, `CMP_REQUEUE`, `WAKE_OP`, the PI operations, ...)
is `-ENOSYS`. Robust lists (`FUTEX_LOCK_PI`, `set_robust_list`) are **not**
implemented: a process that dies holding a futex lock leaves it locked.

The timeout is `NULL` or a pointer to `struct futex_timespec` (section
11.4). For `FUTEX_WAIT` it is a relative duration; for `FUTEX_WAIT_BITSET`
it is an absolute deadline on the monotonic 100 Hz scheduler tick clock
(`AT_CLKTCK`), not `CLOCK_REALTIME` (a futex timeout ignores the
`FUTEX_CLOCK_REALTIME` flag). A zero-length relative timeout returns
`-ETIMEDOUT` immediately.

**64 `set_tid_address(tidptr)`** stores `tidptr` as the calling thread's
`clear_child_tid` word (NULL clears it) and returns the caller's tid. At
thread exit or `exec` the kernel writes 0 there and wakes its futex
waiters, exactly the `CLONE_CHILD_CLEARTID` protocol. An invalid writable
pointer is `-EFAULT`.

**65 `clock_gettime(clockid, tp)`** writes the time of `tp` as a
`struct mupix_timespec` (section 11.5). Supported clock ids: `CLOCK_REALTIME`
(0), `CLOCK_MONOTONIC` (1), `CLOCK_MONOTONIC_RAW` (4) and `CLOCK_BOOTTIME`
(7) -- the last two are aliases of `CLOCK_MONOTONIC` on MUPIX. Anything
else is `-EINVAL`; a NULL or non-writable `tp` is `-EFAULT`.

**66 `clock_getres(clockid, tp)`** writes the clock resolution: one 100 Hz
tick (10 ms) on i386, the platform counter period on riscv64 (100 ns on
QEMU virt). A NULL `tp` is accepted (POSIX); an unknown clock id is
`-EINVAL`.

**67 `gettimeofday(tv, tz)`** writes `CLOCK_REALTIME` as a
`struct mupix_timeval`. `tz` is obsolete: only NULL is accepted, anything
else is `-EINVAL`. A NULL or non-writable `tv` is `-EFAULT`.

**68 `nanosleep(req, rem)`** sleeps for `req`, rounded UP to whole ticks
(a request shorter than 10 ms sleeps 10 ms, not 0). A negative field or
`nsec >= 1e9` is `-EINVAL`, as is a request above `INT32_MAX` ticks
(~248 days, the scheduler's deadline range). A bad `req`/`rem` pointer is
`-EFAULT`. Sleeps are not interruptible yet (no signals), so the call always
completes and `rem`, when non-NULL, receives `{0, 0}`.

**69 `clock_nanosleep(clockid, flags, req, rem)`** accepts `CLOCK_REALTIME`
and `CLOCK_MONOTONIC` only. With `TIMER_ABSTIME` (1) in `flags`, `req` is an
absolute time on that clock and the call returns immediately when it has
already passed (the remainder argument is unused); otherwise it behaves
like `nanosleep`. Flags other than `TIMER_ABSTIME` are `-EINVAL`.

**70 `net_resolve(name, ip_out)`** and **71 `net_ping(ip, seq, rtt_out)`**
are a **temporary** network interface until a socket API exists
(EXPERIMENTAL; they will be replaced, not extended).

* `net_resolve` resolves an A record with DNS over UDP and writes the
  address to the 4-byte writable `ip_out`. The name is copied from
  userland (at most 255 bytes) and must be non-empty. Errors: `-EFAULT`
  for a bad pointer/string, `-ENODEV` without a network device, `-EINVAL`
  for a malformed name, `-ENOENT` when the name does not exist
  (NXDOMAIN), `-ETIMEDOUT` after two 100-tick attempts with no answer.
  The resolver is 10.0.2.3 by default (QEMU user networking); the riscv64
  bootargs can override it with `dns=a.b.c.d`.
* `net_ping` sends one ICMP echo request to `ip` (host-order, the
  `NET_IP4` convention) and waits for the matching reply; `seq` is
  truncated to 16 bits. `rtt_out`, when non-NULL, receives the round trip
  in nanoseconds from the monotonic clock (sub-tick on riscv64 via
  rdtime; one 10 ms tick of resolution on i386). A reply is `0`; no reply
  (or a send failure) is
  `-ETIMEDOUT`, and no network device is `-ENODEV`.
* Addresses are host-order 32-bit values; `libc/include/net.h` adds
  `net_aton`/`net_ntoa` for text conversion. The interface is per kernel,
  not per process: there is no descriptor and no port ownership yet.

**72..75 `net_connect`/`net_send`/`net_recv`/`net_disconnect`** are the
**experimental** TCP client built on the same temporary interface
(`kernel/net/tcp.c`; EXPERIMENTAL, to be replaced by a socket API).

* There is **one kernel-global connection**, not one per process: a second
  process calling `net_connect` while another connection is open replaces
  it. There is no local port ownership and no descriptor.
* `net_connect(ip, port)` performs an active open with a 3-second timeout
  and returns `0` when the connection is established. `port` is
  `1..65535`; `ip` is host-order (`NET_IP4`). Errors: `-ENODEV` without a
  network device, `-ECONNREFUSED` when the peer answers with a RST,
  `-ETIMEDOUT` when the SYN gets no answer (three retransmissions), and
  `-EINVAL` for port 0.
* `net_send(buf, len)` sends `len` bytes, segmenting at the peer's MSS and
  respecting its advertised window, and returns the byte count only once
  every segment is acknowledged. Errors: `-ENOTCONN` without an
  established connection, `-ECONNRESET` after a RST, `-EPIPE` when the
  peer has closed and its window is zero, `-ETIMEDOUT` when a segment is
  not acknowledged after three retransmissions (the connection is then
  dropped).
* `net_recv(buf, max, timeout_ticks)` drains the 8 KiB receive buffer and
  otherwise waits up to `timeout_ticks` (100 Hz ticks) for data. Returns
  the byte count, `0` on an orderly close (peer FIN), `-ECONNRESET` after
  a RST, `-ETIMEDOUT`, `-ENOTCONN` without a connection. Only in-order
  data is accepted: out-of-order segments are dropped and re-ACKed, there
  is no reassembly in this first version.
* `net_disconnect()` closes the connection: FIN, a bounded wait for the
  peer's ACK/FIN (one ACK and up to three FIN retransmissions), and
  `TIME_WAIT` until the next connect. It always returns `0`.
* The calls are synchronous and only make progress while they run: they
  poll the network device in a bounded loop, and the retransmission timer
  is checked inside that loop. There is no background TCP timer.
* A peer FIN in `ESTABLISHED` is a half-close: buffered data stays
  readable and `net_send` still works until `net_disconnect`.

**76..81 device capabilities** (`mmio_map`, `io_in`, `io_out`, `dma_create`,
`dma_phys`, `device_open`) are specified in section 7.3.

**85 `object_publish(fd, name)` / 86 `object_unpublish(name)` /
87 `service_open(name, access)`** are the service namespace (6.11): a server
names its endpoint below `/services`, a client resolves the name to its own
descriptor. Names are 1..63 bytes without `/`; publish/unpublish are
root-only; a name is a weak reference that disappears with its object.

**88 `set_thread_area(u_info)` / 89 `get_thread_area(u_info)`** manage the
caller's TLS descriptor (i386, section 2.4.2) and take the user pointer to a
`struct user_desc` (11.6). `set_thread_area` installs the descriptor as a TLS
entry of the caller's per-process LDT: `entry_number` selects the slot
(3..10) or is `-1` to take the first free one, and the chosen number is
written back into the structure. A thread keeps its own entry across calls;
an entry owned by another thread is refused (`-EINVAL`), a full LDT is
`-ESRCH`. An all-zero descriptor clears the entry. `get_thread_area` reads
one back: `entry_number` selects it and the descriptor fields are filled in.
Any process may manage the entries of its own LDT. riscv64 has no LDT and
returns `-ENOSYS`.

**83 `kill(pid, sig)` / 84 `proc_list(buf, max)`** are the process primitives
behind the process server (6.10). `kill` accepts `0` (existence and
permission probe), `9` and `15` (terminate the whole process; its waitable
status becomes `128 + sig`); any other signal is `-EINVAL`. The caller's uid
must equal the target process's uid, or the caller must be root
(`-EPERM`). `pid` names a process or any of its threads; pid 1 is always
`-EPERM` and pids `<= 0` are `-ESRCH` (the process-group forms do not
exist). `proc_list` returns one row per thread
(`{int pid; int tid; uint32_t uid; uint32_t state; char comm[16];}`, 32
bytes), capped at 128 rows; the destination must be writable for the full
capped request.

#### Timekeeping semantics

* **Monotonic origin** is boot: `CLOCK_MONOTONIC` is `ticks * 10 ms` plus,
  on riscv64, the fraction of the current tick from `rdtime`. It never goes
  backwards; it does not count time spent powered off.
* **Realtime anchor**: the RTC is read once at boot (i386 CMOS at ports
  0x70/0x71, riscv64 a `google,goldfish-rtc` device-tree node when present)
  and `CLOCK_REALTIME = rtc + (monotonic - monotonic_at_boot)`. It therefore
  advances with the monotonic clock and does not follow later RTC drift;
  there is no `clock_settime`. With no usable RTC realtime starts at the
  Unix epoch (0) plus monotonic time -- consistent, but not wall-clock
  time. QEMU reports UTC, and MUPIX has no timezones.
* **Resolution**: one tick (10 ms) on i386, the counter period (100 ns on
  QEMU virt) on riscv64.
* Sleep granularity is one tick: a task is woken by the timer interrupt,
  so a sleep may overrun its request by up to one tick.

---

## 4. Return values and error convention

* The result is one signed machine word (`intptr_t`).
* **Failure is a negative errno.** A syscall returns `-E<name>` (e.g.
  `-ENOENT`, `-EACCES`, `-EFAULT`); success values are unchanged
  (handles, byte counts, pids, ids, `0`). The numeric values are Linux's
  (and therefore musl's) errno values, defined in
  `kernel/include/kernel/errno.h`. Only the numbers are shared with
  Linux: MUPIX returns them **negated in the result register**, it does
  not set a global `errno` in the kernel.
* Subsystems (VFS, FAT32, object manager) keep their own descriptive
  internal status codes. `kernel/syscall/errno.c` is the single place
  that translates them to the ABI vocabulary at the syscall boundary.
* The in-tree libc applies the standard C translation in its syscall
  wrappers (`libc/src/errno.c`): a raw result in `[-4095, -1]` sets
  `errno = -result` and returns `-1`; anything else is returned
  unchanged. Existing programs that test `< 0` keep working, and new
  ones can inspect `errno` (`libc/include/errno.h`).
* `errno` in the in-tree libc is currently a plain global: per process,
  not per thread. The kernel provides the i386 `%gs` TLS mechanism
  (section 2.4.2), but this libc does not use it yet; musl does, so its
  `errno` is per thread.
* An unknown syscall number prints one diagnostic line to the console and
  returns `-ENOSYS`.
* Success values that are not `0` are documented per syscall: descriptors,
  byte counts, pids, ids, and the single byte read by syscall 11.
* A descriptor is a small non-negative integer.  The kernel keeps a
  generation-protected handle behind each fd (section 5), but that encoding
  is no longer part of the user-visible ABI: an fd stays a plain `int`.

---

## 5. Handles and file descriptors

### 5.1 Encoding

The user-visible descriptor is a **small non-negative integer**:

* fds are indices `0 .. FD_MAX-1` (`FD_MAX` = 64) into the per-process
  descriptor table `process_t::fd_map[]`;
* allocation returns the **lowest free** number, so fds start at 0 and are
  reused the POSIX way (a closed fd number is the next one handed out);
* the value is opaque: use it only as an argument to fd syscalls and compare
  it with other fds or with `< 0`. Never encode meaning in it.

Behind each entry sits an object handle with a slot index and a 16-bit
generation (`kernel/object/object.c`). That encoding is **kernel-internal**:
it protects against a stale handle resolving to a reused slot, but
userspace never sees it. Slot 0 is never allocated, so handle `0` is the
invalid handle.

### 5.2 Table model

* Each process owns one descriptor table (`process_t::fd_map`) plus the
  handle table (`process_t::objects`) it indexes. Both are created
  lazily; the threads of a process share them. Kernel-only tasks may have
  neither.
* Handles are only meaningful to the process that owns them; the fd is
  only meaningful to the process that owns the table.
* The table is kept across `exec` and destroyed at reap; `fd_map` is inline
  in the task descriptor, so reap just drops the handles.
* `close` is generic: it works for files, endpoints, pipes, shared-memory
  objects, console objects and restricted capabilities alike.
* Each fd also carries the per-descriptor status bits: `FD_CLOEXEC` and
  `O_NONBLOCK` live in two 64-bit bitmaps in the process descriptor
  (`process_t::fd_cloexec`, `fd_nonblock`), indexed by **fd number**.
  `fcntl` manipulates them; they are inherited by `fork` and travel with the
  descriptor through `dup`/`dup2`.

### 5.3 Inheritance and sharing

* `fork` duplicates the handle table and copies `fd_map` (and the two
  bitmaps) verbatim into the child. The fd entries are independent slots
  referencing the same objects with one extra reference each.
* For files the shared object is the `vfs_file_t`, so parent and child
  share the **read/write offset**, exactly like POSIX `fork`.
* Closing one side drops only that entry; the object is destroyed when the
  last handle is closed (or the table is destroyed at reap).
* `exec` keeps the table but closes every descriptor marked `FD_CLOEXEC`
  (section 5.4). Missing fds 0/1/2 are re-created as console objects at
  user-mode entry; existing ones (including a redirection) are kept.

### 5.4 Close-on-exec

* `FD_CLOEXEC` (value 1) is the per-descriptor close-on-exec flag, read
  and written with `fcntl` `F_GETFD`/`F_SETFD`.
* `execve` closes every descriptor whose flag is set, through the normal
  close path, before the new image is entered. The rest survives exec.
* `dup`/`dup2`/`F_DUPFD` clear the flag on the new descriptor;
  `dup3(O_CLOEXEC)`, `F_DUPFD_CLOEXEC` and `open(O_CLOEXEC)` set it.

### 5.5 dup, dup2, dup3

* `dup(fd)` installs a duplicate of `fd` in the lowest free number. The new
  descriptor shares the open file (and therefore its offset) with the
  original, exactly like POSIX `dup`.
* `dup2(oldfd, newfd)` closes `newfd` if it is occupied, then installs a
  duplicate of `oldfd` there and returns `newfd`. `dup2(fd, fd)` does
  nothing and returns `fd`.
* `dup3(oldfd, newfd, flags)` is `dup2` except that `oldfd == newfd` is
  `-EINVAL` and `flags` may only contain `O_CLOEXEC`.
* The returned value is the fd number (`newfd` for dup2/dup3), never an
  internal handle.

### 5.6 Standard descriptors

* fds 0, 1 and 2 are ordinary table entries. At user-mode entry the kernel
  installs console objects on any that are missing: fd 0 granted read,
  fds 1 and 2 granted write.
* `read(0, ...)` reads console input; `write(1/2, ...)` prints. `close(1)`
  actually closes it, and `dup2(file, 1)` redirects output, exactly like
  POSIX. Syscall 11 ("read one key") remains available as a separate
  console-input path.
* The console object's read blocks (yields) until a character arrives, on
  platforms that have console input.

---

## 6. IPC: endpoints and messages

Implemented in `kernel/ipc/ipc.c`; the endpoint is an object with a send
queue, a receive queue and a reply queue.

### 6.1 Endpoint creation

`endpoint_create()` (28) creates an endpoint owned by the caller's uid,
installs a handle granting `ACCESS_READ | ACCESS_WRITE`, and returns it.

### 6.2 Message shape

* Four **machine words** (`uintptr_t`) of payload: `m0..m3`.
* Optionally one transferred capability (handle), for `send` only.
* Words are staged in kernel task descriptors; they are not pointers, and
  the kernel never dereferences them. Their interpretation is entirely up
  to the application.
* Because a word is `uintptr_t`, the payload is 16 bytes on i386 and 32
  bytes on riscv64. Message contents are **not portable** between
  architectures.

### 6.3 Operations

| Op | Required right | Behaviour |
|----|----------------|-----------|
| `send(ep, m0..m3, cap)` | `ACCESS_WRITE` | deliver to a waiting receiver, else block as a sender |
| `recv(ep, buf, cap_out)` | `ACCESS_READ` | take a message, else block as a receiver |
| `call(ep, m0..m3, out)` | `ACCESS_READ \| ACCESS_WRITE` | deliver and block until the server replies |
| `reply(m0..m3)` | none (no handle) | answer the call this task received |

* `send` returns `0` once the message has been handed to a receiver's
  kernel staging buffer (before the receiver copies it out), or when a
  receiver takes a staged message.
* `recv` copies the four words into `buf[4]` and the transferred handle (or
  `-1`) into `*cap_out`. Both must be writable user ranges; they are
  validated before blocking.
* `call` delivers like `send` (no capability transfer) and blocks on the
  endpoint's reply queue. On success the reply words are copied into
  `out[4]` and `0` is returned.
* `reply` copies four words into the blocked caller and wakes it. It fails
  with `-EINVAL` when the task owes no reply.
* A task that owes a reply may not `recv` again: `recv` returns `-EINVAL`
  until it replies. This guarantees a caller is never lost.
* If a server exits while it owes a reply, the caller is woken with an
  error and `call` returns `-EINVAL`.

### 6.3.1 Endpoints as file descriptors

An endpoint handle also works with the ordinary descriptor calls
(`kernel/ipc.h` has the kernel-side contract):

* `write(fd, buf, len)` requires `ACCESS_WRITE`. The buffer is split into
  messages `{ word0 = chunk length, words1..3 = payload }`, each sent
  synchronously (blocking until a receiver takes it). One message carries
  `3 * sizeof(uintptr_t)` payload bytes: 12 on i386, 24 on riscv64. Returns
  the bytes delivered; a failure after some messages is reported as a
  short write, like a device.
* `read(fd, buf, len)` requires `ACCESS_READ`. Blocks for **one** message
  and copies its `word0` payload bytes from words1..3 into `buf`. A
  message longer than `len` (or a malformed length) is `-EINVAL` and is
  consumed: there is no message truncation.
* A capability carried by such a message has no output channel through
  `read`, so the received handle is closed.
* `close` is generic. `lseek` is `-ESPIPE`, `fstat` is `-EBADF` and
  `getdents64` is `-ENOTDIR` (none of them has a meaning for a message
  queue); `fcntl` reports the access mode from the granted rights, and
  although `F_SETFL` accepts `O_NONBLOCK`, endpoint I/O stays blocking.

### 6.4 Capability transfer

* `cap` is a handle in the sender's table, or `-1` (any width; the value
  `0xFFFFFFFF` is recognized) for none.
* At handoff the sender's handle is resolved and a **new handle** is
  installed in the receiver's table with **exactly the sender's granted
  access** (no amplification, no reduction). The sender's handle is
  unchanged.
* The receiver gets the handle through `*cap_out`; `-1` means none.
* If transfer fails (invalid handle, receiver table full), the message is
  **not delivered** and the sender gets `-EINVAL`. A waiting receiver stays
  blocked (its FIFO position is not guaranteed).
* To hand over fewer rights, first derive a restricted handle with
  `restrict(fd, mask)` (36) and send that.
* `call` and `reply` never transfer capabilities. One capability per
  message is the current limit.

### 6.5 Blocking and errors

* Operations are synchronous and have no timeout.
* Destroying the endpoint (last handle closed, or owning process exits)
  wakes every blocked sender, receiver and caller with `-EINVAL`.
* `-EINVAL` is also returned for an invalid/stale endpoint handle, a wrong
  object type, missing rights, or an invalid user buffer.
* IPC currently has a single failure value internally; the boundary maps
  every IPC failure to `-EINVAL`. More specific codes are future work.

### 6.6 Pipes

Implemented in `kernel/ipc/pipe.c`. A pipe is one object holding a 4 KiB
ring, a read wait queue, a write wait queue and a lock. `pipe2(fds,
flags)` installs two descriptors to it -- the read end (rights
`ACCESS_READ`) and the write end (`ACCESS_WRITE`) -- into `fds[0]` and
`fds[1]`.

* `flags` may contain `O_CLOEXEC` and `O_NONBLOCK` (bit 0x800), applied to
  both descriptors; any other bit is `-EINVAL`.
* `read` on the read end: returns available bytes (up to the requested
  length); if the pipe is empty and a writer exists it blocks; if it is
  empty and every write end is closed it returns `0` (EOF).
* `write` on the write end: copies as much as fits and returns the count;
  if the ring is full it blocks; if every read end is closed it returns
  `-EPIPE`.
* `O_NONBLOCK` (set by `pipe2` or `fcntl F_SETFL`) turns the two blocks
  into `-EAGAIN`.
* Closing the last read handle marks the read end closed and wakes
  writers with `-EPIPE`; closing the last write handle marks the write end
  closed and wakes readers (they drain the ring, then see EOF). The
  bookkeeping counts handles, so `dup`/`dup2`/`fork` copies of an end are
  all accounted for. The object lives while either end is open.
* `lseek` on a pipe is `-ESPIPE`.

### 6.7 Block server protocol

Implemented by `user/blksrv` (server), `user/blktest` (test client) and the
public header `libc/include/block_ipc.h`; the kernel-side client is
`kernel/block/block_ipc.c` (`kernel/include/kernel/block_ipc.h`).

The block server is a normal user process that owns a block-device
capability (7.3) and drives the hardware itself: ATA PIO through the port
window on i386, virtio-blk through the MMIO window on riscv64. The shell
starts it like the console server (fork/exec with one endpoint) and the
server publishes that endpoint as `/services/block` (6.11); clients
discover it with `service_open("block", ...)` -- `block_client_init_service`
in `libc/include/blockclient.h` does exactly that.

Messages use the ordinary endpoint words (6.2); `send` carries the data
buffer as one capability and `recv` takes the reply. `call`/`reply` are not
used because `call` cannot transfer a capability.

| Direction | Words |
|-----------|-------|
| request | `{op, lba_hi, lba_lo, count}` + capability |
| reply | `{status, bytes, value0, value1}` |

* `op`: `BLOCK_OP_READ` (1), `BLOCK_OP_WRITE` (2) or `BLOCK_OP_QUERY` (3).
  `lba_hi`/`lba_lo` are the 64-bit LBA, `count` the number of sectors.
* The capability is the data buffer for READ/WRITE (`-1` for QUERY). The
  client allocates it (`shm_create` or `dma_create`), maps it, sends the
  descriptor with the request and reads the data from its own mapping
  after the reply. The server maps the received handle, performs the I/O,
  replies, unmaps and closes it.
* `status` is 0 or a negative errno (`-ENODEV` no device, `-EINVAL` bad
  request/buffer, `-EIO` device error, `-ERANGE` past the geometry or the
  transfer cap). For READ/WRITE `bytes` is the transferred byte count; for
  QUERY it is the sector size and `value0`/`value1` the sector count
  (low/high 32 bits).
* One request carries at most `BLOCK_IPC_MAX_BYTES` (64 KiB). The buffer
  must be at least `count * sector_size` bytes (the server cannot query an
  object's size). virtio-blk addresses memory physically and therefore
  requires a DMA buffer (`dma_create`); ATA PIO copies through the CPU and
  accepts any shm.
* The endpoint is a rendezvous: the server handles one request at a time
  and requests from several clients are serialized. There are no timeouts;
  a client that sends and never receives leaves the server blocked in its
  reply.

The server prefers a second disk (`hdc`/`hdb` on i386, `vdb` on riscv64)
when one exists, so the kernel's `/disk` mount keeps its own device and
in-kernel driver; taking over the only virtio-blk device would reset the
queue that driver is using. Switching `/disk` to this server is the
filesystem-server task. Without any block device the server still answers,
with `-ENODEV`, so a client gets an error instead of blocking.

The kernel-side remote device (`block_remote_t`) is the same protocol
behind a `block_device_t`: `read`/`write` pack a request, hand it to a
transport callback and block until the reply. Its kernel IPC primitive is
`ipc_kernel_call(ep_obj, msg, out)` (kernel/ipc/ipc.c), the kernel-initiated
form of `call` (no descriptor table involved; the endpoint lock is dropped
before the block). No server is attached and `/disk` is not switched over in
this version; the transport glue and the mount switch are deferred. The
host suite `test_block_ipc` drives the real remote device with a fake
transport.

### 6.8 Filesystem server protocol

**EXPERIMENTAL.** Implemented by `user/fssrv` (server), `user/fstest`
(test client), the public headers `libc/include/fs_ipc.h`,
`libc/include/fsclient.h` and `libc/include/blockclient.h`, and the client
library `libc/src/fsclient.c` / `libc/src/blockclient.c`.

The filesystem server runs the FAT32 and VFS work in ring 3:

* `user/fssrv` mounts the FAT32 volume behind the block server. It links
  the real kernel FAT32 core (`kernel/fs/fat32.c`) and block layer
  (`kernel/block/block.c`) unchanged, compiled for user space; the block
  device's `read`/`write` are served by `blockclient` over
  `/services/block` (6.7, opened by name).
* It serves VFS operations over one endpoint. The shell starts it after
  the block server (fork/exec, like `consrv`/`blksrv`); the server
  publishes its endpoint as `/services/fs` and clients discover it with
  `service_open("fs", ...)` (6.11).
* The kernel keeps its own FAT32 mount at `/disk`: the server owns a
  second disk, so both stacks run in the same boot (on riscv64 the
  in-kernel virtio-blk queue must not be reset by a second driver).

Messages are the ordinary four endpoint words (6.2); `send` carries the
client's shared page as one capability and `recv` takes the reply.
`call`/`reply` are not used because `call` cannot transfer a capability.

| Direction | Words |
|-----------|-------|
| request | `{op, arg0, arg1, arg2}` + capability |
| reply | `{status, value0, value1, 0}` |

The capability is one shared-memory page (`FS_IPC_BUF_SIZE` = 4096) that
the client allocates once (`shm_create`), maps and reuses for every
request. Paths, file data and result structs all start at offset 0 of that
page; the server maps it, consumes it, unmaps it and closes its copy.

| `op` | `arg0` | `arg1` | `arg2` | page in | page out / `value0` |
|------|--------|--------|--------|---------|---------------------|
| `FS_OP_OPEN` (1) | path length | open flags | - | path | `value0` = server fd |
| `FS_OP_READ` (2) | fd | length | - | - | data, `value0` = bytes |
| `FS_OP_WRITE` (3) | fd | length | - | data | `value0` = bytes |
| `FS_OP_CLOSE` (4) | fd | - | - | - | - |
| `FS_OP_READDIR` (5) | fd | - | - | - | one `fs_dirent_t` |
| `FS_OP_STAT` (6) | path length | - | - | path | one `fs_stat_t` |
| `FS_OP_CREATE` (7) | path length | - | - | path | - |
| `FS_OP_MKDIR` (8) | path length | - | - | path | - |
| `FS_OP_UNLINK` (9) | path length | - | - | path | - |
| `FS_OP_LSEEK` (10) | fd | offset | whence | - | `value0` = new offset |
| `FS_OP_FSTAT` (11) | fd | - | - | - | one `fs_stat_t` |
| `FS_OP_TRUNCATE` (12) | path length | - | - | path | - |

* A path length includes the terminating NUL and is at most `FS_PATH_MAX`
  (1024). Paths are resolved from the volume root (a leading `/` is
  optional); there is no per-server working directory.
* `status` is 0 or a negative errno (Linux numbers): `-ENOENT`, `-EEXIST`,
  `-EISDIR`, `-ENOTDIR`, `-EINVAL`, `-EBADF`, `-ENOSPC`, `-EIO`, or
  `-ENODEV` when the server has no mounted volume.
* The fds returned by `OPEN` index the **server's** open-file table
  (32 entries), not the caller's descriptor table; they are passed back to
  the fs calls and must not be given to `read`/`close`. Each entry keeps
  the on-disk short entry location, the size, the first cluster and the
  current offset; reads and writes re-position the FAT32 cursor at that
  offset. `LSEEK` may move past EOF, a read there returns 0 and a write
  extends the file, zero-filling the hole.
* The server cannot learn the shared object's size (7), so it trusts the
  declared lengths: a client that lies can make it write past its own
  mapping. The `fsclient` library never does.
* There is no request tag: clients sharing the endpoint must not run
  concurrently (the shell runs programs one at a time).

The kernel-side "remote fs" object is not implemented; switching the
kernel's `/disk` mount (or any kernel path) onto this server is a
follow-up. The user-space stack is complete on its own.

### 6.9 Network server protocol

**EXPERIMENTAL.** Implemented by `user/netsrv` (server), `user/nettest`
(test client) and the public headers `libc/include/net_ipc.h` /
`libc/include/netclient.h`; the client library is `libc/src/netclient.c`.

The network server runs the IPv4 stack in ring 3:

* `user/netsrv` owns a virtio-net device capability (7.3), implements the
  virtio-net transport over the mapped MMIO window, and links the real
  generic stack (the `kernel/net` sources: Ethernet, ARP, IPv4, ICMP, UDP,
  TCP, DNS) unchanged. The server process provides the stack's clock, tick
  and randomness hooks.
* It serves socket-like operations over one endpoint. The shell starts it
  like the block and filesystem servers; the server publishes the endpoint
  as `/services/net` and clients discover it with
  `service_open("net", ...)` (6.11).
* On riscv64 the kernel publishes every virtio-mmio network window as
  `/devices/virtio-net`, `virtio-net1`, ... and the server prefers the second
  one, so the kernel's own stack (and the `ping` command) keeps working in
  the same boot. With a single NIC the server takes it, and the kernel
  stack loses that device.
* i386 cannot drive its virtio-pci network device from ring 3: the virtio
  capability list lives in PCI configuration space (ports 0xCF8/0xCFC) and
  user space has no PCI configuration authority, only the mapped MMIO BAR.
  The server prints a message and exits cleanly; the kernel network stack
  remains the fallback.

Messages are the ordinary four endpoint words (6.2); `send` carries the
client's shared page as one capability and `recv` takes the reply.
`call`/`reply` are not used because `call` cannot transfer a capability.

| Direction | Words |
|-----------|-------|
| request | `{op, arg0, arg1, arg2}` + capability |
| reply | `{status, value0, value1, 0}` |

The capability is one shared page (`NET_IPC_BUF_SIZE` = 4096) that the
client allocates once (`shm_create`), maps and reuses. Data starts at
offset 0; the sender address of `RECVFROM` is written as a `net_addr_t` at
`NET_IPC_ADDR_OFFSET` (2048), after the datagram. The server maps the page,
uses it, unmaps it and closes its copy.

| `op` | `arg0` | `arg1` | `arg2` | page in | page out / `value0` |
|------|--------|--------|--------|---------|---------------------|
| `NET_OP_SOCKET` (1) | domain | type | - | - | `value0` = server fd |
| `NET_OP_BIND` (2) | fd | port | - | - | - |
| `NET_OP_CONNECT` (3) | fd | ip | port | - | - |
| `NET_OP_SEND` (4) | fd | length | - | data | `value0` = bytes sent |
| `NET_OP_RECV` (5) | fd | max length | - | data | `value0` = bytes |
| `NET_OP_SENDTO` (6) | ip | port | length | data | - |
| `NET_OP_RECVFROM` (7) | fd | max length | - | data | `value0` = bytes, `value1` = sender ip |
| `NET_OP_CLOSE` (8) | fd | - | - | - | - |
| `NET_OP_RESOLVE` (9) | name length | - | - | name | `value0` = ip |
| `NET_OP_PING` (10) | ip | sequence | - | - | `value0` = RTT ns |

* `domain` is `NET_AF_INET` (2); `type` is `NET_SOCK_STREAM` (1) or
  `NET_SOCK_DGRAM` (2). The returned fds index the server's socket table
  (8 entries), not the caller's descriptor table.
* `ip` values are host-order 32-bit IPv4 addresses, as everywhere in this
  ABI. `RESOLVE`'s name must be NUL-terminated and its length includes the
  NUL.
* The stack has ONE TCP connection: `CONNECT` on a second stream socket
  fails with `-EBUSY` until the first is closed. `BIND` on a stream socket
  is a no-op (the stack picks an ephemeral local port); on a datagram
  socket it registers the port used by `RECVFROM`.
* `RECV` returns 0 on an orderly close. `RECVFROM` requires a bound socket
  and waits (bounded, 10 s) for one datagram.
* `status` is 0 or a negative errno (Linux numbers): `-ENODEV`, `-EINVAL`,
  `-EBADF`, `-EMFILE`, `-EBUSY`, `-EADDRINUSE`, `-ENOTCONN`,
  `-ETIMEDOUT`, `-ECONNREFUSED`, `-ECONNRESET`.
* The server cannot learn the shared object's size (7) and trusts the
  declared lengths, like the filesystem server. There is no request tag:
  clients sharing the endpoint must not run concurrently.

### 6.10 Process server protocol

**EXPERIMENTAL.** Implemented by `user/procsrv` (server), `user/proctest`
(test client) and `user/ps` / `user/kill` (clients); the public header is
`libc/include/proc_ipc.h` and the client library is `libc/src/procclient.c`.

The process server moves process *management policy* to ring 3 while the
kernel keeps the primitives (`kill` 83, `proc_list` 84; fork/exec/wait/clone
stay kernel primitives of their own). The shell starts it like the other
servers; the server publishes its endpoint as `/services/proc` and clients
discover it with `service_open("proc", ...)` (6.11). `ps` uses it when it is
there and falls back to the kernel's `ps` syscall otherwise; `kill` falls
back to the `kill` syscall.

Messages are the ordinary four endpoint words (6.2); `send` carries the
client's shared page as one capability for `PROCLIST` and `recv` takes the
reply. `call`/`reply` are not used because `call` cannot transfer a
capability.

| Direction | Words |
|-----------|-------|
| request | `{op, arg0, arg1, arg2}` + capability |
| reply | `{status, value0, value1, 0}` |

| `op` | `arg0` | `arg1` | page | reply |
|------|--------|--------|------|-------|
| `PROC_OP_LIST` (1) | capacity | - | array out | `value0` = rows |
| `PROC_OP_INFO` (2) | pid | - | - | `value0` = state, `value1` = uid |
| `PROC_OP_KILL` (3) | pid | signal | - | - |

* `PROCLIST` fills the shared page with an array of `mupix_proc_info_t`
  (one row per thread, the same layout as `proc_list`). The capacity is
  capped at 128 (`PROC_IPC_MAX_ENTRIES`); the server cannot learn the
  object's size, so it trusts the declared capacity like the filesystem
  server.
* `PROCINFO` reports the first row matching the pid or one of its threads.
* `status` is 0 or a negative errno (Linux numbers): `-ESRCH`, `-EPERM`,
  `-EINVAL`.
* The server runs with the credentials it was started with (root in a
  normal boot), so it acts as a trusted policy process: the kernel's
  permission check applies to the server, not to the client that asked it.
  Passing client credentials through IPC is not part of this ABI yet; a
  program that needs its own uid checked calls the kernel primitive
  directly.
* `ps` prints the same table as the kernel `ps` syscall except the CPU
  column, which is `-` through the server: `mupix_proc_info_t` carries no
  CPU field.

### 6.11 Service namespace: /services

Implemented in `kernel/object/service.c`; syscalls 85..87
(`object_publish`, `object_unpublish`, `service_open`), libc wrappers in
`libc/src/unistd.c`.

Ring-3 servers are discovered by **name**, exactly like device objects are
found under `/devices` (7.3). The object namespace has a `/services`
directory, and a server names its endpoint there:

| Name | Server | Endpoint |
|------|--------|----------|
| `/services/console` | `consrv` | console output endpoint |
| `/services/block` | `blksrv` | block-server endpoint |
| `/services/fs` | `fssrv` | filesystem-server endpoint |
| `/services/net` | `netsrv` | network-server endpoint |
| `/services/proc` | `procsrv` | process-server endpoint |

| # | Call | Arguments | Success | Failure |
|---|------|-----------|---------|---------|
| 85 | `object_publish(fd, name)` | fd, name | `0` | `-errno` |
| 86 | `object_unpublish(name)` | name | `0` | `-errno` |
| 87 | `service_open(name, access)` | name, access | fd | `-errno` |

* A name is NUL-terminated, 1..63 bytes, and contains no `/`. An empty name
  or one with a separator is `-EINVAL`, an over-long one `-ENAMETOOLONG`.
* `object_publish` resolves `fd` to its object and inserts a **weak** name
  into `/services`. A weak name does not keep the object alive: when the
  server closes its last handle (or exits) the object is destroyed and the
  name disappears, so a stale service can never be opened. Publishing the
  same object under the same name again is idempotent (`0`); a different
  object under an existing name is `-EEXIST`. Publishing is **root-only**
  for now (`-EACCES` otherwise), matching the mode-0 device objects.
* `object_unpublish` removes the name (root only); the object lives on
  through its handles. A missing name is `-ENOENT`.
* `service_open` resolves `/services/<name>` with the caller's uid and
  installs a descriptor granting the requested `ACCESS_*` mask, as allowed
  by the object's owner/mode. Endpoints are owned by the uid that created
  them with mode `ALL`, so any client can open them; root (the owner) gets
  `ACCESS_ALL`. An unknown name is `-ENOENT`.

**Access model.** `/services` is a root-owned directory created at boot
with mode 0, like the device objects. Directory modes are not enforced while
walking a path yet (the same holds for `/devices`): the *final* object's
security decides the open. Per-service modes -- e.g. a console endpoint
usable only by one session -- are future work. Today the namespace is
trusted (publishing is root-only) and every client may open every published
service.

**LOCKING.** The namespace used to be mutated only at boot. It now has one
spinlock in the object manager protecting every directory entry list and
every object name back-pointer; `object_publish`/`object_unpublish` add a
second lock for their check-then-insert, taken before the namespace lock.
A lookup finds an entry and takes a reference in one critical section and
never holds the lock while recursing, so a service can be published while
another process opens one.

**Client libraries** open the service lazily, once per process, and keep the
descriptor for the process lifetime: `block_client_init_service`
(`libc/include/blockclient.h`), the default client of `fsclient`, `netclient`
and `procclient`.  `displib` is the exception: it is handed its server
endpoint as an argument, and the display capability itself is installed by
the kernel on fd 3 (7.2).

**COMPATIBILITY NOTE.** Fds 7..10 are no longer installed in child
processes. The shell keeps its own copies at those numbers and marks them
`FD_CLOEXEC` as soon as they are installed, so nothing is inherited. Because
those copies are handles, an endpoint survives a server crash until the shell
exits; the weak name goes away when the last handle closes. The
`BLOCK_IPC_SERVER_FD` / `FS_IPC_SERVER_FD` / `NET_IPC_SERVER_FD` /
`PROC_IPC_SERVER_FD` constants are removed from the public headers; use
`service_open` instead. The console is unchanged: the shell still `dup2`s
the console endpoints onto 0/1/2, which every program inherits.

---

## 7. Shared memory

Implemented in `kernel/mm/shmem.c`.

* `shm_create(size)` (33): `1 <= size <= 1048576` (1 MiB = 256 frames).
  The size is rounded up to a 4096-byte page; `0` or more than 1 MiB fails.
  The object is a contiguous run of zeroed physical frames. The returned
  fd grants `ACCESS_READ | ACCESS_WRITE`.
* `shm_map(fd, vaddr, flags)` (34): maps the object's frames into the
  caller's address space at `vaddr`.
  * `vaddr` must be page-aligned.
  * The whole range must lie in user space and every page must be
    currently unmapped.
  * `flags` bit 0 (`SHM_WRITABLE`) requests a writable mapping; a read-only
    mapping needs `ACCESS_READ`, a writable one `ACCESS_WRITE` too.
  * Other flag bits are currently ignored. **EXPERIMENTAL**.
  * The mapping is recorded in the task's VMA list (`kernel/mm/vma.c`) as a
    node holding one reference on the object.
* `shm_unmap(vaddr)` (35): removes **this task's** mapping at exactly
  `vaddr`, clears the PTEs and drops the reference. A second unmap (or an
  address that was never mapped by this task) fails with `-EINVAL`.
* Shared memory also has a single failure value internally, so the
  boundary maps every failure to `-EINVAL`.
* Lifetime:
  * A mapping keeps the frames alive even if every handle/fd is closed.
  * Frames are freed only when the last handle **and** the last mapping are
    gone.
  * `exec` and process reap release all mappings; `fork` does **not**
    inherit them (a mapping belongs to one address space).
  * Sharing between processes works by transferring the shm fd over IPC
    and mapping it on the other side (the same physical frames).
* There is no syscall to query an object's size: the size is out-of-band
  (typically sent as one of the four IPC words). **UNSPECIFIED** beyond the
  creator's knowledge.

### 7.1 Anonymous memory: brk, mmap, munmap, mprotect

Implemented in `kernel/mm/user_vm.c` over the per-task VMA list
(`kernel/mm/vma.c`). At `exec` the kernel defines three regions:

* the **heap**: starts at the first page above the loaded image
  (`heap_start`) and is capped at 64 MiB or one MiB below the stack,
  whichever is lower (`heap_limit`);
* the **mmap area**: grows **down** from the bottom of the user stack;
* the **stack** itself, recorded as a VMA.

`brk(addr)` (38) moves the break inside `[heap_start, heap_limit]`.
Growing allocates zeroed frames and maps them read/write; shrinking
unmaps and frees the pages above the new break. An out-of-range request is
not an error: the current break is returned unchanged. The libc `sbrk`
wrapper turns "wanted != got" into `-1` + `ENOMEM`.

`mmap(addr, len, prot, flags, fd, offset)` (39):

* Only `MAP_PRIVATE | MAP_ANONYMOUS` is supported. `MAP_SHARED` and
  unknown flag bits fail with `-EINVAL`; a non-negative `fd`
  (file-backed) fails with `-ENODEV`; a non-zero `offset` fails with
  `-EINVAL`.
* `len` is rounded up to a page and must be non-zero.
* `MAP_FIXED` honors `addr`, which must be page-aligned, in user space and
  entirely free; otherwise the call fails with `-EINVAL`.
* Without `MAP_FIXED` the address argument is ignored and the region is
  placed top-down from the current mmap hint.
* `PROT_READ/WRITE/EXEC/NONE` are honored exactly. Every frame is zeroed
  before it becomes user-visible, so a mapping never exposes stale data.
* Returns the address, or a negative errno (`-EINVAL`, `-ENODEV`,
  `-ENOMEM`).

`munmap(addr, len)` (40) removes or splits the VMAs covering the range,
unmaps the pages, frees anonymous frames and drops shared-memory object
references. Unmapping an unmapped range succeeds (POSIX). A range that
would only partially cover a shared-memory mapping fails with `-EINVAL`
(a shm node owns exactly one object reference and cannot be split).

`mprotect(addr, len, prot)` (41) requires the range to be fully covered by
VMAs (splitting at the edges as needed) and rewrites the page permissions.
A gap or a partial shared-memory range fails with `-EINVAL`.

**W^X policy.** The kernel and its own mappings are W^X, but an anonymous
user mapping may request `PROT_WRITE | PROT_EXEC` explicitly: a JIT (tcc)
needs it, and the user owns the mapping. This is a deliberate user-space
exception. File-backed mappings, when they exist, will never be W+X.
Mappings are always user-accessible unless `PROT_NONE` is requested.
`PROT_NONE` is implemented with a present page whose user bit is cleared
(there is no NX bit on i386): user access faults, the kernel can still free
the frame at teardown.

Inheritance: `fork` clones the VMA list together with the eagerly copied
address space, so the child sees the parent's heap, mmap and stack regions
(and its own copy of their data). Shared-memory mappings are the exception:
they are not inherited, exactly as before. `exec` replaces the whole list,
and reap releases it.

### 7.2 Display capability

Implemented in `kernel/display/display.c`; syscalls 55..58. A **display
object** is the user-space face of the active linear framebuffer. Its body
wraps the framebuffer frames in an **adopted** shm object (`shm_adopt`):
mappings work exactly like shared memory, but the frames belong to the
display driver / device and are never returned to the PMM when the object
dies. It also carries the geometry and a lock.

At boot, after the framebuffer is up, the kernel creates one display
object and installs a `READ|WRITE` descriptor in init, on fd **3** (after
the standard descriptors). `exec` keeps it, so init, the shell and the
display server all inherit it. `libc/include/display.h` defines
`MUPIX_DISPLAY_FD` (3). When there is no framebuffer, no object and no fd
exist.

`struct mupix_display_info` (4 x `uint32_t`, 16 bytes, both arches):

| Field | Offset | Meaning |
|-------|--------|---------|
| `width` | 0 | pixels per line |
| `height` | 4 | lines |
| `pitch` | 8 | bytes per line |
| `bpp` | 12 | bits per pixel (16, 24 or 32) |

The display server (`user/dispsrv`) maps the framebuffer writable with
`display_map`, renders its terminal and composites client windows into it,
and calls `display_flush` for the damaged rectangles. Its clients get
shared-memory surfaces over IPC capability transfer; the protocol is
`user/displib/disp_protocol.h`. The first `display_map` detaches the kernel
font console: after that the kernel log is serial-only on riscv64 and
serial-only (never VGA text) on i386 when a framebuffer exists.

### 7.3 Device capabilities

Implemented in `kernel/device/device.c` (objects, MMIO, port I/O) and
`kernel/mm/shmem.c` (DMA buffers); syscalls 76..81. A **device object** is
the capability that lets a ring-3 driver reach one piece of hardware.

#### The object model

At boot the arch drivers register the window each discovered device owns:
ATA `hda`..`hdd` (8 I/O ports of the command block at 0x1F0/0x170, IRQ
14/15), virtio-blk `vda`... (its virtio-mmio window), and `virtio-net` /
`virtio-gpu` (the MMIO BAR behind their virtio-pci common configuration).
Once the object manager exists, the kernel creates one object per window
and names it in the object namespace:

```
/devices/hda          /devices/vda
/devices/virtio-net   /devices/virtio-gpu
```

The body records the name, kind (block/net/gpu), MMIO base and size, I/O
port base and size, and IRQ. The kernel keeps one reference per object, so
the names stay valid for the life of the machine. Device objects have no
read/write: they are capabilities that the window syscalls consume.

The object security is owner uid 0 with mode 0: root (the owner) gets
`ACCESS_ALL`, everyone else is denied at open time with `-EACCES`. A handle
to a device is the authority; once a handle exists it can be passed over IPC
like any capability (`send`), and the receiver gets the same grant. Like
any other descriptor, an already-open device handle is not revoked by
`setuid` -- the holder chose to drop privileges, not the capability.

#### `device_open(name, access)` (81)

Resolves `name` **below `/devices`** (a leading `/` is skipped, so `vda`
and `/vda` are the same request) with the caller's uid as the
requester, and installs a descriptor granting the access the object allows.
`access` is the `ACCESS_*` mask; `ACCESS_READ | ACCESS_WRITE` is what the
window syscalls need. Returns the fd or `-EACCES` (non-root), `-ENOENT`
(no such device) or `-ENODEV` (device subsystem not initialized).

This syscall is the one addition beyond the 76..80 listed for the device
work: the object namespace had no userland entry point (`object_open()` is
kernel-internal), so without it the `/devices` names would be unreachable
and a server could only get a device by inheriting a descriptor from
init. Number 81 follows the append-only rule.

#### `mmio_map(dev_fd, vaddr)` (76)

Maps the device's MMIO window `[mmio_base, mmio_base + mmio_size)` into the
caller at `vaddr`. Requires read+write on the device handle. `vaddr` must be
page-aligned and inside the fixed **user/device MMIO area**:

| Arch | Area | Size | Why there |
|------|------|------|-----------|
| i386 | `[0xA0000000, 0xB0000000)` | 256 MiB | 512 MiB below the stack (0xBFFFC000) and far above the 64 MiB heap cap |
| riscv64 | `[0x3F00000000, 0x3F10000000)` | 256 MiB | high in the 256 GiB user half, ~4 GiB below the stack so mmap has room |

The area is a reserved namespace, not a pre-mapped region: the call also
requires every page to be unmapped (page tables) and the range to overlap no
VMA, so a program that placed an ordinary mapping there first makes
`mmio_map` fail with `-EINVAL` rather than overwrite it. The constants are
published as `MUPIX_DEVICE_AREA_BASE`/`_SIZE` in `libc/include/device.h`.

The mapping is **user-accessible (U=1)** so ring 3 can touch the registers,
and it is recorded as a `VMA_KIND_DEVICE` node holding a reference on the
device object. `munmap` (40) removes it; `exec` and process reap release it.
It is never split, never `mprotect`ed (the uncached attribute must survive),
not inherited by `fork` and its frames are never returned to the PMM.

PTE attributes:

* **i386**: `PRESENT | RW | USER | PCD` -- uncached, because device
  registers have read side effects.
* **riscv64**: `V | R | W | U | A | D` -- no cache attribute is expressible
  on rv64gc (no Svpbmt), the same documented limitation as the kernel's own
  device windows; QEMU does not model cacheability and real platforms use
  PMAs.

A device without an MMIO window (ATA) is `-ENODEV`.

#### `io_in(dev_fd, port, width)` (77) / `io_out(dev_fd, port, value, width)` (78)

x86 port I/O through the capability: `io_in` requires read, `io_out` write.
`width` is 1, 2 or 4 and the whole access must lie inside the port range the
device recorded (`port >= io_base` and `width <= io_size - (port - io_base)`,
checked with subtraction so it cannot wrap at 0x10000). Only the owning
device's range is reachable -- an ATA server can touch 0x1F0..0x1F7 and
nothing else. `io_in` returns the zero-extended value, `io_out` returns 0;
an out-of-range port or a bad width is `-EINVAL`, a bad handle `-EINVAL`.

This is deliberately slow (a trap per access), which is fine for a first ATA
server; the real design for a device server is MMIO plus DMA (the DMA
buffer below), with port I/O reserved for the legacy register interface.
On **riscv64 there is no port space**: both calls return `-ENODEV` for a
valid device handle.

#### `dma_create(size)` (79) / `dma_phys(fd)` (80)

A DMA buffer is a shm object with a DMA flag: `dma_create` allocates the
same contiguous, zeroed physical run as `shm_create` (1..1048576 bytes,
rounded to a page), maps with the same `shm_map` (34) / `shm_unmap` (35)
machinery, and returns a descriptor granting read+write. It is root-only:
the object is owned by uid 0 with mode 0 and a non-root caller gets
`-EACCES`.

`dma_phys(fd)` returns the **physical address of the first frame** (the run
is contiguous, so frame N is `result + N * 4096`); it requires read+write on
the handle and refuses a plain shm with `-EINVAL`. The result is an unsigned
machine word, not an errno: on failure the libc wrapper returns `-1` and
sets `errno`. On i386 a physical address is 32-bit, so a buffer at
0xFFFFF000 would be indistinguishable from an errno value; no RAM is
managed there.

Why a physical address is safe to reveal only here: a process holding a DMA
buffer and a device handle can already program that device to read or write
any physical address the bus reaches (there is no IOMMU in front of it), so
knowing where its own buffer lives adds no authority. A plain shm handle is
a data-sharing capability handed to peers with no device authority, and a
physical address would turn it into a physical-memory oracle -- e.g. to aim
a DMA-capable device the process does not own. The DMA flag is therefore
set only by the root-only `dma_create`, and the query is gated on it.

#### Errors

All six calls return a negative errno on failure: `-EACCES` (non-root open,
non-root DMA), `-ENOENT` (unknown device name), `-ENODEV` (no MMIO window,
no port space), `-EINVAL` (bad/insufficient handle, unaligned or out-of-area
address, overlapping mapping, port outside the range, plain shm for
`dma_phys`), `-EBADF` (bad descriptor), `-ENOMEM` (no frames or VMA node).

---

## 8. Credentials and permissions

### 8.1 Identity

* Each task carries an effective `uid` and `gid` (no real/effective split,
  no supplementary groups, no user database).
* Kernel tasks start as root (uid 0, gid 0). `fork` copies the parent's
  ids; `exec` keeps them.
* `getuid`/`getgid` return them.

### 8.2 setuid / setgid

The gate is the **effective uid**, not the current gid:

* uid 0 (root) may set any uid or gid;
* any other task may only re-set its current value (a no-op);
* anything else returns `-EPERM`.

Consequences: dropping from root is **irreversible**, and a task that drops
privileges must call `setgid` first and `setuid` last (after losing uid 0,
`setgid` to another value is refused).

### 8.3 Permission model

The VFS checks the classic owner/group/other `rwx` bits (read 4, write 2,
execute 1) against the caller's effective uid/gid:

* root (uid 0) bypasses the check;
* else owner bits if `inode.uid == uid`;
* else group bits if `inode.gid == gid`;
* else other bits.

Creating, removing and making directories requires write + execute on the
parent. Opening requires read and/or write on the file per the access mode.

Filesystem ownership policy:

| FS | owner | directory mode | file mode |
|----|-------|----------------|-----------|
| MUPIXFS (initrd, `/`) | root/root | 0555 | 0444 |
| FAT32 (`/disk`) | root/root | 0755 | 0644 (0444 if the FAT read-only attribute is set) |

FAT32 has no on-disk ownership; mount options for uid/gid/umask are future
work. The initrd is intrinsically read-only.

---

## 9. Process model

* **init**: the first user process is created by the kernel
  (`task_create(init_wrapper)` on i386, `task_create(init_task)` on
  riscv64), ELF-loads `init` from the initial filesystem, enters user mode,
  and the init program execs the shell. When a framebuffer exists, init
  also inherits the display capability on fd 3 (section 7.2); the shell
  probes it with `display_info(3)` and execs the display server instead of
  starting its prompt. `user/init/init.c` is deliberately unchanged (it
  always execs the shell), so that decision lives in the shell; without a
  display, fd 3 is free, the probe fails and the normal shell runs.
* **fork/exec/wait/exit**: see section 3.1. `wait` reaps a zombie child.
* **Working directory**: one canonical absolute path per process
  (`process_t::cwd`, `VFS_PATH_MAX` bytes inline in the descriptor, shared
  by its threads).
  It starts at `/`, `fork` copies it, `exec` keeps it, `chdir` changes it
  and `getcwd` reads it. Relative paths in `open`, `stat`, `unlink` and
  `mkdir` resolve against it (section 10.2). `fchdir` is `-ENOTSUP`
  (section 3.1).
* **Processes and threads**: `struct process` owns the shared state of an
  address space (page directory, handle/descriptor tables, cwd,
  credentials, VMA list, brk/mmap state); `sched_task_t` is one thread
  that points at it. A thread-group leader's tid is the process pid
  (`getpid`); every thread has its own tid (`gettid`) and kernel stack.
  `clone(CLONE_THREAD)` adds a thread, fork-like `clone`/`fork` creates a
  process. The process refcount is "threads + one identity reference";
  the identity keeps the zombie leader waitable until the parent reaps
  it.
* **PIDs**: allocated monotonically from 1 (`next_pid` starts at 1); the
  idle/boot tasks also consume pids. `getpid` returns 0 only when there is
  no current task. Each process records its parent's pid.
* **Address space**: each process has a private page directory; the
  kernel half is shared. Per-process regions (image, stack, brk heap,
  anonymous mmap, shm mappings) are tracked in one VMA list. `exec`
  de-threads (every other thread is retired), builds a new address space
  and releases the old one.
* **Stacks**: the user stack is set up by the ELF loader (i386: 4 pages
  just below the user/kernel boundary, with a small random offset;
  riscv64: 16 KiB just below `USER_TOP`), together with the initial
  `argc`/`argv`/`envp` image described in section 2.4. The **kernel stack** (8 pages,
  32 KiB) is kernel memory: it lives in the kernel half of the address
  space (i386) or the supervisor-only direct map (riscv64), is never
  user-accessible, and holds nothing userland can address.

---

## 10. Filesystem

### 10.1 Mounts

| Path | Filesystem | Notes |
|------|------------|-------|
| `/` | MUPIXFS | initrd, read-only, flat (single directory) |
| `/disk` | FAT32 | only when a block device is present; the first FAT32 partition of an MBR/GPT disk, or the whole disk when it starts with a BPB |

Mounts are attached by the kernel at boot; there is no mount syscall.

### 10.2 Paths

* **Absolute** paths start at the root mount. **Relative** paths (no
  leading `/`) resolve against the caller's working directory, which
  starts at `/`: `open("data.txt")` from `/disk` names `/disk/data.txt`.
  The working directory is per process: `fork` copies it and `exec`
  keeps it; `chdir` changes it and `getcwd` reads it back canonically.
* Lexically normalized before the walk: repeated `/` and a trailing `/`
  collapse, `.` is skipped, `..` pops a component (never above `/`).
* Limits: a component is at most 255 bytes, the whole path is shorter than
  1024 bytes, and at most 32 components are accepted. At the syscall
  boundary paths are further limited to 255 bytes (see 2.3).
* `..` at a mount root returns to the mount point's parent.
* Case sensitivity: MUPIXFS compares names **byte-exactly**
  (case-sensitive); FAT32 compares ASCII case-insensitively.
* Symlinks do not exist; resolution is lexical and exact.

### 10.3 Open flags

The values match the kernel's `VFS_O_*` bits and are FROZEN:

| Flag | Value | Meaning |
|------|-------|---------|
| `O_RDONLY` | 0x1 | read access |
| `O_WRONLY` | 0x2 | write access |
| `O_RDWR` | 0x3 | both |
| `O_CREAT` | 0x4 | create if missing |
| `O_TRUNC` | 0x8 | truncate to zero |
| `O_APPEND` | 0x10 | write at end |
| `O_NONBLOCK` | 0x800 | non-blocking pipe I/O (descriptor flag) |
| `O_CLOEXEC` | 0x80000 | close at exec (descriptor flag) |

`flags == 0` is accepted by `open` as read-only. The access field must be
non-zero after that mapping, and unknown bits are rejected with `-EINVAL`.
`O_NONBLOCK` and `O_CLOEXEC` are not filesystem flags: they are recorded
on the descriptor and are also accepted by `dup3`, `pipe2` and `fcntl`.

---

## 11. Struct layouts

### 11.1 `struct mupix_stat` (FROZEN)

Defined identically in `libc/include/unistd.h` and `kernel/include/kernel/fd.h`:

```c
struct mupix_stat {
    uint32_t ino;    /* filesystem inode number */
    uint32_t type;   /* MUPIX_S_IFREG (0) or MUPIX_S_IFDIR (1) */
    uint32_t size;   /* file size in bytes (0 for directories) */
    uint32_t mode;   /* Unix permission bits */
    uint32_t nlink;  /* link count */
};
```

Layout on **both** architectures (i386 and riscv64):

| Field | Offset | Size |
|-------|--------|------|
| `ino` | 0 | 4 |
| `type` | 4 | 4 |
| `size` | 8 | 4 |
| `mode` | 12 | 4 |
| `nlink` | 16 | 4 |
| **total** | | **20** (alignment 4) |

These values are asserted at compile time in
`sdk/examples/abi_check.c`; the build fails if the header changes.

### 11.2 `struct dirent64` (getdents64 records)

Fixed 64-bit fields on both architectures (`libc/include/unistd.h`):

| Field | Offset | Size |
|-------|--------|------|
| `d_ino` | 0 | 8 |
| `d_off` | 8 | 8 |
| `d_reclen` | 16 | 2 |
| `d_type` | 18 | 1 |
| `d_name` | 19 | NUL-terminated, padded to `d_reclen` |

`d_reclen` is a multiple of 8; `d_off` is an opaque cookie (the next entry
index); `d_type` is always `DT_UNKNOWN` (0) for now.

### 11.3 `struct mupix_utsname` (uname result)

Defined in `kernel/include/kernel/utsname.h` and mirrored in
`libc/include/sys/utsname.h` (as `struct utsname`):

```c
struct mupix_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};
```

| Field | Offset | Size |
|-------|--------|------|
| `sysname` | 0 | 65 |
| `nodename` | 65 | 65 |
| `release` | 130 | 65 |
| `version` | 195 | 65 |
| `machine` | 260 | 65 |
| `domainname` | 325 | 65 |
| **total** | | **390** (alignment 1) |

Every field is NUL-terminated and the rest of the field is zero. This is
the layout Linux libcs expect, so a libc's `uname()` needs no translation.
It is asserted at compile time in `tests/test_utsname.c`.

### 11.4 `struct futex_timespec` (futex timeout argument)

Defined in `kernel/include/kernel/futex.h`:

```c
struct futex_timespec {
    int64_t sec;
    int64_t nsec;
};
```

| Field | Offset | Size |
|-------|--------|------|
| `sec` | 0 | 8 |
| `nsec` | 8 | 8 |
| **total** | | **16** (alignment 4 on i386, 8 on riscv64) |

Both fields are 64-bit on **both** architectures (the LP64 Linux layout,
not i386 Linux's 32-bit `long` form). `nsec` must be in `[0, 1e9)`;
sub-tick values are rounded up to one 100 Hz tick. See syscall 63 above
for relative vs absolute semantics.

### 11.5 `struct mupix_timespec` / `struct mupix_timeval` (time syscalls)

Defined in `kernel/include/kernel/time.h` and mirrored in
`libc/include/time.h`:

```c
struct mupix_timespec { int64_t sec; int64_t nsec; };
struct mupix_timeval  { int64_t sec; int64_t usec; };
```

| Field | Offset | Size |
|-------|--------|------|
| `sec` / `tv_sec` | 0 | 8 |
| `nsec` / `usec` (`tv_nsec`/`tv_usec`) | 8 | 8 |
| **total** | | **16** (alignment 4 on i386, 8 on riscv64) |

The same 16-byte two-int64 layout as `struct futex_timespec` (11.4) on both
architectures. `libc/include/time.h` names them `struct timespec` and
`struct timeval` for POSIX source compatibility; the fields are
`tv_sec`/`tv_nsec` and `tv_sec`/`tv_usec`.

### 11.6 `struct user_desc` (set/get_thread_area, i386)

Defined in `kernel/include/kernel/tls.h` and mirrored in
`libc/include/unistd.h`. It is Linux's 16-byte i386 layout
(`asm/ldt.h`), bitfield packing included:

```c
struct user_desc {
    unsigned int entry_number;
    unsigned int base_addr;
    unsigned int limit;
    unsigned int seg_32bit : 1;      /* bit 0  of the flags word */
    unsigned int contents : 2;       /* bits 1-2 */
    unsigned int read_exec_only : 1; /* bit 3 */
    unsigned int limit_in_pages : 1; /* bit 4 */
    unsigned int seg_not_present : 1;/* bit 5 */
    unsigned int useable : 1;        /* bit 6 */
};
```

| Field | Offset | Size |
|-------|--------|------|
| `entry_number` | 0 | 4 |
| `base_addr` | 4 | 4 |
| `limit` | 8 | 4 |
| flags (the six bitfields) | 12 | 4 |
| **total** | | **16** (alignment 4) |

Little-endian bitfield packing: `seg_32bit` is the least significant bit of
the word at offset 12. musl's i386 `__set_thread_area` builds
`{entry_number = -1, base_addr = thread pointer, limit = 0xfffff,
seg_32bit = 1, limit_in_pages = 1, useable = 1}` (flags `0x51`). The kernel
encodes it like Linux's `fill_ldt`: a data descriptor with DPL 3, present
unless `seg_not_present`, `read_exec_only` clearing the write bit,
`contents` selecting data/code, and `limit_in_pages` setting G.

Other kernel structures (task descriptors, inodes, object headers) are
internal and are **not** part of the ABI. Their layout is EXPERIMENTAL and
may change at any time.

---

## 12. Frozen and experimental

### 12.1 FROZEN (no change without a major ABI bump)

* Syscall numbers 1..58 and their argument order; number 0 is invalid;
  numbering is append-only.  Calls added later (59 and up) keep the same
  numbering rule -- a number is never reused or renumbered -- but the ones
  whose semantics are still settling are marked EXPERIMENTAL in 12.2.
* The 16-byte two-int64 layout of the timespec/timeval arguments (11.4,
  11.5) and the clock id numbers 0/1/4/7.
* The register conventions of section 2 (`int 0x80` / `ecall`, argument and
  result registers).
* The negative-errno failure convention of section 4 (a failure result is
  `-errno` in the result register). The specific errno a given failure
  returns is EXPERIMENTAL: it may gain detail in a minor release, but a
  failure stays negative. The libc-level `-1` + `errno` presentation is
  part of the same convention.
* The descriptor numbering: fds are small non-negative integers allocated
  lowest-free-first and reused after close.  The handle encoding behind
  them is kernel-internal and not part of the ABI.
* `struct mupix_stat` field order, sizes, offsets and the type values 0/1.
* `O_*` flag values.

### 12.2 EXPERIMENTAL (may change in a minor release)

* Everything else, including: console output formats of `ps`, `meminfo`,
  `dmesg`, `clear` and `exit`; the exact text of diagnostics.
* Scheduling and wakeup order; FIFO order of waiters (explicitly not part
  of the IPC contract).
* Handle generation wraparound behaviour (internal; fds themselves are
  plain small integers).
* FAT32/MUPIXFS ownership and mode policy; mount options.
* `getrandom`'s 4096-byte cap.
* `shm_map` behavior for flag bits other than bit 0.
* The exact `execve` argv/envp limits (entries, bytes per string) and
  whether an over-long string is rejected or truncated (section 2.4).
* `read` (11) input behavior on platforms without a console input driver.
* The exact address `mmap` picks without `MAP_FIXED` (top-down from the
  stack), the 64 MiB heap cap and the one-MiB stack guard.
* The `PROT_NONE` encoding (a present page with the user bit cleared) and
  the practical effect that i386 cannot make a page non-executable.
* `getdents64`'s `d_type` (always `DT_UNKNOWN`) and `d_off` cookie values,
  and the wakeup order of blocked pipe readers/writers.
* Futex internals: the bucket count, the FIFO order of waiters, timeout
  granularity (one 100 Hz tick) and the interpretation of
  `FUTEX_WAIT_BITSET` absolute deadlines on the monotonic tick clock.
* The set of `clone` flags that are accepted-and-ignored
  (`CLONE_SYSVSEM`, `CLONE_DETACHED`).
* Syscalls 59..69 (`clone`, `gettid`, `exit_group`, `getcpu`, `futex`,
  `set_tid_address`, the five time calls): their numbers and argument order
  are append-only, but the details above (clone flags, futex internals,
  tick granularity, clock resolution) may still change in a minor release.
* The display demo session (`ENABLE_DISPLAY_DEMO`, `user/dispsrv` and the
  `user/displib` protocol, `MUPIX_DISPLAY_FD` = 3): a demonstration that
  takes over the shell, not a system service.  The display object and
  syscalls 55..58 are otherwise part of the frozen surface.
* The temporary network syscalls 70..75 (`net_resolve`, `net_ping`,
  `net_connect`, `net_send`, `net_recv`, `net_disconnect`), their errno
  set, the single kernel-global TCP connection, the DNS server
  configuration and the TCP implementation limits (no reassembly, no
  window scaling, no TIME_WAIT linger); they will be replaced by a
  socket API.
* The device capability calls 76..81 and their details: which devices are
  published under `/devices` (and with which names), the exact MMIO area
  constants, the port ranges recorded per device, the root-only DMA rule
  and the physical-address return encoding of `dma_phys`.
* The service namespace (6.11) and syscalls 85..87 (`object_publish`,
  `object_unpublish`, `service_open`): the `/services` directory, the
  root-only publish rule, the 63-byte name limit, the weak-name lifetime and
  the exact errno set. Per-service modes and a capability-based access model
  are future work. The fixed descriptors 7..10 are **removed**: they are no
  longer installed in children (the shell's own copies are `FD_CLOEXEC`).
* The block-server protocol (6.7) and the `/services/block` name, the
  64 KiB transfer cap, the reply encoding of QUERY and the device preference
  of the server. The kernel-side remote block device is not part of the user
  ABI.
* The filesystem-server protocol (6.8) and the `/services/fs` name: the
  request/reply word layout, the shared-page buffer convention, the
  32-entry server file table and the operation set. The server is a demo of
  a ring-3 filesystem stack, not yet a replaceable system service.
* The network-server protocol (6.9) and the `/services/net` name: the
  operation set, the shared-page layouts, the 8-entry server socket table,
  the single TCP connection and the device naming (`virtio-net`,
  `virtio-net1`, ...) the server selects from. The server is a ring-3
  network stack, not yet a replaceable system service; the kernel's `net_*`
  syscalls stay the fallback.
* The process-server protocol (6.10), the `/services/proc` name, and the
  `kill`/`proc_list` syscalls 83/84: the operation set, the shared-page row
  layout and the `128 + sig` exit status of a killed process. They will grow
  with a real signal layer.

### 12.3 Limits (not contractual)

These numbers describe the current implementation, not a promise.  They
may grow in a minor release; a program must not depend on a limit being
exactly this value (and must handle `-EMFILE`, `-E2BIG` or `-ENOMEM`).

| Limit | Current value | Where |
|-------|---------------|-------|
| descriptors per process | 64 (`FD_MAX`) | `kernel/include/kernel/fd.h` |
| handles per process | 64 (`OBJECT_HANDLE_TABLE_CAPACITY`) | `kernel/include/kernel/object.h` |
| path at the syscall boundary | 255 bytes | 2.3 |
| VFS path | 1024 bytes, 32 components | 10.2 |
| shared-memory object | 1 MiB (`SHM_MAX_SIZE`), 4 KiB pages | 7 |
| IPC message | 4 machine words, 1 capability per `send` | 6.2 |
| exec vector | 16/32 entries, 2048 argument + 1024 environment bytes | 2.4 |
| kernel stack per thread | 32 KiB | `kernel/include/kernel/sched.h` |

The block-server transfer cap (64 KiB), the filesystem server's 32-entry
file table, the network server's 8 sockets and the shared-page size
(4096) are protocol limits listed with those protocols in 12.2.

### 12.4 UNSPECIFIED

Stack alignment at syscall entry, register state other than the result
register, message contents across architectures, and anything not stated
in this document.

---

## 13. Stability policy and deprecation

* The ABI version is `MAJOR.MINOR`, the number declared in the header of
  this document (also stored in `sdk/VERSION`).
  * A **major** bump (the `X` in `X.Y`) may change FROZEN items.
  * A **minor** bump may change EXPERIMENTAL items and add new syscalls,
    flags or fields.
* Before 1.0 the ABI is pre-release: `0.MINOR` is treated as a
  compatibility series, so FROZEN items may still change from `0.1` to
  `0.2` when the code demands it. Such a change is recorded in this
  document. From 1.0 on, only a major bump may change a FROZEN item.
* Additions:
  * New syscalls are appended with the next number.
  * New flags use previously unused bits.
  * New struct fields are appended and require a new stat version or a
    size field; existing offsets never move.
* Deprecation: a syscall is marked "deprecated" in this document but keeps
  its number and behavior until the next major release; numbers are never
  reused. Programs should stop using it at the next minor release.
* Handle encoding changes require a major bump.

---

## Appendix A: building examples

The SDK is staged under `build/sdk/` by `make sdk`:

```
make sdk                 # copies libc/include/*.h, ABI.md, VERSION, examples
make ARCH=i386 sdk-examples
make ARCH=riscv64 sdk-examples
```

`sdk-examples` compiles the staged examples against the staged headers with
the project's userland flags and links them against the in-tree libc. The
underlying compiler/linker invocations (for a developer not using the
Makefile) are:

i386:

```
clang -m32 -fstack-protector-strong -mstack-protector-guard=global \
      -fno-builtin -nostdinc -fno-pie -ffreestanding \
      -Ibuild/sdk/include \
      -c build/sdk/examples/hello.c -o build/i386/sdk-examples/hello.o
ld.lld -m elf_i386 -T user/user.ld -o build/i386/sdk-examples/hello \
      build/i386/libc/src/crt0.o build/i386/libc/src/string.o \
      build/i386/libc/src/stdlib.o build/i386/libc/src/stack_chk.o \
      build/i386/libc/src/syscall.o build/i386/libc/src/errno.o \
      build/i386/libc/src/stdio.o \
      build/i386/libc/src/unistd.o build/i386/sdk-examples/hello.o
```

riscv64:

```
clang --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d \
      -fstack-protector-strong -fno-builtin -nostdinc -fno-pie -ffreestanding \
      -Ibuild/sdk/include \
      -c build/sdk/examples/hello.c -o build/riscv64/sdk-examples/hello.o
ld.lld -m elf64lriscv -T user/user64.ld -o build/riscv64/sdk-examples/hello \
      build/riscv64/userlibc/libc/src/crt0_riscv.o \
      build/riscv64/userlibc/libc/src/string.o \
      build/riscv64/userlibc/libc/src/stdlib.o \
      build/riscv64/userlibc/libc/src/stack_chk.o \
      build/riscv64/userlibc/libc/src/syscall_riscv.o \
      build/riscv64/userlibc/libc/src/errno.o \
      build/riscv64/userlibc/libc/src/stdio.o \
      build/riscv64/userlibc/libc/src/unistd.o \
      build/riscv64/sdk-examples/hello.o
```

The exact flag sets live in `arch/i386/make.config` and
`arch/riscv64/make.config`; the Makefile target always uses the current
ones.

Only `libc/include/*.h` are needed to build a program: they depend on the
compiler's predefined types (`__SIZE_TYPE__`, ...), not on any arch header,
so the staging directory contains exactly those public headers. Arch headers
(`arch/<arch>/include`) are kernel-internal and are not part of the SDK.

---

## Appendix B: sources of this contract

| Topic | Source |
|-------|--------|
| syscall numbers | `kernel/include/kernel/syscall.h` |
| dispatch, argument handling, errors | `kernel/syscall/syscall.c` |
| i386 register mapping | `arch/i386/kernel/syscall.c` |
| riscv64 register mapping | `arch/riscv64/kernel/trap.c` |
| handle encoding, access bits | `kernel/include/kernel/object.h`, `kernel/object/object.c` |
| fd layer | `kernel/include/kernel/fd.h`, `kernel/fs/fd.c` |
| IPC | `kernel/include/kernel/ipc.h`, `kernel/ipc/ipc.c` |
| block server protocol | `libc/include/block_ipc.h`, `user/blksrv/`, `user/blktest/` |
| filesystem server protocol | `libc/include/fs_ipc.h`, `libc/include/fsclient.h`, `user/fssrv/`, `user/fstest/` |
| block client library | `libc/include/blockclient.h`, `libc/src/blockclient.c` |
| remote block device | `kernel/include/kernel/block_ipc.h`, `kernel/block/block_ipc.c` |
| pipes | `kernel/include/kernel/pipe.h`, `kernel/ipc/pipe.c` |
| shared memory | `kernel/include/kernel/shmem.h`, `kernel/mm/shmem.c` |
| device objects, MMIO and port I/O | `kernel/include/kernel/device.h`, `kernel/device/device.c` |
| display object, syscalls 55..58 | `kernel/include/kernel/display.h`, `kernel/display/display.c` |
| display server and protocol | `user/dispsrv/`, `user/displib/` |
| VMAs, brk/mmap | `kernel/include/kernel/vma.h`, `kernel/mm/vma.c`, `kernel/include/kernel/user_vm.h`, `kernel/mm/user_vm.c` |
| VFS, paths, permissions | `kernel/include/kernel/vfs.h`, `kernel/fs/vfs.c` |
| credentials, PIDs, process state | `kernel/include/kernel/sched.h`, `kernel/mm/sched.c` |
| futexes, timed waits, CLEARTID wake | `kernel/include/kernel/futex.h`, `kernel/ipc/futex.c` |
| timekeeping, syscalls 65..69 | `kernel/include/kernel/time.h`, `kernel/time/timekeeper.c`, `kernel/time/time_math.c` |
| clone flags, process/thread split | `kernel/include/kernel/process.h`, `kernel/process/process.c` |
| public headers | `libc/include/*.h` |
| FS ownership policy | `kernel/fs/mupixfs.c`, `kernel/fs/fat32_vfs.c` |
| mounts | `kernel/main.c` |
| platform flags | `arch/i386/make.config`, `arch/riscv64/make.config` |
| network stack (Ethernet/ARP/IPv4/ICMP/UDP/TCP/DNS) | `kernel/include/kernel/net.h`, `kernel/net/*.c` |
| network server protocol | `libc/include/net_ipc.h`, `libc/include/netclient.h`, `user/netsrv/`, `user/nettest/` |
| network client library | `libc/include/netclient.h`, `libc/src/netclient.c` |
