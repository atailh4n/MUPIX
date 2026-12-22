# MUPIX Application Binary Interface

**ABI version: 0.25** (see `sdk/VERSION`)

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

MUPIX supports i386, amd64 and riscv64. The ABI is
defined in terms of **machine words**:

| Term | Meaning |
|------|---------|
| machine word | `uintptr_t`: 32 bits on i386, 64 bits on amd64 and riscv64 |
| handle / fd | an fd is a small non-negative `int` indexing the process descriptor table; the object handle behind it is kernel-internal |
| user pointer | an address in the caller's user-accessible mapping |
| interface | syscalls, handle encoding, `struct mupix_stat`, open flags |

The syscall layer is architecture-independent (`kernel/syscall/syscall.c`);
each architecture only translates its trap frame into the generic
convention in `arch/i386/kernel/syscall.c`, `arch/amd64/kernel/syscall.c` and
`arch/riscv64/kernel/trap.c`.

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

### amd64 (LP64, experimental)

The ELF64 userland invokes `syscall` with the number in `rax` and up to
six arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9`. The result is in
`rax`. The instruction clobbers `rcx` and `r11`.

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
  * Kernel path arguments (`execve`, `open`, `stat`, `unlink`, `mkdir`)
    have a 256-byte buffer. A path exceeding 255 bytes returns `-ENAMETOOLONG`.
  * The `execve` vector and byte limits are listed in section 2.4.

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

Kernel callers that do not supply a vector get
`argv = { path, NULL }` and `envp = { NULL }` synthesized, so `argc >= 1` and
`argv[0]` is always the program name. The first exec of PID 1 is different:
the kernel passes the boot arguments as extra `argv` entries (section 2.5).
The vectors are a snapshot: the new program cannot see later changes to the
caller's strings, and there is no automatic `environ` beyond the `envp`
array itself.

Each vector includes a terminating NULL pointer. The 16 slots on i386
allow 15 strings, and the 32 slots on amd64 and riscv64 allow 31 strings.
All three ports allow 2048 argument bytes and 1024 environment bytes,
including NUL terminators. i386 also limits each string to 256 bytes
including its NUL. Excess data returns `-E2BIG` before replacing the image.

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

### 2.5 Boot arguments (PID 1 only)

The bootloader command line reaches the kernel through the architecture's
native channel: the Multiboot v1 `cmdline` field on i386, the Multiboot2
command-line tag (type 1) on amd64 and `/chosen/bootargs` in the FDT on
riscv64. The kernel parses it once (`kernel/boot/bootargs.c`) and delivers
it only as PID 1's `argv`; there is no `/proc/cmdline`, no `kenv`, no
`sysctl`, no global environment variable and no boot-parameter handle.

Grammar and limits:

* Separators are spaces and tabs. A token is `key` or `key=value`.
* A key is 1–32 bytes of `[a-z0-9_.-]`; a value is 0–255 printable ASCII
  bytes (`0x21`–`0x7e`). The first `=` splits, so `root=UUID=ABCD-1234`
  has the value `UUID=ABCD-1234`.
* A malformed token is dropped on its own (and logged); the remaining
  tokens still parse. At most 32 tokens are kept.
* A repeated key keeps its first position and takes the last value.
* The raw command line is at most 1024 bytes; a longer line is cut at a
  token boundary (and logged).
* PID 1's vector is `argv[0] = "/init"` followed by every accepted token in
  order; `envp` is empty. The total is bounded by `BOOTARGS_ARGV_MAX`
  (2048 bytes).

The kernel validates shape only and never interprets a key: an unknown key
is still delivered (and grants nothing). The keys the default `init`
understands are `root=`, `usr=`, `rootflags=`, `usrflags=` and
`rootdelay=`; their policy (accepted `root=` forms `ramfs`, `UUID=`,
`PARTUUID=`, `/dev/<name>`, defaults `rootdelay=5` (max 30), disk root
`ro,nosuid`, `usr` `ro,nosuid`, FAT32 `uid=0,gid=0,fmask=0133,dmask=0022`)
is documented in `docs/boot/contract.md`. Other services do not read boot
arguments: `init` passes what they need in their own `spawn` argv.

---

## 3. Syscall table

Numbers are defined in `kernel/include/kernel/syscall.h` and dispatched by
the table in `kernel/syscall/syscall.c`. Number `0` is reserved as invalid.
Numbers are never reused or renumbered. The table has 142 slots (0..141)
and 128 bound handlers. Rebuild the user image together with the kernel.
Retired numbers (17 `ps`, 18 `meminfo`, 84 `proc_list`, 70..75 and 85..87)
return `-ENOSYS`; process and system information is `query` (138).
See sections 6.7–6.11 for the IPC clients.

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
| 12 | `dmesg` | `dmesg` | buf, capacity, cursor | bytes copied | `-errno` |
| 13 | `open` | `open` | path, flags | fd | `-errno` |
| 14 | `readfd` | `read` | fd, buf, len | bytes read | `-errno` |
| 15 | `writefd` | `write` | fd, buf, len | bytes written | `-errno` |
| 16 | `closefd` | `close` | fd | `0` | `-errno` |
| 17 | *(retired)* | — | Use `query` (138) `PROC_BASIC`/`THREAD_BASIC` | — | `-ENOSYS` |
| 18 | *(retired)* | — | Use `query` (138) `SYS_MEM` | — | `-ENOSYS` |
| 19 | `readdir` | `readdir` | fd, name, cap | `0` | `-errno` |
| 20 | `stat` | `stat` | path, `struct mupix_stat *` | `0` | `-errno` |
| 21 | `unlink` | `unlink` | path | `0` | `-errno` |
| 22 | `mkdir` | `mkdir` | path (mode ignored) | `0` | `-errno` |
| 23 | `getuid` | `getuid` | — | real uid | — |
| 24 | `getgid` | `getgid` | — | real gid | — |
| 25 | `setuid` | `setuid` | uid | `0` | `-errno` |
| 26 | `setgid` | `setgid` | gid | `0` | `-errno` |
| 27 | `shutdown` | `shutdown` | — | does not return | `-errno` |
| 28 | `endpoint_create` | `endpoint_create` | mode (0 = 0600) | fd | `-errno` |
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
| 70–75 | retired network calls | see 6.9 | — | — | `-ENOSYS` |
| 76 | `mmio_map` | `mmio_map` | dev_fd, vaddr | `0` | `-errno` |
| 77 | `io_in` | `io_in` | dev_fd, port, width | value | `-errno` |
| 78 | `io_out` | `io_out` | dev_fd, port, value, width | `0` | `-errno` |
| 79 | `dma_create` | `dma_create` | size | fd | `-errno` |
| 80 | `dma_phys` | `dma_phys` | fd | physical address | `-errno` |
| 81 | `device_open` | `device_open` | name, access | fd | `-errno` |
| 82 | reserved | — | — | — | — |
| 83 | `kill` | `kill` | pid, sig | `0` | `-errno` |
| 84 | *(retired)* | — | Use `query` (138) `PROC_BASIC`/`THREAD_BASIC` | — | `-ENOSYS` |
| 85–87 | retired discovery calls | see 6.11 | — | — | `-ENOSYS` |
| 88 | `set_thread_area` | `set_thread_area` | `struct user_desc *` | `0` | `-errno` |
| 89 | `get_thread_area` | `get_thread_area` | `struct user_desc *` | `0` | `-errno` |
| 90 | `shm_size` | `shm_size` | fd | bytes | `-errno` |
| 91 | `ipc_send_v2` | `ipc_send_v2` | ep_fd, msg | 0 | `-errno` |
| 92 | `ipc_recv_v2` | `ipc_recv_v2` | ep_fd, msg | 0 | `-errno` |
| 93 | `ipc_call_v2` | `ipc_call_v2` | ep_fd, msg | 0 | `-errno` |
| 94 | `ipc_reply_v2` | `ipc_reply_v2` | msg | 0 | `-errno` |
| 95 | `ipc_cancel` | `ipc_cancel` | tid | 0 | `-errno` |
| 96 | `waitpid` | `waitpid` | pid, status, options | PID or 0 with WNOHANG | `-errno` |
| 97 | `device_list` | `device_list` | buf, max, seq_out | count | `-errno` |
| 98 | `device_claim` | `device_claim` | dev_id, expected_gen, access, owner_gen_out | fd | `-errno` |
| 99 | `device_release` | `device_release` | dev_fd | 0 | `-errno` |
| 100 | `device_poll_event` | `device_poll_event` | after_seq_inout, event_out | 0 | `-errno` |
| 101 | `device_irq_wait` | `device_irq_wait` | dev_fd, timeout_ms, count_out | 0 | `-errno` |
| 102 | `device_irq_ack` | `device_irq_ack` | dev_fd | 0 | `-errno` |
| 103 | `device_dma_alloc` | `device_dma_alloc` | dev_fd, size, flags | DMA fd | `-errno` |
| 104 | `device_dma_quiesce` | `device_dma_quiesce` | dev_fd | 0 | `-errno` |
| 105 | `device_mmio_unmap` | `device_mmio_unmap` | dev_fd, vaddr | 0 | `-errno` |
| 106 | `device_info` | `device_info` | dev_fd, info_out | 0 | `-errno` |
| 107 | `input_read` | `input_read` | buf, max, timeout_ms | event count | `-errno` |
| 108 | `device_pci_read` | `device_pci_read` | dev_fd, offset, width, val_out | 0 | `-errno` |
| 109 | `probe` | *(no wrapper)* | op, arg1, arg2, arg3 | op-specific | `-errno` |
| 110 | `sigaction` | `sigaction` | sig, act, oldact | 0 | `-errno` |
| 111 | `sigprocmask` | `sigprocmask` | how, set, oldset | 0 | `-errno` |
| 112 | `sigreturn` | *(libc trampoline)* | frame | restored result | `-errno` |
| 113 | `setpgid` | `setpgid` | pid, pgid | 0 | `-errno` |
| 114 | `getpgid` | `getpgid`/`getpgrp` | pid | process group | `-errno` |
| 115 | `geteuid` | `geteuid` | — | effective uid | — |
| 116 | `getegid` | `getegid` | — | effective gid | — |
| 117 | `getgroups` | `getgroups` | size, `gid_t *list` | group count | `-errno` |
| 118 | `seteuid` | `seteuid` | uid | `0` | `-errno` |
| 119 | `setegid` | `setegid` | gid | `0` | `-errno` |
| 120 | `setgroups` | `setgroups` | size, `const gid_t *list` | `0` | `-errno` |
| 121 | `getcred` | `getcred` | `cred_info_t *` | `0` | `-errno` |
| 122 | `chmod` | `chmod` | path, mode | `0` | `-errno` |
| 123 | `fchmod` | `fchmod` | fd, mode | `0` | `-errno` |
| 124 | `chown` | `chown` | path, uid, gid | `0` | `-errno` |
| 125 | `fchown` | `fchown` | fd, uid, gid | `0` | `-errno` |
| 126 | `acl_get` | `acl_get_file` | path, `acl_info_t *` | `0` | `-errno` |
| 127 | `acl_set` | `acl_set_file` | path, `const acl_info_t *` | `0` | `-errno` |
| 128 | `acl_delete` | `acl_delete_file` | path | `0` | `-errno` |
| 129 | `cap_drop` | `cap_drop` | permitted, effective, inheritable | `0` | `-errno` |
| 130 | `cap_set_inheritable` | `cap_set_inheritable` | mask | `0` | `-errno` |
| 131 | `token_create` | `token_create` | `const cred_spec_t *`, flags, expires_ns (low[, high]) | token fd | `-errno` |
| 132 | `token_apply` | `token_apply` | token fd | `0` | `-errno` |
| 133 | `ipc_peer_cred` | `ipc_peer_cred` | `const mupix_ipc_msg_t *`, `cred_info_t *` | `0` | `-errno` |
| 134 | `device_set_security` | `device_set_security` | match, uid, gid, mode | `0` | `-errno` |
| 135 | `mount` | `mount` | source, target, fstype, flags, data | `0` | `-errno` |
| 136 | `umount` | `umount`/`umount2` | target, flags | `0` | `-errno` |
| 137 | `root_switch` | `root_switch` | new root path | `0` | `-errno` |
| 138 | `query` | `sys_query` | target, class, buf, len | bytes | negative errno (no errno translation) |
| 139 | `rename` | *(no wrapper; raw `syscall`)* | old path, new path | `0` | `-errno` |
| 140 | `dev_register` | `dev_register` | name, ep fd, type, `const mupix_dev_sec_t *` | `0` | `-errno` |
| 141 | `dev_unregister` | `dev_unregister` | name | `0` | `-errno` |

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
success. i386 loads the executable from MUPIXFS. The two 64-bit ports
resolve it through the VFS. The new program receives copies of `argv` and
`envp` on its stack (section 2.4). Empty arguments default to the path.
A bad vector pointer returns `-EFAULT`, an oversized vector `-E2BIG`, a
missing image `-ENOENT` and an invalid ELF header `-ENOEXEC`. Successful
exec closes descriptors marked `FD_CLOEXEC` (section 5.4).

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

**12 `dmesg(buf, cap, cursor)`** copies formatted kernel log records into
`buf` and returns the number of text bytes written (the NUL terminator is
included in the copy but not in the count). `cursor` is a user
`uint64_t *`: a NULL cursor starts at the oldest record, otherwise only
records with `seq > *cursor` are returned and `*cursor` is advanced to the
last record examined (a record that does not fit in `cap` is skipped but
still advances the cursor, so the resulting `seq` gap means records were
dropped). Each line is
`<mono_ns> <sev> <component>[<pid>.<gen>] event=<id> err=<error> <message>`.
The ring is record-based: it never exposes a half record, and it evicts the
oldest whole record when full. Requires `cap > 1` and writable ranges.
Reading the kernel log ring is `CAP_SYSLOG` (`-EPERM` otherwise). The old
`CONFIG_KMSG` build toggle and the riscv64 `-ENOSYS` behaviour are gone:
the ring exists on all three architectures.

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

**17 `ps()` / 18 `meminfo()`** are retired in ABI 0.24 and return
`-ENOSYS`. Process and thread information is `query` (138)
`PROC_BASIC`/`THREAD_BASIC`; memory accounting is `query` `SYS_MEM`. The
userland tools `ps` and `mem` print the records themselves.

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

**27 `shutdown()`** powers off through the architecture power hook;
returns `-ENODEV` only if the platform has no usable shutdown path.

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
`F_SETFD` (2), `F_GETFL` (3), `F_SETFL` (4), `F_DUPFD_CLOEXEC` (1030)
and `F_ENDPOINT_STATUS` (2048). The latter takes argument 0 and returns
0 for a live endpoint, `-EPIPE` after its last receive right disappears,
`-EINVAL` for another object type or `-EBADF` for an invalid descriptor.
This snapshot sends no message and cannot guarantee a future call succeeds.
Unknown commands return `-EINVAL`. `F_DUPFD*` returns the lowest free descriptor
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
`machine` the architecture name (`i386`, `x86_64` or `riscv64`) and an empty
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

The libc helper `mupix_thread_start` in `sched.h` runs `fn(arg)` on a
caller-owned stack with a 16-byte aligned top. Keep the stack allocated
until the thread exits. The helper returns the TID or a negative error.
Returning from the entry function exits that thread with status zero.
The helper uses `clone` and `exit` with the existing syscall numbers.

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

**70–75** retired in 0.9-D. The libc functions in `net.h` use IPC v2
to reach `netsrv` (6.9). Syscall 108 reads PCI configuration only for
the device identified by a valid claim descriptor.

**76..81 device capabilities** (`mmio_map`, `io_in`, `io_out`, `dma_create`,
`dma_phys`, `device_open`) are specified in section 7.3.

**85–87** retired in 0.9-E. `object_publish`, `object_unpublish` and
`service_open` no longer have kernel handlers. The libc discovery protocol
and new publication API are described in section 6.11.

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

**83 `kill(pid, sig)`** is the process primitive behind the process server
(6.10). It accepts `0` (existence and permission probe) and any signal
`1..31`: the disposition decides terminate/ignore/stop/continue, a caught
signal stays pending until it is delivered on the way back to user mode,
and `SIGKILL`/`SIGSTOP` can be neither caught nor blocked. A signal death
keeps the waitable status `128 + sig` (whose low seven bits are the
signal); `waitpid` (96) also reports stops and continues. The caller's
uid must equal the target process's uid, or the caller must hold
`CAP_KILL` (`-EPERM`). `pid` names a process or any of its threads, `-1`
every process and `< -1` the process group `-pid`; pid 1 is always
`-EPERM`, and pid 0 is reserved for 04.

**84 `proc_list(buf, max)`** is retired in ABI 0.24 and returns `-ENOSYS`.
Process listing is `query` (138) `PROC_BASIC`/`THREAD_BASIC`, which applies
the caller's own credential instead of a server's.

**109 `probe(op, arg1, arg2, arg3)`** is the debug-profile probe interface
(`kernel/debug/probe.c`, `libc/include/probe.h`). It exists only when the
kernel was built with probes (`PROFILE=debug`); otherwise it returns
`-ENOSYS`. `op` is `PROBE_OP_LIST` (0: `arg1` = `mupix_probe_info_t *buf`,
`arg2` = byte capacity; returns the number of records copied, `0` when
none fit, `-ERANGE` when the capacity is smaller than one record),
`PROBE_OP_SET` (1: `arg1` = probe id, `arg2` = 0/1), `PROBE_OP_READ`
(2: `arg1` = `mupix_probe_event_t *buf`, `arg2` = byte capacity; drains
ring events and returns the number copied) or `PROBE_OP_CLEAR` (3:
resets counters and the event ring). The records are fixed-width and
pointer-free: `mupix_probe_info_t` is 40 bytes
(`{uint32_t id; uint32_t enabled; uint64_t count; char name[24];}`) and
`mupix_probe_event_t` is 24 bytes
(`{uint32_t id; uint32_t cpu; uint64_t arg; uint64_t timestamp_ns;}`).
Requires `CAP_SYSLOG` (`-EPERM` otherwise);
probe ids are implementation-defined (`PROBE_*` in `kernel/probe.h`).

**110 `sigaction` / 111 `sigprocmask` / 112 `sigreturn`** are the S2 signal
surface. The user structs are `struct sigaction {handler, sa_mask,
sa_flags, sa_restorer}` and a 64-bit `sigset_t` (`libc/include/signal.h`);
`sa_flags` accepts only `SA_NODEFER` and `SA_RESETHAND` (anything else is
`-EINVAL`), `SIGKILL`/`SIGSTOP` cannot be caught, and `how` is
`SIG_BLOCK`(0)/`SIG_UNBLOCK`(1)/`SIG_SETMASK`(2). The handler is invoked
with the signal number as its only argument; while it runs the mask is
`old | sa_mask | {sig}` (`{sig}` omitted with `SA_NODEFER`), and
`SA_RESETHAND` resets the disposition to `SIG_DFL` first. `SIGKILL` and
`SIGSTOP` are silently removed from every mask the kernel accepts.

`sigreturn` is reached only through the libc trampoline stored in
`sa_restorer`. When a caught signal is delivered on the way back to user
mode, the kernel pushes a frame on the interrupted user stack:

```
[sp]      restorer    return address (the libc sigreturn trampoline)
[sp + w]  signum      the handler's int argument
[sp + 2w] sigcontext  saved registers and the old signal mask
```

(`w` is the machine word: 4 on i386, 8 on amd64 and riscv64; the frames are
56, 168 and 280 bytes.) The handler returns into the trampoline, which
passes the frame pointer to `sigreturn`; the kernel restores the saved
registers and mask and resumes the interrupted context with its original
result value. The frame is private to the trampoline and the kernel: its
field order is architecture-specific
(`arch/{i386,amd64,riscv64}/include/arch/signal.h`) and is not a stable user
ABI - userland must not build or modify one. A frame that is unreadable or
whose header does not carry a valid signal number is `-EFAULT`, and the
process is killed with `SIGSEGV` (no kernel panic).

The wait-status encoding is POSIX's (`W*` macros in `libc/include/unistd.h`):
`(code & 0xff) << 8` for a normal exit, `(sig << 8) | 0x7f` for a stop and
`0xffff` for a continue. A signal death is still stored legacy as
`128 + sig`, whose low seven bits are the signal, so `WTERMSIG`/`WIFSIGNALED`
read it correctly.

**113 `setpgid(pid, pgid)` / 114 `getpgid(pid)`** manage the process group
that a terminal's foreground group names. `pid` 0 is the caller and `pgid`
0 means the target's own pid, so `setpgid(0, 0)` starts a new group. A
process may change its own group or a direct child's, and only into an
existing group or a new one named after the target: `-EPERM` for an
unknown destination, `-EINVAL` for a negative value, `-ESRCH` for an
unknown target. `getpgid` returns the group (`getpgrp()` is
`getpgid(0)`). Sessions and controlling terminals are 04, so today there
is one implicit session and "the group exists" is the whole same-session
test; the "child already exec'd" check (`-EACCES`) is not applied yet.

**115..121 identity.** The process identity is one immutable, refcounted
`cred_t` (real/effective/saved user and group ids, up to `NGROUPS_MAX` (32)
supplementary groups, and the permitted/effective/inheritable capability
sets). `getuid`/`getgid` report the real ids, `geteuid`/`getegid` the
effective ones, and `getcred` copies the whole snapshot as the fixed-width
`cred_info_t` of `libc/include/cred.h`. `setuid`/`setgid` follow
POSIX.1-2017: with `CAP_SETUID`/`CAP_SETGID` any value is accepted and all
three ids move, otherwise the effective id may only move to the real or
saved value (`-EPERM` otherwise). `seteuid`/`setegid` change only the
effective id. `setgroups` requires `CAP_SETGID`; the kernel sorts and
deduplicates the list and `-EINVAL`s a size above 32. Every change is
copy-on-write: `cred_prepare` a private copy, edit it, `cred_commit` it.
`execve` applies `P' = P & I`, `E' = P'`, `I' = I` and the executable's
set-uid/set-gid bits (unless the mount is `MS_NOSUID`).

**122..128 metadata and ACLs.** `chmod`/`fchmod` need `R_SETATTR`
(owner effective uid or `CAP_FOWNER`); `chown`/`fchown` use the chown rules
(`CAP_CHOWN` for a uid change or an arbitrary group, the owner may set a
group it belongs to), with `-1` meaning "leave unchanged". A read-only
mount is `-EROFS`. `chown` always clears `S_ISUID`/`S_ISGID` on a regular
file; a write or truncate clears `S_ISUID` and (when group-exec is set)
`S_ISGID`. `acl_get_file` derives a three-entry ACL from the mode when the
inode stores none; `acl_set_file` validates the entries, needs
`R_SETATTR`, publishes a copy-on-write ACL and resyncs the mode;
`acl_delete_file` drops it. FAT32 stores no ACL (`FS_OP` side: set is
`-ENOTSUP`).

**129..130 capability narrowing.** `cap_drop` removes the named bits from
the permitted/effective/inheritable sets (there is no way to add one) and
`cap_set_inheritable` intersects the inheritable set with the mask and the
permitted set. Both are self-service and always allowed.

**131..134 Auth-A tokens, peer credentials and device policy.** These are
the A9/A10 additions (`libc/include/cred.h`, `kernel/security/token.c`,
`kernel/ipc/ipc.c`, `kernel/device/device.c`).

* **131 `token_create(const cred_spec_t *spec, flags, expires_ns)`** mints
  an unnamed credential-token object and returns a descriptor. It needs
  `CAP_CRED_ISSUE` in the effective set; `spec->permitted` must be a subset
  of the issuer's permitted set, and `effective`/`inheritable` must be
  subsets of `permitted` (`-EINVAL` otherwise). Changing any uid field
  needs `CAP_SETUID`, any gid field or the group list needs `CAP_SETGID`
  (`-EPERM`). `cred_spec_t` mirrors `cred_info_t` (three uid, three gid,
  `ngroups` + 32 groups, then permitted/effective/inheritable `cap_t`).
  `flags` is `TOKEN_ONE_SHOT` (1) or 0. `expires_ns` is an absolute
  `CLOCK_MONOTONIC` deadline in nanoseconds (0 = none); because it is
  64-bit and arguments are machine words, i386 passes the low word in `a2`
  and the high word in `a3`, while amd64/riscv64 pass it in `a2`.
* The descriptor's handle rights are `TOKEN_ACCESS_APPLY` (1 << 8) and
  `TOKEN_ACCESS_DUP` (1 << 9), above every `OBJECT_ACCESS_*` bit. `dup`,
  `restrict` and IPC transfer can only narrow them.
* **132 `token_apply(fd)`** replaces the calling process's credential (all
  threads) with the token's immutable `cred_t`. It needs
  `TOKEN_ACCESS_APPLY` (`-EACCES`), and a consumed `TOKEN_ONE_SHOT` or an
  expired token is also `-EACCES`. The token's inheritable set is what
  survives the next `execve` (`P' = P & I`).
* **133 `ipc_peer_cred(const mupix_ipc_msg_t *msg, cred_info_t *out)`**
  copies the immutable sender snapshot the kernel captured when `msg` was
  sent. The snapshot does not change if the sender later calls `setuid`
  or drops capabilities. It is the per-thread snapshot of the last message
  received; a second receive, `ipc_reply_v2` or thread exit releases it,
  and `-ENOENT` means there is none. Servers authorize with
  `security_check(&peer, ...)` (`libsec`), never with a self-declared uid.
  `IPC_FLAG_PEER` in `deadline_ns` is still filled with
  `(euid_hint << 32) | pid` for diagnostics, but only the snapshot is
  authoritative.
* **134 `device_set_security(match, uid, gid, mode)`** applies the init
  device policy: `match` is an exact `/devices` node name, a device kind
  class (`block`, `net`, `gpu`, `input`, `audio`, `usb`, `other`) or `*`.
  It needs `CAP_DEVICE_CLAIM` (`-EPERM`) and returns `-ENOENT` when nothing
  matched. New opens compute their handle grant from the updated
  descriptor; handles already open keep their grant.

**138 `query(target, class, buf, len)`** is the information-class syscall
(task 02 §3.4): one call, one class, no persistent state and no path. The
public header is `libc/include/query.h`. It returns the number of bytes
written or a **negative errno directly**; the libc wrapper `sys_query`
does not set `errno` (deliberate documented exception to the usual
`-1` + `errno` convention, because this is a kernel primitive and not a
service).

`target` is a process identity: `-1` (`SYS_QUERY_SELF`) the caller, `0`
(`SYS_QUERY_ALL`) every process the caller may see for the list classes
and "the system" for the system classes, otherwise a PID. A target names a
process (thread-group leader), never a non-leader tid (`-EINVAL`). A
missing or already exited process is `-ESRCH`. `PROC_CRED`, `PROC_VM` and
`PROC_HANDLES` reject target `0` with `-EINVAL`; `ENDPOINT_LIST`,
`MOUNT_LIST`, `SYS_MEM` and `SYS_UPTIME` only accept `0`.

| Class | Value | Target | Shape |
|-------|-------|--------|-------|
| `PROC_BASIC` | 1 | `0`, pid, `-1` | list of `query_proc_basic_t` |
| `PROC_CRED` | 2 | pid, `-1` | `query_proc_cred_t` |
| `PROC_VM` | 3 | pid, `-1` | `query_proc_vm_t` |
| `PROC_HANDLES` | 4 | pid, `-1` | list of `query_proc_handle_t` |
| `THREAD_BASIC` | 5 | `0`, pid, `-1` | list of `query_thread_basic_t` |
| `ENDPOINT_LIST` | 6 | `0` | list of `query_endpoint_info_t` |
| `MOUNT_LIST` | 7 | `0` | list of `query_mount_info_t` |
| `SYS_MEM` | 8 | `0` | `query_sys_mem_t` |
| `SYS_UPTIME` | 9 | `0` | `query_sys_uptime_t` |

Authority: the caller's credential is snapshotted at syscall entry. The
caller's own process is always allowed. Another process is allowed when
its effective uid equals the caller's, or when the caller's EFFECTIVE set
contains `CAP_DAC_READ_SEARCH`; otherwise `-EACCES`. `CAP_DAC_OVERRIDE`
grants nothing here. For `target = 0` the visibility filter runs BEFORE
counting, so `total` counts only visible processes and the PID, number or
existence of the others never leaks. `ENDPOINT_LIST` requires
`CAP_DAC_READ_SEARCH` (else `-EACCES`); `MOUNT_LIST`, `SYS_MEM` and
`SYS_UPTIME` are readable by every process.

Wire format:

* Every record is fixed width, explicitly padded, 8-byte aligned and
  pointer-free. `char[N]` fields are NUL-terminated and truncated when the
  source does not fit. Layouts are in section 11.9.
* List classes start with `query_list_hdr_t {uint32_t total, index, count,
  reserved}` (16 bytes). The caller sets `index` (0 first), the kernel
  returns `total`, `count` and `count` consecutive records after the
  header. `len < sizeof(hdr) + sizeof(record)` is `-ERANGE`;
  `index >= total` returns `total`, `count = 0` and 16 bytes.
* Single-record classes need `len >= sizeof(record)`; a short buffer is
  `-ERANGE` and nothing is written.
* `buf == NULL` or an invalid user range is `-EFAULT`; an unknown class or
  an invalid target is `-EINVAL`; `len > 64 KiB` is `-EINVAL`.
* `VFS_PATH_MAX` is 256 (section 10.2). `MOUNT_LIST.target` and every path
  buffer in the ABI are that wide, so all records have the same size on
  every architecture.
* Each call is one snapshot; there is no atomicity across calls. Records
  carry their own identity (`pid`/`start_seq`, `handle_id`, `mount.id`),
  so a caller tolerates entries appearing or disappearing while it pages.

**Init policy files (Auth-A A10).** `init` reads two files from the initrd
at boot:

* `/etc/mupix/services.policy` - one line per service:
  `service=<name> path=<exec> uid=<n> gid=<n> groups=<n,n>
  caps=<NAME,NAME> inherit=<NAME,NAME> endpoint_mode=<oct>`. Capability
  names are the `CAP_` names without the prefix (`SETUID`, `KILL`, ...);
  `none` or an empty list is the empty set; a missing `inherit` defaults to
  `caps`. `init` mints one `TOKEN_ONE_SHOT` from its own permitted set for
  each spawn and the child applies it before `execve`, so a service starts
  with exactly its policy credential. A service without an entry gets a
  fail-closed token with no capabilities. `endpoint_mode` is the mode of the
  service's endpoint object (0 means the owner-only `0600`).
* `/etc/mupix/devices.policy` - one line per rule:
  `match=<node|class|*> owner=<uid> group=<gid> mode=<oct>`. Rules apply in
  file order through syscall 134.

Both files live in the initrd; the default sources are
`profiles/services.policy` and `profiles/devices.policy`.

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

`endpoint_create()` (28) creates an endpoint owned by the caller's
effective uid/gid (mode 0 means owner-only `0600`; a non-zero argument is
the `07777` mode), installs a handle granting READ, WRITE, IPC_CALL,
IPC_SEND, IPC_RECV and TRANSFER, and returns it.

**IPC v2** uses `mupix_ipc_msg_t` in `ipc.h` (64 bytes on all targets).
`IPC_FLAG_PEER` (bit 2) is valid only on `ipc_recv_v2`. On entry,
`deadline_ns` specifies the usual timeout. After a successful receive
with this flag it holds the sender process PID in the low 32 bits and an
effective-UID hint in the high 32 bits. Use `ipc_peer_pid` and
`ipc_peer_uid` to read them, but authorize only with the immutable
snapshot returned by `ipc_peer_cred` (133, section 3.1): the word is
diagnostic and never an authority input. Without the flag the field
remains zero on output. Initialize each new receive with `ipc_msg_init`.
Sections 6.2–6.5 describe legacy IPC v1.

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

The default init registers `block` after `blksrv` reports readiness.
`block_client_init_service` and `block_client_init_v2` use IPC v2,
`BLOCK_V2_IPC_PROTO` (`BLK2`) in `block_ipc.h`. A profile can select
a named driver such as `block.vda`. The kernel has no block IPC client.

Word 0 packs the opcode in the low 32 bits and the sector count in the
high 32 bits. QUERY (1) returns geometry and device/owner generations.
READ (2) and WRITE (3) pass a 64-bit LBA, buffer offset, expected owner
generation and one shared memory or DMA capability. FLUSH (4) commits
pending data when supported. The client limits transfers to 64 KiB.
Reconnection checks device identity and geometry. A failed write is never
automatically repeated. See `blockclient.h` and `user/blktest`.

`LIST` (5, `BLK_LIST`) enumerates every block device and partition the
server owns. The request carries one shared-memory capability of at least
`sizeof(blk_list_t)` bytes with words 1–3 zero; the reply is
`{status, count}`. The page receives a `blk_list_t`: magic `BLKL`
(`BLK_LIST_MAGIC`), version 1, the entry count and entry size, then up to
`BLK_LIST_MAX` (32) `blk_dev_info_t` entries. Entries are ordered with the
whole disk first (`index` 0), then partitions in table order (`index`
1..n). Each entry has the `/dev` node basename (`dev`,
`BLK_DEV_NAME_MAX`), `flags` (`BLK_INFO_FLAG_GPT`, `BLK_INFO_FLAG_WRITABLE`),
`sector_size`, the 64-bit `start_lba`/`nsect`, the MBR disk signature
(`disk_sig`) or the raw on-disk GPT `part_guid`/`disk_guid` bytes.
`blk_list_valid()` checks the header; `blksrv` publishes the same nodes
under `/dev`.

### 6.8 Filesystem server protocol

After the block dependency is ready, `fssrv` selects a volume and mount
point from the profile. Init registers `fs`. The libc client in
`libc/src/fsclient.c` routes paths under that mount via IPC v2 with
`FS_V2_IPC_PROTO` (`FSV2`). The kernel retains the boot MUPIXFS and
descriptor primitives. See `fs_ipc.h` for word packing and flags.

* The low 16 bits of word 0 select OPEN, READ, WRITE, CLOSE, READDIR,
  STAT, CREATE, MKDIR, UNLINK, LSEEK, FSTAT, TRUNCATE, DUP, ADOPT or
  MOUNT_INFO (1–15). A shared page carries the path or payload.
* `FS_OPEN_WANT_TOKEN` requests a read-only `MXFD` shared-memory token.
  The client uses its descriptor for dup, fork and exec inheritance.
  The token identifies the server, volume and file generations. An old
  token cannot silently bind to a replacement volume.
* `MUPIX_CWD`, `MUPIX_FS_FDS` and `MUPIX_FS_CLOEXEC` carry the libc
  routing metadata through exec. If the list of remote descriptors to close
  exceeds the 512-byte serialization buffer, libc fails with `E2BIG` and
  keeps those descriptors open in the old image. Kernel vector and string
  limits still apply. See `user/fstest` for working examples.
* Path operations (`OPEN`, `STAT`, `CREATE`, `MKDIR`, `UNLINK`,
  `TRUNCATE`) carry a volume id in word 3; 0 keeps the historical
  "first open volume" behaviour. A client pinned to one mount passes the id
  from `MOUNT_INFO` or `OPEN_VOLUME`, so two mounts of one server can never
  be confused.
* `SYNC` (19) takes either a file token (words 1–3) or an all-zero token
  with the volume id in word 2. FAT32 writes through, so the call only has
  to finish with `BLOCK_V2_OP_FLUSH`; it returns 0 only after the device
  acknowledged the flush, otherwise the negative errno.
* `UNMOUNT` (23) takes the volume id in word 1. It stops accepting new
  `OPEN`s immediately; with open handles it returns `-EBUSY` and the handle
  count in reply word 1, and existing handles stay usable so they can
  drain. A later call detaches the volume: its handles are invalidated and
  `OPEN` returns `-ENODEV` until it is opened again. `user/fsynctest`
  covers sync, busy, detach and persistence on remount.
* `LIST_VOLUMES` (24) takes a maximum entry count in word 1 and writes
  `uint32_t` volume ids into the shared page; reply word 1 is the count.
  The PID 1 shutdown coordinator uses it to address every open mount.
* `PROBE_VOLUME` (20) and `OPEN_VOLUME` (21) carry `fs_volume_req_t` in the
  client's shared page: `size`, `flags` (`FS_VOL_F_READONLY`), `partition`
  (0 = whole device, 1..n = partition index), the synthetic
  `uid`/`gid`/`fmask`/`dmask`, the `MS_*` `mount_flags` recorded on the
  volume, and the block service name `dev` (NUL-terminated,
  `FS_VOL_DEV_MAX`). `PROBE_VOLUME` validates the FAT32 BPB and writes
  `fs_volume_rep_t` back over the request: `fstype` (`FS_VOL_FS_FAT32`),
  the FAT `volume_id`, `sector_size`, `cluster_count`, `root_cluster`,
  `total_sectors`, the echoed `partition` window (`part_start`,
  `part_nsect`) and the GPT/MBR identity (`disk_signature`, `part_index`,
  `part_guid`). `OPEN_VOLUME` replies `[status, volume_id, 0, 0]`; a
  second open of the same device/partition shares the volume (refcount)
  and returns the same id. `CLOSE_VOLUME` (22) takes the id in word 1;
  the last close detaches the volume and invalidates its file handles.
  The id is what `mount_userfs_data_t` carries to the kernel (section
  10.1).

### 6.9 Network server protocol

The libc functions in `net.h` and `netclient.h` use the `net` service,
IPC v2 and `NET_SVC_IPC_PROTO` (`NSV2`). `netsrv` runs Ethernet, ARP,
IPv4, ICMP, UDP, TCP and DNS. It connects to a modular `net.<device>`
driver via `net.v2` or claims an unbound VirtIO NIC directly. There is
no kernel protocol stack. With no usable NIC, operations can return
`ENODEV` and boot can proceed.

* Word 0 packs the operation (low 32 bits) and socket handle (high 32
  bits). The operations are SOCKET, BIND, CONNECT, SEND, RECV, SENDTO,
  RECVFROM, CLOSE, RESOLVE, PING and INFO (1–11). See `net_ipc.h`.
* A handle includes a slot and generation. Word 3 carries the server
  generation for operations on an existing socket. Socket operations
  must not reuse a handle after a server restart or NIC change.
* Payloads travel in a shared 4096-byte page. IPv4 values use host order.
  The server checks the capability size. Calls have bounded deadlines
  and a dead endpoint returns `EPIPE`. See `user/nettest`.

### 6.10 Process server protocol

**EXPERIMENTAL.** Implemented by `user/procsrv` (server) and `user/kill`
(client); the public header is `libc/include/proc_ipc.h` and the client
library is `libc/src/procclient.c`.

The process server moves process *management policy* to ring 3 while the
kernel keeps the primitive (`kill` 83; fork/exec/wait/clone stay kernel
primitives of their own). PID 1 starts it like the other servers. Init
registers its endpoint as `/services/proc` and clients discover it with
`service_open("proc", ...)` (6.11).

Process INFORMATION is not served here any more (ABI 0.24): clients use
the kernel's `query` (138, section 3.1) directly, so the kernel checks the
client's own credential rather than the server's.

`PROC_IPC_PROTO` uses IPC v2 call/reply with a two-second client deadline.
The client receives only IPC_CALL on the endpoint. Each reply goes to its
originating thread.

| Direction | Words |
|-----------|-------|
| request | `{op, arg0, arg1, arg2}` |
| reply | `{status, value0, value1, 0}` |

| `op` | `arg0` | `arg1` | reply |
|------|--------|--------|-------|
| `PROC_OP_KILL` (3) | pid | signal | `status` = kernel result |

* `status` is 0 or a negative errno (Linux numbers): `-ESRCH`, `-EPERM`,
  `-EINVAL`.
* The server runs with the credentials it was started with, so the
  kernel's permission check applies to the server. A program that needs
  the kernel to check its own credential uses `kill` directly.

### 6.11 Userspace service registry

`/services/name` is a logical name. The default init hosts the registry
in `user/init/registry.c`. It owns the IPC receive endpoint, gives children
a CALL-only descriptor and sets `MUPIX_REGISTRY=<fd>` across exec via libc.
The descriptor number has no ABI meaning. A custom init may omit discovery
or supply its own endpoint with `service_set_registry(fd)` before exec.
`service_registry_fd()` returns -1 when absent. The environment names
an already inherited descriptor and grants no authority on its own.

| libc call in `unistd.h` | Result |
| --- | --- |
| `service_open(name, rights)` | New descriptor for interface version 1 |
| `service_open_version(name, rights, version, &gen)` | New descriptor and optional registration generation |
| `service_publish(fd, name, version, &gen)` | 0 and a new generation for the publisher |
| `service_unpublish(name, gen)` | 0 if both publisher PID and generation match |

The default policy is ownership-based: any live process may publish, open
and remove names, but profile names stay reserved and removal only
succeeds for the publisher's PID and registration generation. There is no
uid gate. Dynamic names are single components of 1–24 bytes without `/`,
matching the three payload words. Profile `publish=` names fit the
existing 15-byte profile field and remain reserved during restarts. `svc`
is reserved. The registry has 48 slots subject to process FD limits. It
never recycles a 32-bit registration generation. Interface versions are
1–65535, independent of IPC envelope version 2 and service-specific
protocol tags.

`registry_ipc.h` defines `REGISTRY_PROTO` and operation codes. Word 0
packs operation, rights, version and generation from low to high in
8, 8, 16 and 32 bits. Words 1–3 hold the zero-padded name. Publish passes
exactly IPC_CALL|TRANSFER so init can delegate a CALL-only copy.
Lookup returns the requested subset of the exported rights, never
IPC_RECV or TRANSFER. Console output exports WRITE. Reply word 0 is a
signed status, word 1 the generation. The libc timeout is two seconds.

Errors include `ENOENT` for missing names or bootstrap, `EEXIST` for
collisions, `ENOTSUP` for a version mismatch, `EACCES` for excess rights
or stale removal, and `ENAMETOOLONG` for oversized names. The last receive
handle closing wakes IPC v2 callers with `EPIPE`. Lookup, republish and
periodic sweeps discard dead entries. Old descriptors keep referring to
the dead endpoint. Removing a name alone does not revoke existing handles.

#### Power requests (`SVC_OP_POWER`, 12)

`SVC_OP_POWER` is sent to `/services/svc`; the PID 1 shutdown coordinator
runs it. Word 0 is the op with the mode in the high 32 bits
(`SVC_POWER_OFF` 0, `SVC_POWER_REBOOT` 1, `SVC_POWER_QUIESCE` 2); word 1
carries flags (`SVC_POWER_F_FORCE`). `poweroff`/`reboot` do not reply on
success. Otherwise the reply is a signed status in word 0, the last phase
in word 1 and packed counts in words 2–3 (stopped|unbound and
synced|quarantine). The coordinator freezes service management, stops
sessions, detaches log storage, syncs and unmounts every volume, stops fs
and block, unbinds drivers, verifies DMA quiescence and only then powers
off or resets. A failed sync or block flush refuses power-off with `EIO`
unless the caller forced it; an unmount `EBUSY` only warns.

Authorization is `CAP_SYSTEM_SHUTDOWN` on the peer credential. Until
Auth-B (task 05) exists, a caller without it is also accepted when it is
the boot identity; `powerctl` itself carries no capability.

The coordinator phases are `SVC_POWER_PHASE_*` in `svc_ipc.h`: REQUESTED,
FREEZE, SESSIONS_DOWN, SYNC, UNMOUNT, STOP_FS, FLUSH_BLOCK, STOP_BLOCK,
UNBIND, DMA_VERIFY, FINAL_LOG, then POWER_OFF or RESET (ABORT when the
chain fails). Sync always precedes every service stop. The total budget
is 60 s; a stop timeout escalates to `SIGKILL` and continues, a
quarantined device is reported and continues, and a failed sync or block
flush aborts the power off unless the request set `SVC_POWER_F_FORCE`.
A second request while one is active gets `-EBUSY`; an aborted request
leaves the system running and returns the status to the caller.
`SVC_POWER_QUIESCE` runs the same chain through DMA verification,
returns the summary and never powers off. Per-phase timeouts and the
error policy are in `docs/boot/shutdown.md`.

### 6.12 Console control protocol

The console service (`consrv`, published as `/services/console`), or the
display terminal service (`dispsrv`) when a framebuffer is present, owns
the terminal state. Besides the byte messages of 6.3.1, it accepts
terminal control requests on the console endpoint pair inherited as fds
0/1/2 (`libc/include/console.h`):

* A request is an **IPC v2 CALL** (`ipc_call_v2`) on fd 0 (the input
  endpoint, full access) or fd 1/2 (the output endpoint; init grants
  `ACCESS_WRITE | ACCESS_IPC_SEND | ACCESS_IPC_CALL | ACCESS_TRANSFER`).
  The call carries one capability: a shared-memory object with the request
  payload.
* Envelope: `proto = 0x434f4e53` ("CONS"), `cap_fd` = the shared-memory
  descriptor, `words[0]` = operation, `words[1]` = payload length,
  `words[2]` = `tcsetattr` action for `SETATTR` (`TCSANOW`, `TCSADRAIN`,
  `TCSAFLUSH`) and 0 otherwise, `words[3]` = 0.
* Operations: `GETATTR` (1), `SETATTR` (2), `GETWINSZ` (3), `SETWINSZ` (4),
  `GETPGRP` (5), `SETPGRP` (6). The payload is `struct termios` (60 bytes)
  for the first two, `struct winsize` (8 bytes) for 3/4 and one `int`
  process group id (4 bytes) for 5/6. For `SET*` the client fills it
  before the call; for `GET*` the server fills it before replying.
* The reply reuses the envelope in place (`ipc_reply_v2`): `words[0]` is 0
  or a negative errno, `words[1]` the accepted payload length,
  `words[2..3]` 0 and `cap_fd` -1.

`tcgetattr`, `tcsetattr`, `tcgetpgrp`, `tcsetpgrp` and the terminal subset
of `ioctl` (TCGETS, TCSETS, TCSETSW, TCSETSF, TIOCGWINSZ, TIOCSWINSZ,
TIOCGPGRP, TIOCSPGRP) in libc are thin clients of this protocol; there is
no kernel ioctl. The declarations are in `libc/include/console.h` (there
is no `<sys/ioctl.h>` yet) and `struct termios`/`struct winsize` are in
`libc/include/termios.h` (section 11.7). A descriptor that cannot reach
the console endpoint fails with `ENOTTY`.

The foreground process group is the target of the terminal's signals:
with `ISIG` on, `VINTR`/`VQUIT`/`VSUSP` deliver `SIGINT`/`SIGQUIT`/
`SIGTSTP` to it, and a real `TIOCSWINSZ` change delivers `SIGWINCH`.
`SETPGRP` rejects a non-positive group with `EINVAL` and a group that does
not exist with `EPERM`; until sessions exist (04) every process is in one
implicit session, so an existing group is in the terminal's session, and
PID 1's group is always accepted.

The ordinary console messages are unchanged: clients still write output
with `write(fd, ...)` and read input with `read(fd, ...)`, and consrv still
delivers input one byte per message.

### 6.13 Log service protocol

`logd` is published as `/services/log` and serves the userspace record ring
(the ring itself is owned by `init`); the kernel ring holds the other records
in the same format. The wire definitions are `libc/include/log.h` (shared
with the kernel), the IPC client is `libs/liblog` (`log_client.h`,
`log_proto.h`, `log_service.h`) and the init-owned ring state is
`libs/liblog/include/log_shared.h`.

A record is `log_hdr_t` (section 11.8) followed by `msg_len` message bytes
and zero-padded to an 8-byte boundary. `component_len`/`msg_len` are the only
length sources: neither `component[]` nor the message is NUL-terminated.
Severities are `TRACE`(0), `DEBUG`(1), `INFO`(2), `WARN`(3), `ERROR`(4) and
`FATAL`(5). Event ids are 16-bit and grouped by subsystem in the high byte
(`0x00xx` kernel, `0x01xx` auth, `0x02xx` VFS, `0x03xx` devices, `0x04xx`
boot/init/services, `0x05xx` network, `0x06xx` block). `pid == 0` marks a
kernel record, and `LOG_F_TRUNCATED` marks a clipped message.

Messages are IPC v2 envelopes (`mupix_ipc_msg_t`):

| Field | Meaning |
|-------|---------|
| `proto` | `LOG_IPC_PROTO` = `0x4c4f4731` ("LOG1") |
| `words[0]` | `LOG_OP_*` in the low 16 bits |
| `words[1]` | payload length for the operation |
| `words[2..3]` | reserved, 0 |
| `cap_fd` | the operation's shared-memory or directory capability, `-1` if none |

| Op | Name | Direction | Payload |
|----|------|-----------|---------|
| 1 | `LOG_WRITE` | one-way send | SHM: `log_write_req_t` + message |
| 2 | `LOG_QUERY` | call | SHM: `log_query_req_t` in, `log_query_resp_t` + records out |
| 3 | `LOG_STATS` | call | SHM: `log_stats_t` out |
| 4 | `LOG_ATTACH_STORAGE` | call | directory fd capability |
| 5 | `LOG_DETACH_STORAGE` | call | none |

* `LOG_WRITE` is a non-blocking send (`IPC_FLAG_NONBLOCK`): success only
  means the record was queued. `pid`, `generation`, `mono_ns` and `seq` are
  filled by the server from the kernel peer credentials and its own clock; a
  client cannot forge them. `-EAGAIN` means the queue, the per-sender quota
  (64 KiB retained, 1000 records/s) or the severity policy refused it. The
  ring reserves 25% of its space for `ERROR`/`FATAL`.
* `LOG_QUERY` returns at most 4096 records / 256 KiB per call. `index` is a
  0-based ordinal in the filtered result set, `total` the size of the whole
  set, `next_index` the index for the next call and `used_bytes` the record
  bytes in this reply. Calls are not atomic with each other; records carry
  `seq`, so a reader can detect a gap. `component` is a prefix match and 0
  means "no bound" or "any" for the other filter fields; `pid == 0` means
  the caller's own pid.
* Access: without `CAP_SYSLOG` in its kernel-certified peer credential
  (section 3.1, syscall 133) a caller may only query its own
  pid/generation, and a kernel-only source mask is `-EACCES`; any other
  filter is `-EACCES` too. Storage attach/detach is
  reserved to the log server's own identity or a `CAP_SYSLOG` holder.
* Replies reuse the envelope in place: `words[0]` is 0 or a negative errno
  and `words[1]` a detail (payload size for `LOG_QUERY`). The capability is
  closed by the server unless it took ownership (storage attach).
* Storage: with a storage directory attached, `logd` appends the canonical
  text line to `messages` and rotates through `messages.1`..`messages.3` at
  1 MiB each. `messages.seq` is the durable cursor (boot id and last stored
  sequence), so a restarted `logd` neither loses nor repeats records. Without
  usable storage it keeps running in degraded mode (`LOG_STATS.degraded`).
* `SYS_DMESG` (12) is the kernel-ring reader with a sequence cursor;
  `LOG_QUERY` is the logd reader over both sources. `user/dmesg` uses the
  query by default and `-k` for the direct syscall; `user/logread` and
  `user/logctl` are the other readers.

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
`PROT_NONE` retains the frame and its contents while preventing access
through the user address, including kernel copies on behalf of a syscall.
A copy starting on that page fails with `EFAULT`. Restoring permissions
with `mprotect` makes the original contents accessible again.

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

When a framebuffer is present, init starts `dispsrv` as the session terminal
service and routes the interactive shell's fd 0/1/2 to the console endpoint
pair it owns (the same CONS control protocol as consrv, section 6.12). The
terminal is a libtty instance: client output is rendered from its screen
model, and the terminal text is mirrored to the kernel console so the serial
console stays observable. `consrv` keeps the kernel console, the hardware
input queue and `/services/input`: init creates one forwarding pipe, passes
its write end to consrv (`--forward-fd=N`, non-blocking) and its read end to
dispsrv (third argument). consrv translates every key event with its live
keymap (the one `kbdctl` changes) and writes the bytes, serial bytes included,
into that pipe; dispsrv feeds them into its line discipline with
`tty_input()`. Exactly one process consumes the hardware input queue, so the
display terminal and the serial console both follow the active layout.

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
port base and size, and IRQ. The registry assigns a generation to each
device and another generation to each ownership change.

#### The access model: discovery, inspection, ownership

Three independent authorities replace a single "owner" concept:

1. **Discovery** - see that a device exists and read its metadata. Device
   enumeration and `/devices` name resolution; no handle and no claim.
2. **Inspection** - use the device's bounded, safe, read-only interface. A
   namespace handle plus kernel-validated operations; no control operation.
3. **Ownership** - take operational control. `device_claim` gives exclusive
   ownership; MMIO, port I/O, IRQ, DMA and reset are bound to it.

| Access | Multiple users | Exclusive claim | Interface |
|--------|----------------|-----------------|-----------|
| Device enumeration | Yes | No | `device_list`; read/search on `/devices` |
| PCI config inspection | Yes | No | `device_pci_read` |
| Device metadata | Yes | No | `device_info`, `device_poll_event` |
| PCI config write | No | Yes | Claim owner only; no separate generic syscall (port I/O 0xCF8/0xCFC or ECAM MMIO) |
| MMIO mapping | Design-dependent | Usually yes | MUPIX: claim mandatory, no sharing |
| DMA control | No | Yes | `device_dma_alloc`/`device_dma_quiesce`; claim mandatory |
| IRQ configuration | No | Yes | `device_irq_wait`/`device_irq_ack`; claim mandatory |
| Device reset | No | Yes | Claim owner's own protocol; no separate generic syscall |

`dev_gen` identifies the device instance (bumped on slot reuse) and
`owner_gen` identifies one ownership epoch (bumped on every claim, release
and revoke). A claim capability is stamped with its `owner_gen`; a stale
one is `-ENODEV`. A claim is a handle-refcounted object: `device_release`
or closing the last claim descriptor revokes it, removes every MMIO VMA in
every mapping process (SMP TLB shootdown), silences the IRQ, and finalizes
DMA. DMA that was not quiesced leaves the device `QUARANTINED`: the frames
stay out of the allocator and every operation on the device returns
`-ENODEV` until it is unregistered.

#### `device_open(name, access)` (81)

Opens a namespace handle below `/devices`; the node's DAC and the requested
`access` mask decide what the handle may do. Opening a name does not
acquire the hardware. A namespace handle can enumerate/inspect (with READ:
`device_info`, `device_pci_read`) but can never map a register window,
issue port I/O, subscribe to interrupts or allocate device-scoped DMA; a
WRITE-only handle cannot inspect either.

#### Device ownership (97..100)

Use `device_list` for a snapshot, then pass the selected record's
`dev_id` and `dev_gen` to `device_claim` with the required access mask.
A stale generation returns `-ENODEV`. A second owner or a conflicting port
window returns `-EBUSY`. Use the resulting claim descriptor for hardware
operations. A driver launched by PID 1 receives a restricted claim directly
(READ|WRITE, no TRANSFER). `device_release` revokes the claim. Closing the
last claim descriptor also ends ownership. Use `device_poll_event` with the
snapshot sequence and refresh the snapshot after `-ERANGE`.

#### `mmio_map(dev_fd, vaddr)` (76)

Maps the device's MMIO window `[mmio_base, mmio_base + mmio_size)` into the
caller at `vaddr`. Requires read+write on a live device claim. `vaddr` must be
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
machinery, and returns a descriptor granting read+write. It requires
`CAP_DEVICE_CLAIM` (`-EPERM` otherwise): knowing a physical address is only
safe for a process already trusted with device control. The object is
owned by the caller's effective ids with mode `0600`; the handle is the
capability.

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
set only by the `CAP_DEVICE_CLAIM`-gated `dma_create`, and the query is gated on it.

#### Errors

All six calls return a negative errno on failure: `-EPERM` (no
`CAP_DEVICE_CLAIM` for DMA), `-EACCES` (DAC denied, or a namespace handle
asking for an operational operation), `-ENOENT` (unknown
device name), `-ENODEV` (no MMIO window, no port space, non-PCI device for
config read, stale generation, revoked handle, quarantined device), `-EINVAL`
(bad/insufficient handle, unaligned or out-of-area address, overlapping
mapping, port outside the range, plain shm for `dma_phys`), `-EBUSY` (the
device is already exclusively owned, including a namespace handle asking
for an operational operation while another process owns it), `-EBADF` (bad
descriptor), `-ENOMEM` (no frames or VMA node).

---

## 8. Credentials and permissions

Auth-A replaces the old single effective uid/gid with one immutable,
refcounted credential. The design summary is `docs/auth/model.md`; the
enforcement is `security_check` (`libc/src/security.c`, shared by the
kernel and libsec).

### 8.1 The credential (`cred_t`)

* `cred_t` (`libc/include/cred.h`) holds real/effective/saved user ids,
  real/effective/saved group ids, up to `NGROUPS_MAX` (32) sorted
  supplementary groups and three capability sets:
  `cap_permitted`, `cap_effective`, `cap_inheritable`
  (`cap_effective` and `cap_inheritable` are subsets of permitted).
* A published `cred_t` is never modified. A change is a private copy
  (`cred_prepare`), an edit, then `cred_commit` on the process. `fork` and
  `clone` share the reference. `execve` applies `P' = P & I`,
  `E' = P'`, `I' = I` and, unless the mount is `MS_NOSUID`, the
  executable's set-uid/set-gid bits.
* `getuid`/`getgid` return the real ids, `geteuid`/`getegid` the effective
  ones and `getcred` the whole snapshot (syscall 121).
* There is no uid-0 authority anywhere: PID 1 is privileged only because
  its credential carries the Auth-A capability set, and every other
  process gets capabilities from a token.

### 8.2 Identity changes

`setuid`/`setgid`/`seteuid`/`setegid` follow POSIX.1-2017: with
`CAP_SETUID`/`CAP_SETGID` any value is accepted and `setuid`/`setgid` move
all three ids; otherwise the effective id may only move to the real or
saved value (`-EPERM`). `setgroups` requires `CAP_SETGID`. Capabilities are
never gained by these calls; only `token_apply` (132) installs a token's
credential.

### 8.3 Capabilities

| Bit | Name | Enforced at |
|-----|------|-------------|
| 0 | `CAP_DAC_OVERRIDE` | `security_check` read/write/execute override |
| 1 | `CAP_DAC_READ_SEARCH` | `security_check` read and directory search |
| 2 | `CAP_FOWNER` | `chmod`, `fchmod`, ACL set/delete on a foreign object |
| 3 | `CAP_CHOWN` | `chown`/`fchown` uid change and arbitrary group |
| 4 | `CAP_SETUID` | `setuid` family, token with different uid |
| 5 | `CAP_SETGID` | `setgid` family, `setgroups`, token with different gid |
| 6 | `CAP_CRED_ISSUE` | `token_create` |
| 7 | `CAP_DEVICE_CLAIM` | device claim, DMA buffer, device policy |
| 8 | `CAP_IPC_OWNER` | IPC ownership override (`ipc_cancel`) |
| 9 | `CAP_MOUNT` | `mount`, `umount`, `root_switch` |
| 10 | `CAP_KILL` | signalling another identity |
| 11 | `CAP_SYSLOG` | kernel ring read, probe control |
| 12 | `CAP_SYSTEM_SHUTDOWN` | shutdown/reboot |
| 13 | `CAP_SERVICE_CONTROL` | service start/stop/restart |
| 14 | `CAP_DRIVER_CONTROL` | driver lifecycle control |

A capability exists only with an enforcement point and a test.

Service control is split along the same bits: `init`'s `/services/svc`
endpoint requires `CAP_SERVICE_CONTROL` for `START`/`STOP`/`RESTART`,
`CAP_DRIVER_CONTROL` for `SPAWN_DRV`/`STOP_DRV`/`DRV_STATUS` and
`CAP_SYSTEM_SHUTDOWN` for `SVC_OP_POWER` (with the power policy of
section 6.11). Read-only operations (`LIST`, `STATUS`, `PING`,
`LIST_DRVS`; `LIST_BINDINGS`, `LIST_DRIVERS`, `PING` on `drvmgr`) need no
control capability, but the endpoint's DAC still applies. A denied
request returns `-EPERM` and writes an audit record; the check uses the
peer credential's effective set, never a uid. `docs/boot/service-authz.md`
has the full op-to-capability table.

### 8.4 DAC and ACLs

The one check is
`security_check(cred, object_security, want, mount_flags, is_dir)`:
write/attribute on an `MS_RDONLY` mount is `-EROFS`; execute on
`MS_NOEXEC` is `-EACCES`; attribute changes need ownership or
`CAP_FOWNER` (`-EPERM`); then the owner/group/other or ACL decision;
then the `CAP_DAC_OVERRIDE`/`CAP_DAC_READ_SEARCH` override; otherwise
`-EACCES`. Without an ACL exactly one class is selected from
`euid`/`egid`/supplementary groups. With an ACL the class is
`USER_OBJ` for the owner, else a named `USER`, else `GROUP_OBJ` and named
`GROUP` entries (each masked), else `OTHER`; a matched class never falls
back to `OTHER` and bits are never OR'ed across entries. `access(2)` uses
the real ids for the class choice and the effective set for overrides.
The kernel and userland compile the same source.

`object_security_t { owner_uid, owner_gid, mode, acl }` is carried by
every VFS inode, object-manager node and endpoint; the ACL is immutable
and copy-on-write. A mount record (`mount_sec_t`) supplies
`{uid, gid, file_mode, dir_mode, flags}` for filesystems without metadata.

| FS | owner | directory mode | file mode |
|----|-------|----------------|-----------|
| MUPIXFS (initrd, `/`) | mount record (boot: 0/0) | 0755 | 0755 |
| FAT32 (userfs) | mount data (default 0/0) | 0777 & ~`dmask` | (0777 & ~`fmask`), 0444 if the FAT read-only attribute is set |

FAT32 has no on-disk ownership; the `rootflags`/`usrflags` mount data
(`uid`, `gid`, `fmask`, `dmask`) or `fssrv --uid/--gid/--fmask/--dmask`
on a manual mount fill the mount record. The initrd is intrinsically
read-only.

### 8.5 Tokens and peer credentials

`token_create` (131) mints an object carrying a `cred_spec_t`;
`token_apply` (132) installs it. Handles can be duplicated, restricted and
transferred over IPC but never widened. `ipc_peer_cred` (133) returns the
kernel-certified sender snapshot of the last received message, so
user-space servers (fssrv, logd, init) authorize clients without trusting
a self-declared uid.

---

## 9. Process model

* **init** is the executable installed at `/init`. It runs as PID 1 in every
  profile. The default implementation supervises the services configured by
  `/services.conf`, starts the session as a child and monitors drivers
  launched on behalf of `drvmgr`. Restarting the shell leaves PID 1 running.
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
* **PIDs** start at 2 for dynamically allocated processes and threads.
  The allocator wraps after 2147483647 and skips occupied IDs. PID 1 is
  reserved for the first user process and adopts orphaned children.
  Each CPU has an internal idle context with ID 0. These contexts never
  appear in the process list and cannot be signalled.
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
| `/` | MUPIXFS | initrd, read-only; entry names may contain `/`, directories are synthesized read-only |
| `/disk` | FAT32 | only when a block device is present; the first FAT32 partition of an MBR/GPT disk, or the whole disk when it starts with a BPB |

The kernel mounts only the boot image and reserves `/.newroot` as a mount
point. `/disk` is a default profile choice in `services.conf`; `fssrv` and
libc implement that mount in userspace and can use another path such as
`/data`.

The kernel mount table is also reachable from userland (syscalls 135..137,
`CAP_MOUNT` required):

* `mount(source, target, fstype, flags, data)` with `fstype` `mupixfs`,
  `userfs` or `dev`. `MS_BIND` makes `source` a path; a bind mount inherits
  the source mount's `MS_*` flags and may only add `MS_RDONLY`,
  `MS_NOEXEC` or `MS_NOSUID` (never remove one). `userfs` `data` is
  `mount_userfs_data_t` (`ep_handle`, `volume_id`, `uid`, `gid`, `fmask`,
  `dmask`). A mount point may be absent.
* `umount(target, flags)`; `MNT_DETACH` unlinks immediately and keeps the
  mount alive through open files and process roots until the last
  reference.
* `root_switch(path)` makes the mount at `path` the new global root and
  re-roots the CALLER: its absolute paths resolve in the new tree and its
  cwd is kept only when it still resolves (else `/`). Other processes keep
  their old root/cwd reference and continue in the detached old tree.

Every process has its own namespace root reference; `fork` inherits it.
Path resolution starts at that root, so a detached tree stays usable by
the processes that were in it.

### 10.1.1 userfs protocol

A `userfs` mount is backed by a user-space filesystem server.  The kernel
provider (`kernel/fs/userfs.c`) and the server speak the wire format of
`libc/include/userfs.h`: one 4-word IPC call per request, carrying one
4 KiB shared-memory window as a capability.  The window starts with a
`ufs_req_t` header (operation, volume id, path offsets, open-file token,
offset, and a fixed credential snapshot) followed by the payload; the
server writes a `ufs_rep_t` header (`status`, payload length, stat/security
fields) and the reply payload back into the same window.  Request message
words are `[UFS_MSG_REQ, volume_id, 0, 0]`; reply words are
`[status, data_len, 0, 0]`.

Operations mirror the VFS provider interface: `UFS_GETSEC`, `UFS_LOOKUP`,
`UFS_CREATE`, `UFS_MKDIR`, `UFS_UNLINK`, `UFS_RMDIR`, `UFS_RENAME`,
`UFS_LINK`, `UFS_OPEN`, `UFS_READ`, `UFS_WRITE`, `UFS_READDIR`, `UFS_STAT`,
`UFS_SETATTR`, `UFS_ACL_GET`, `UFS_ACL_SET`, `UFS_ACL_DELETE`,
`UFS_RELEASE`, `UFS_POLL`, `UFS_CTL`.  Paths are relative to the mounted
volume root, at most `UFS_PATH_MAX` (256) bytes.  The server may answer
`-EXDEV` for a `UFS_RENAME` that crosses its own split volumes; the kernel
VFS answers `-EXDEV` before the call when the two directories are on
different mounts.

Server death: a call that gets no reply is withdrawn by the kernel after a
bounded wait; the mount then enters the EIO state.  Operations on existing
open handles return `-EIO`, node operations (and therefore new opens) return
`-ENODEV`, and the mount can still be unmounted.

### 10.1.2 /dev device nodes

The kernel mounts a `dev` provider at `/dev` before PID 1.  Its root is a
sticky directory (`01775`) owned by the boot identity with the terminal
class group (`tty`); the built-in nodes `null`, `zero`, `full`, `random`,
`urandom` and `console` are `0666` owned by `0:0`, use major 1 and cannot be
unregistered (`-EPERM`).

A service publishes a dynamic node with `dev_register(name, ep_fd, type,
sec)` (140) and removes it with `dev_unregister(name)` (141):

* `name` is 1..31 bytes of `[a-z0-9_-]`; an existing name is `-EEXIST`.
* `type` is `DEVFS_TYPE_CHR` (2) or `DEVFS_TYPE_BLK` (3), matching
  `MUPIX_S_IFCHR` / `MUPIX_S_IFBLK` in `stat`.
* `sec` is `mupix_dev_sec_t { uid, gid, mode }`; `mode` may use at most the
  `0777` bits (`-EINVAL` otherwise).  A `uid` other than the caller's
  effective uid, or a `gid` outside its effective and supplementary groups,
  needs `CAP_CHOWN` (`-EPERM`).
* Registration needs write+search on `/dev`; unregistration applies the
  sticky rule (node owner or `CAP_FOWNER`, `-EPERM`).
* Every node has a unique `st_ino` and `st_rdev` (`st_dev` is the mount id);
  built-ins use fixed minors under major 1, dynamic nodes get monotonic
  minors under major 2.

Operations on a dynamic node are forwarded to `ep_fd` with the wire format
of `libc/include/devfs.h`: one 4-word IPC call carrying a 4 KiB window with
a `devfs_req_t` (operation, flags, token, offset, command and the caller's
credential snapshot) and, on return, a `devfs_rep_t` (`status`, data length,
poll events, open token).  Request words are `[DEVFS_MSG_REQ, rdev, 0, 0]`;
reply words are `[status, data_len, 0, 0]`.  Operations are `OPEN`, `READ`,
`WRITE`, `CTL`, `POLL` and `CLOSE`; `open` is checked against the node's
owner/group/mode and the requested read/write access before the server is
called.  When the server endpoint dies, the node's operations return `-EIO`.

`/usr` is a read-only mount of the initrd system subtree (`MS_RDONLY |
MS_NOSUID`); any write or metadata change there fails with `-EROFS`.

### 10.2 Paths

* **Absolute** paths start at the root mount. **Relative** paths (no
  leading `/`) resolve against the caller's working directory, which
  starts at `/`: `open("data.txt")` from `/disk` names `/disk/data.txt`.
  The working directory is per process: `fork` copies it and `exec`
  keeps it; `chdir` changes it and `getcwd` reads it back canonically.
* Lexically normalized before the walk: repeated `/` and a trailing `/`
  collapse, `.` is skipped, `..` pops a component (never above `/`).
* Limits: a component is at most 255 bytes, the whole path is shorter than
  `VFS_PATH_MAX` (256 bytes, the shared ABI constant in `mount.h`; longer
  is `-ENAMETOOLONG`), and at most 32 components are accepted. The same
  256-byte limit applies at the syscall boundary (see 2.3) and to the path
  fields of query records.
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
    uint32_t type;   /* MUPIX_S_IFREG (0), MUPIX_S_IFDIR (1),
                        MUPIX_S_IFCHR (2) or MUPIX_S_IFBLK (3) */
    uint32_t size;   /* file size in bytes (0 for directories/devices) */
    uint32_t mode;   /* Unix permission bits */
    uint32_t nlink;  /* link count */
    uint32_t uid;    /* owner */
    uint32_t gid;    /* owning group */
    uint32_t rdev;   /* device id (chr/blk), 0 otherwise */
};
```

Layout on **all three** architectures (i386, amd64 and riscv64):

| Field | Offset | Size |
|-------|--------|------|
| `ino` | 0 | 4 |
| `type` | 4 | 4 |
| `size` | 8 | 4 |
| `mode` | 12 | 4 |
| `nlink` | 16 | 4 |
| `uid` | 20 | 4 |
| `gid` | 24 | 4 |
| `rdev` | 28 | 4 |
| **total** | | **32** (alignment 4) |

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

### 11.7 `struct termios` / `struct winsize` (terminal)

Defined in `libc/include/termios.h` for all three architectures (the Linux
asm-generic layout):

| Field | Offset | Size |
|-------|--------|------|
| `c_iflag` | 0 | 4 |
| `c_oflag` | 4 | 4 |
| `c_cflag` | 8 | 4 |
| `c_lflag` | 12 | 4 |
| `c_line` | 16 | 1 |
| `c_cc[NCCS]` | 17 | 32 |
| padding | 49 | 3 |
| `c_ispeed` | 52 | 4 |
| `c_ospeed` | 56 | 4 |
| **total** | | **60** (alignment 4) |

`NCCS` is 32 and the `c_cc` indexes are Linux's (`VINTR`=0, `VQUIT`=1,
`VERASE`=2, `VKILL`=3, `VEOF`=4, `VTIME`=5, `VMIN`=6, `VSWTC`=7, `VSTART`=8,
`VSTOP`=9, `VSUSP`=10, `VEOL`=11, `VREPRINT`=12, `VDISCARD`=13, `VWERASE`=14,
`VLNEXT`=15, `VEOL2`=16). The supported flag bits are exactly the ones the
terminal state machine implements:

* `c_iflag`: `IGNBRK BRKINT IGNPAR PARMRK INPCK ISTRIP INLCR IGNCR ICRNL
  IXON IXANY IXOFF IMAXBEL`
* `c_oflag`: `OPOST ONLCR OCRNL ONOCR ONLRET`
* `c_cflag`: `CSIZE` with `CS8` as the only accepted character size,
  `PARENB PARODD CSTOPB CREAD CLOCAL HUPCL`
* `c_lflag`: `ISIG ICANON ECHO ECHOE ECHOK ECHONL ECHOCTL ECHOKE IEXTEN
  NOFLSH TOSTOP`

Any other bit is rejected by `tcsetattr` with `EINVAL` (never silently
ignored) and never returned by `tcgetattr`. The baud bits are rejected in
`c_cflag`; speeds live only in `c_ispeed`/`c_ospeed` and have no physical
effect (the terminal is virtual). `struct winsize` is 8 bytes:
`{unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel;}`. Both structures
travel as the payload of the console control protocol (6.12); the default
size is 24x80.

### 11.8 Log record and protocol payloads

`log_hdr_t` (`libc/include/log.h`; also included by the kernel as
`kernel/klog.h`), 56 bytes, 8-byte aligned:

| Field | Offset | Size | Meaning |
|-------|--------|------|---------|
| `seq` | 0 | 8 | kernel/logd monotonic record number |
| `mono_ns` | 8 | 8 | monotonic timestamp |
| `pid` | 16 | 4 | sender pid (0 for kernel records) |
| `generation` | 20 | 4 | process generation (0 for kernel records) |
| `error` | 24 | 4 | 0 or `-errno` |
| `event_id` | 28 | 2 | 0 = none, else `LOG_EVENT_*` |
| `severity` | 30 | 1 | `LOG_SEV_*` |
| `component_len` | 31 | 1 | valid bytes in `component[]` |
| `msg_len` | 32 | 2 | message bytes following the header |
| `flags` | 34 | 2 | `LOG_F_*` |
| `reserved` | 36 | 4 | must be 0 |
| `component` | 40 | 16 | `component_len` valid bytes, zero padded |

The message follows immediately; the whole record is padded with zeroes to
`(56 + msg_len + 7) & ~7`. The fixed protocol payloads (all pinned with
`_Static_assert` in `log.h`):

| Struct | Size | Layout |
|--------|------|--------|
| `log_filter_t` | 48 | `since_ns`(0,8) `until_ns`(8,8) `pid`(16,4) `generation`(20,4) `event_id`(24,2) `min_severity`(26,1) `source`(27,1) `component_len`(28,1) `reserved[3]`(29) `component[16]`(32) |
| `log_query_req_t` | 64 | `size`(0,4) `index`(4,4) `max_records`(8,4) `max_bytes`(12,4) `filter`(16,48) |
| `log_query_resp_t` | 16 | `total`(0,4) `count`(4,4) `next_index`(8,4) `used_bytes`(12,4) |
| `log_stats_t` | 80 | `seq_last`(0,8) `records`(8,8) `bytes`(16,8) `dropped`(24,8) `writes`(32,8) `queries`(40,8) `storage_bytes`(48,8) `storage_dropped`(56,8) `capacity_records`(64,4) `capacity_bytes`(68,4) `degraded`(72,4) `reserved`(76,4) |
| `log_write_req_t` | 40 + msg | `size`(0,4) `msg_len`(4,4) `error`(8,4) `event_id`(12,2) `severity`(14,1) `component_len`(15,1) `flags`(16,2) `reserved`(18,2) `reserved2`(20,4) `component[16]`(24) `msg[]`(40) |

`source` is a `LOG_SRC_*` mask (kernel/user), and `flags` is a `LOG_F_*`
mask. Multi-byte fields are host-endian: the format fixes the layout, not
cross-endian transfer.

### 11.9 Query records (`sys_query`, 138)

Every record is fixed width, explicitly padded, 8-byte aligned and
pointer-free; `char[N]` fields are NUL-terminated and zero padded. All
offsets are bytes and identical on i386, amd64 and riscv64 (the 64-bit
fields are placed on 8-byte boundaries with explicit padding).

| Struct | Size | Layout |
|--------|------|--------|
| `query_list_hdr_t` | 16 | `total`(0,4) `index`(4,4) `count`(8,4) `reserved`(12,4) |
| `query_proc_basic_t` | 40 | `pid`(0,4) `ppid`(4,4) `pgid`(8,4) `sid`(12,4) `state`(16,4) `start_seq`(20,4) `comm[16]`(24) |
| `query_proc_cred_t` | 184 | `uid`(0,4) `euid`(4,4) `suid`(8,4) `gid`(12,4) `egid`(16,4) `sgid`(20,4) `ngroups`(24,4) `groups[32]`(28) `reserved`(156,4) `cap_permitted`(160,8) `cap_effective`(168,8) `cap_inheritable`(176,8) |
| `query_proc_vm_t` | 40 | `vm_bytes`(0,8) `rss_bytes`(8,8) `vma_count`(16,4) `reserved`(20,4) `brk`(24,8) `stack_base`(32,8) |
| `query_proc_handle_t` | 32 | `handle_id`(0,4) `granted_access`(4,4) `flags`(8,4) `type[16]`(12) `reserved`(28,4) |
| `query_thread_basic_t` | 40 | `tid`(0,4) `pid`(4,4) `state`(8,4) `priority`(12,4) `cpu`(16,4) `reserved`(20,4) `comm[16]`(24) |
| `query_endpoint_info_t` | 32 | `endpoint_id`(0,4) `owner_pid`(4,4) `mode`(8,4) `type[16]`(12) `reserved`(28,4) |
| `query_mount_info_t` | 344 | `id`(0,4) `flags`(4,4) `fstype[16]`(8) `source[64]`(24) `target[256]`(88) |
| `query_sys_mem_t` | 40 | `total_bytes`(0,8) `free_bytes`(8,8) `used_bytes`(16,8) `unmanaged_bytes`(24,8) `page_size`(32,8) |
| `query_sys_uptime_t` | 16 | `uptime_ns`(0,8) `boot_realtime_ns`(8,8) |

State values are the kernel `task_state_t`: 0 RUNNING, 1 READY, 2 BLOCKED,
3 ZOMBIE, 4 STOPPED. `PROC_HANDLES.flags` is `QUERY_HANDLE_FD_CLOEXEC`
(bit 0) and `QUERY_HANDLE_FD_NONBLOCK` (bit 1). `THREAD_BASIC.cpu` is the
0-based CPU index or `-1` when the thread is not on a CPU.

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

* Everything else, including: console output formats of `ps`, `mem`,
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
* The internal `PROT_NONE` encoding and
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
* The device capability calls 76..81 and their details: which devices are
  published under `/devices` (and with which names), the exact MMIO area
  constants, the port ranges recorded per device, the DMA capability rule
  and the physical-address return encoding of `dma_phys`.
* The service registry protocol, naming policy and bootstrap convention
  (6.11). The block, filesystem and network interfaces in 6.7–6.9 are
  versioned userspace protocols.
* The process-server protocol (6.10), the `/services/proc` name, and the
  `kill` syscall 83: the operation set and the `128 + sig` exit status of a
  killed process. The `query` (138) records (11.9) and classes are
  append-only ABI but individual fields may gain meaning in a minor
  release (for example `PROC_BASIC.sid`, filled by task 04).
* The S2/S3 signal surface: `sigaction`/`sigprocmask`/`sigreturn`
  (110..112), `setpgid`/`getpgid` (113/114), the accepted `SA_*` flags, the
  signal-frame details and the wait-status encoding. Task 04 completes the
  POSIX surface and may extend them.
* The terminal surface: the supported `termios` flag set, the console
  control protocol (6.12), the `ioctl` subset and libtty's screen-model
  details. The wire structures (11.7) are append-only.
* The log surface: `log_hdr_t` and the `LOG_*` payloads (6.13, 11.8), the
  event-ID table, the ring capacities and the storage/rotation policy.
* The probe interface: syscall 109 and the probe ids (debug profile only).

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
      build/i386/userlibc/libc/src/crt0.o build/i386/userlibc/libc/src/string.o \
      build/i386/userlibc/libc/src/stdlib.o build/i386/userlibc/libc/src/stack_chk.o \
      build/i386/userlibc/libc/src/syscall.o build/i386/userlibc/libc/src/errno.o \
      build/i386/userlibc/libc/src/stdio.o \
      build/i386/userlibc/libc/src/unistd.o build/i386/sdk-examples/hello.o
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
| amd64 register mapping | `arch/amd64/kernel/syscall.c` |
| i386 register mapping | `arch/i386/kernel/syscall.c` |
| riscv64 register mapping | `arch/riscv64/kernel/trap.c` |
| handle encoding, access bits | `kernel/include/kernel/object.h`, `kernel/object/object.c` |
| fd layer | `kernel/include/kernel/fd.h`, `kernel/fs/fd.c` |
| IPC | `kernel/include/kernel/ipc.h`, `kernel/ipc/ipc.c` |
| block server protocol | `libc/include/block_ipc.h`, `user/blksrv/`, `user/blktest/` |
| filesystem server protocol | `libc/include/fs_ipc.h`, `libc/include/fsclient.h`, `user/fssrv/`, `user/fstest/` |
| block client library | `libc/include/blockclient.h`, `libc/src/blockclient.c` |
| userspace discovery | `libc/include/registry_ipc.h`, `libc/src/registry.c`, `user/init/registry.c`, `user/init/init.c` |
| pipes | `kernel/include/kernel/pipe.h`, `kernel/ipc/pipe.c` |
| shared memory | `kernel/include/kernel/shmem.h`, `kernel/mm/shmem.c` |
| device objects, MMIO and port I/O | `kernel/include/kernel/device.h`, `kernel/device/device.c` |
| display object, syscalls 55..58 | `kernel/include/kernel/display.h`, `kernel/display/display.c` |
| display server and protocol | `user/dispsrv/`, `user/displib/` |
| VMAs, brk/mmap | `kernel/include/kernel/vma.h`, `kernel/mm/vma.c`, `kernel/include/kernel/user_vm.h`, `kernel/mm/user_vm.c` |
| VFS, paths, permissions | `kernel/include/kernel/vfs.h`, `kernel/fs/vfs.c` |
| credentials, PIDs, process state | `kernel/include/kernel/sched.h`, `kernel/mm/sched.c` |
| credentials, capabilities, tokens | `libc/include/cred.h`, `kernel/security/cred.c`, `kernel/security/token.c` |
| object security, ACLs, access check | `libc/include/security.h`, `libc/src/security.c` |
| service and device policy | `profiles/services.policy`, `profiles/devices.policy`, `user/init/policy.c`, `user/init/init.c` |
| futexes, timed waits, CLEARTID wake | `kernel/include/kernel/futex.h`, `kernel/ipc/futex.c` |
| timekeeping, syscalls 65..69 | `kernel/include/kernel/time.h`, `kernel/time/timekeeper.c`, `kernel/time/time_math.c` |
| clone flags, process/thread split | `kernel/include/kernel/process.h`, `kernel/process/process.c` |
| public headers | `libc/include/*.h` |
| FS ownership policy | `kernel/fs/mupixfs.c`, `kernel/fs/userfs.c`, `user/fssrv/`, `libs/libfat32/` |
| mounts | `kernel/main.c`, `kernel/fs/vfs.c`, `libc/include/mount.h` |
| boot arguments | `kernel/boot/bootargs.c`, `kernel/include/kernel/bootargs.h`, `user/init/rootmount.c` |
| shutdown coordinator | `user/init/shutdown.c`, `libc/include/svc_ipc.h`, `user/powerctl/powerctl.c` |
| platform flags | `arch/i386/make.config`, `arch/riscv64/make.config` |
| network stack (Ethernet/ARP/IPv4/ICMP/UDP/TCP/DNS) | `libs/libnet/net.h`, `libs/libnet/*.c` |
| network server protocol | `libc/include/net_ipc.h`, `libc/include/netclient.h`, `user/netsrv/`, `user/nettest/` |
| network client library | `libc/include/netclient.h`, `libc/src/netclient.c` |
| terminal ABI and screen model | `libc/include/termios.h`, `libs/libtty/include/tty.h`, `libs/libtty/src/` |
| console control protocol | `libc/include/console.h`, `libc/src/console.c`, `libs/libconsole/`, `user/consrv/`, `user/dispsrv/` |
| log record and protocol | `libc/include/log.h`, `libs/liblog/`, `user/logd/` |
| kernel log ring, `SYS_DMESG` | `kernel/include/kernel/klog.h`, `kernel/utility/klog.c`, `kernel/syscall/system.c` |
| signal core and user frames | `kernel/include/kernel/signal.h`, `arch/*/include/arch/signal.h`, `libc/src/sigreturn_*.S` |
| probe points | `kernel/include/kernel/probe.h`, `kernel/debug/probe.c`, `libc/include/probe.h` |
