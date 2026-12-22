// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_SYSCALL_H
#define KERNEL_SYSCALL_H

#include <stddef.h>
#include <stdint.h>

/**
 * Generic syscall layer.
 *
 * The numbers and the user-visible ABI are fixed: a syscall number selects
 * a handler and up to six machine-word arguments are passed positionally.
 * Each architecture only translates its trap frame into this convention:
 *
 *   i386   : number in eax, args in ebx/ecx/edx/esi/edi/ebp, result in eax
 *   riscv64: number in a7,  args in a0..a5,                 result in a0
 *
 * Nothing below the arch glue knows about registers or trap frames.
 */

/*
 * Syscall numbers.  These are ABI: do not renumber an entry, only append.
 * 0 is reserved as the invalid number.
 */
#define SYS_INVALID  0
#define SYS_PRINT    1
#define SYS_CLEAR    2
#define SYS_YIELD    3
#define SYS_FORK     4
#define SYS_EXIT     5
#define SYS_EXECVE   6
#define SYS_GETPID   7
#define SYS_SLEEP    8
#define SYS_REBOOT   9
#define SYS_WAIT     10
#define SYS_READ     11
#define SYS_DMESG    12
#define SYS_OPEN     13
#define SYS_READFD   14
#define SYS_WRITEFD  15
#define SYS_CLOSEFD  16
/* 17 (ps) and 18 (meminfo) retired in ABI 0.24: use SYS_QUERY. Do not reuse. */
#define SYS_READDIR  19
#define SYS_STAT     20
#define SYS_UNLINK   21
#define SYS_MKDIR    22
#define SYS_GETUID   23
#define SYS_GETGID   24
#define SYS_SETUID   25
#define SYS_SETGID   26
#define SYS_SHUTDOWN 27
/*
 * IPC (kernel/ipc/ipc.c).  All six argument registers are part of the
 * ABI, so a six-argument call (send, call) uses ebp on i386:
 *   eax=29, ebx=endpoint fd, ecx/edx/esi/edi = m0..m3, ebp=cap
 *   eax=30, ebx=endpoint fd, ecx=user buffer, edx=user int* cap_out
 *   eax=31, ebx=endpoint fd, ecx/edx/esi/edi = m0..m3, ebp=out buffer
 *   eax=32, ebx/ecx/edx/esi = reply words
 * On riscv64: a7=number, a0=fd, a1..a4 = words, a5 = cap/out (send/call);
 * recv: a0=fd, a1=buffer, a2=cap_out; reply: a0..a3 = words.
 */
#define SYS_ENDPOINT_CREATE 28
#define SYS_SEND            29
#define SYS_RECV            30
#define SYS_CALL            31
#define SYS_REPLY           32
/*
 * IPC-3 (kernel/mm/shmem.c, kernel/object/object.c):
 *   33 shm_create(size)           -> handle
 *   34 shm_map(fd, vaddr, flags)   -> 0/-1
 *   35 shm_unmap(vaddr)           -> 0/-1
 *   36 restrict(fd, mask)         -> new handle
 */
#define SYS_SHM_CREATE      33
#define SYS_SHM_MAP         34
#define SYS_SHM_UNMAP       35
#define SYS_RESTRICT        36
/*
 * 37 getrandom(buf, len) -> number of bytes written or -1.
 * len is capped at 4096; len == 0 returns 0.  buf must be a writable user
 * range for the whole (capped) length.
 */
#define SYS_GETRANDOM       37
/*
 * 38 brk(addr)                       -> new break (addr == 0 queries)
 * 39 mmap(addr, len, prot, flags, fd, offset) -> address or -errno
 * 40 munmap(addr, len)               -> 0 or -errno
 * 41 mprotect(addr, len, prot)       -> 0 or -errno
 *
 * Anonymous private mappings only; see sdk/ABI.md section 7.
 */
#define SYS_BRK             38
#define SYS_MMAP            39
#define SYS_MUNMAP          40
#define SYS_MPROTECT        41
/*
 * POSIX descriptor/IO surface (task A1, kernel/fs/fd.c):
 *   42 lseek(fd, offset, whence)        -> new offset or -errno
 *   43 fstat(fd, struct mupix_stat *)   -> 0 or -errno
 *   44 dup(fd)                         -> new fd or -errno
 *   45 dup2(oldfd, newfd)               -> new fd or -errno
 *   46 dup3(oldfd, newfd, flags)        -> new fd or -errno
 *   47 pipe2(int fds[2], flags)         -> 0 or -errno
 *   48 getdents64(fd, buf, len)         -> bytes or -errno
 *   49 fcntl(fd, cmd, arg)              -> depends on cmd or -errno
 *
 * All use at most three arguments.  Descriptors are small non-negative
 * integers indexing the per-process fd table (see sdk/ABI.md section 5).
 */
#define SYS_LSEEK           42
#define SYS_FSTAT           43
#define SYS_DUP             44
#define SYS_DUP2            45
#define SYS_DUP3            46
#define SYS_PIPE2           47
#define SYS_GETDENTS64      48
#define SYS_FCNTL           49
/*
 * Working directory (task A2, kernel/fs/vfs.c + kernel/fs/fd.c):
 *   50 chdir(path)          -> 0 or -errno
 *   51 getcwd(buf, size)    -> 0 or -errno (-ERANGE when size is too small)
 *   52 fchdir(fd)           -> -ENOTSUP (the VFS has no path per inode)
 *
 * Relative paths passed to open/stat/unlink/mkdir resolve against the
 * caller's working directory; path arguments are at most 255 bytes at
 * this boundary, like the other path syscalls.
 */
#define SYS_CHDIR           50
#define SYS_GETCWD          51
#define SYS_FCHDIR          52
/*
 * musl port support (task C1):
 *   53 openat(dirfd, path, flags, mode) -> fd or -errno
 *   54 uname(struct mupix_utsname *)    -> 0 or -errno
 *
 * openat accepts AT_FDCWD (-100) only: the path resolves against the
 * caller's working directory exactly like open().  Any other dirfd is
 * -EBADF (the VFS keeps no path per inode, see fchdir).  The mode argument
 * is ignored (FAT32 has no permission bits), and flags are the MUPIX O_*
 * bits of open().
 *
 * uname fills the six 65-byte fields of kernel/utsname.h.
 */
#define SYS_OPENAT          53
#define SYS_UNAME           54
/*
 * Display object (task D3, kernel/display/display.c):
 *   55 display_info(fd, struct mupix_display_info *)  -> 0 or -errno
 *   56 display_map(fd, vaddr, writable)                -> 0 or -errno
 *   57 display_flush(fd, x, y, w, h)                   -> 0 or -errno
 *   58 display_read_input(fd, buf, len)                -> 1 (one byte) or -errno
 *
 * The fd is a display capability (READ|WRITE).  display_map maps the
 * framebuffer frames as a shared-memory VMA at a page-aligned, free user
 * address; the first mapping detaches the kernel font console.  flush
 * clamps the rectangle and pushes it to a virtual display.  read_input is
 * the blocking console read path through the capability.
 */
#define SYS_DISPLAY_INFO       55
#define SYS_DISPLAY_MAP        56
#define SYS_DISPLAY_FLUSH      57
#define SYS_DISPLAY_READ_INPUT 58
/*
 * Threads (kernel/process/process.c, kernel/mm/sched.c):
 *   59 clone(flags, stack, ptid, ctid, tls) -> child tid (parent) / 0 (child)
 *   60 gettid()                              -> caller's thread id
 *   61 exit_group(status)                   -> terminates the process
 *
 * clone with CLONE_THREAD joins the caller's process (same address space,
 * same descriptor table); without it, it is fork-like and returns a new
 * process.  @stack is the child's user stack (0 = inherit).  See
 * kernel/process.h for the flag subset.
 */
#define SYS_CLONE      59
#define SYS_GETTID     60
#define SYS_EXIT_GROUP 61
/*
 * 62 getcpu() -> the index of the CPU executing the caller.  Diagnostic
 * only: it exists so userland (the thread test) can observe SMP placement.
 */
#define SYS_GETCPU     62
/*
 * Futexes and tid words (kernel/ipc/futex.c, kernel/include/kernel/futex.h):
 *   63 futex(uaddr, op, val, timeout, uaddr2, val3)
 *        -> 0/-ETIMEDOUT (WAIT), count (WAKE), or -errno
 *   64 set_tid_address(int *tidptr) -> caller's tid
 *
 * futex is the kernel half of user-space locks (musl pthreads, hand-written
 * mutexes).  The timeout argument is a struct futex_timespec pointer: two
 * int64 fields, sec then nsec, relative for FUTEX_WAIT and absolute (on the
 * monotonic tick clock) for FUTEX_WAIT_BITSET.  set_tid_address records the
 * word to clear and wake at thread exit, exactly like CLONE_CHILD_CLEARTID.
 */
#define SYS_FUTEX          63
#define SYS_SET_TID_ADDRESS 64
/*
 * POSIX time (kernel/time/timekeeper.c, kernel/include/kernel/time.h):
 *   65 clock_gettime(clockid, struct mupix_timespec *tp)      -> 0 or -errno
 *   66 clock_getres(clockid, struct mupix_timespec *tp)       -> 0 or -errno
 *   67 gettimeofday(struct mupix_timeval *tv, void *tz)       -> 0 or -errno
 *   68 nanosleep(const struct mupix_timespec *req,
 *              struct mupix_timespec *rem)                    -> 0 or -errno
 *   69 clock_nanosleep(clockid, flags,
 *                    const struct mupix_timespec *req,
 *                    struct mupix_timespec *rem)              -> 0 or -errno
 *
 * struct mupix_timespec { int64_t sec; int64_t nsec; } and struct
 * mupix_timeval { int64_t sec; int64_t usec; } are 16 bytes on BOTH arches
 * (the LP64 Linux layout, like the futex timeout).  Clock ids:
 * CLOCK_REALTIME 0, CLOCK_MONOTONIC 1, CLOCK_MONOTONIC_RAW 4,
 * CLOCK_BOOTTIME 7; any other id is -EINVAL.  TIMER_ABSTIME (1) makes
 * clock_nanosleep's request an absolute time on its clock.  See sdk/ABI.md.
 */
#define SYS_CLOCK_GETTIME   65
#define SYS_CLOCK_GETRES    66
#define SYS_GETTIMEOFDAY    67
#define SYS_NANOSLEEP       68
#define SYS_CLOCK_NANOSLEEP 69
/*
 * 70..75: Retired in MUPIX 0.9-D (formerly temporary kernel network syscalls
 * net_resolve/net_ping/net_connect/net_send/net_recv/net_disconnect).
 * Networking now runs exclusively in userspace over IPC v2.
 * Numbers 70..75 remain unbound (-ENOSYS) and must never be reused.
 */

/*
 * Device capabilities (kernel/device/device.c, syscalls 76..81):
 *   76 mmio_map(dev_fd, vaddr)              -> 0 or -errno
 *   77 io_in(dev_fd, port, width)           -> value or -errno
 *   78 io_out(dev_fd, port, value, width)   -> 0 or -errno
 *   79 dma_create(size)                    -> fd or -errno
 *   80 dma_phys(dma_fd)                     -> physical address or -errno
 *   81 device_open(name, access)            -> fd or -errno
 *
 * A device capability is a handle to a /devices/<name> object; the window
 * operations consume it.  mmio_map maps the device's register window into
 * the user/device MMIO area (device.h, ABI.md 7.3) as a user-accessible,
 * uncached VMA.  io_in/io_out are the x86 port accessors, range-checked
 * against the window the device recorded (riscv64: -ENODEV).  dma_create
 * allocates a physical-address-queryable shm buffer (CAP_DEVICE_CLAIM); the
 * device-scoped form needs a claimed device.  dma_phys returns its first
 * frame and refuses plain shm objects.  device_open resolves a name below
 * /devices with the caller's credential and the node's DAC, so a process
 * without access gets -EACCES.  Claiming a device (98) needs
 * CAP_DEVICE_CLAIM (-EPERM) and W on the node (-EACCES).  io_out uses four
 * arguments (a0..a3).
 */
#define SYS_MMIO_MAP    76
#define SYS_IO_IN       77
#define SYS_IO_OUT      78
#define SYS_DMA_CREATE  79
#define SYS_DMA_PHYS    80
#define SYS_DEVICE_OPEN 81

/*
 * Process control and introspection (kernel/mm/sched.c).  These are the
 * kernel primitives behind the ring-3 process server (user/procsrv);
 * fork/exec/wait/clone stay kernel primitives of their own.
 *
 *   83 kill(pid, sig) -> 0 or -errno
 *        sig 0 checks existence and permission only.  Any signal 1..31 is
 *        accepted: its disposition decides terminate/ignore/stop/continue,
 *        a caught signal stays pending until S2's delivery path, and
 *        SIGKILL/SIGSTOP cannot be caught or blocked.  A signal death keeps
 *        the waitable status 128+sig (low seven bits = signal).  The
 *        caller needs CAP_KILL, or its real/effective uid must match the
 *        target's real or saved set-user-ID (POSIX kill rule; Auth-A
 *        A7-06).  pid > 0 names a process or thread, -1 every process,
 *        < -1 the process group -pid; pid 0 is reserved until 04.  pid 1
 *        and init are always -EPERM.
 * Number 82 is reserved.  84 (proc_list) retired in ABI 0.24: process
 * information is SYS_QUERY (138) with PROC_BASIC / THREAD_BASIC now.
 */
#define SYS_KILL        83

/* 85..87 retired in ABI 0.20. Do not reuse. */

/*
 * Thread-local storage descriptors (i386, arch/i386/kernel/tls.c):
 *   88 set_thread_area(struct user_desc *u_info)  -> 0 or -errno
 *   89 get_thread_area(struct user_desc *u_info)  -> 0 or -errno
 *
 * The descriptor layout is kernel/tls.h (Linux's asm/ldt.h, 16 bytes).
 * set_thread_area installs a TLS entry in the caller's per-process LDT;
 * entry_number == -1 allocates the first free one and the chosen number
 * is written back.  riscv64 has no LDT and returns -ENOSYS.
 */
#define SYS_SET_THREAD_AREA 88
#define SYS_GET_THREAD_AREA 89

/* Query the byte size of a shm or DMA buffer capability fd (kernel/mm/shmem.c). */
#define SYS_SHM_SIZE        90

/*
 * IPC v2 (MUPIX 0.7-A, kernel/ipc/ipc.c, kernel/include/kernel/ipc.h):
 *   91 ipc_send_v2(ep_fd, const mupix_ipc_msg_t *msg) -> 0 or -errno
 *   92 ipc_recv_v2(ep_fd, mupix_ipc_msg_t *msg)       -> 0 or -errno
 *   93 ipc_call_v2(ep_fd, mupix_ipc_msg_t *msg)       -> 0 or -errno
 *   94 ipc_reply_v2(const mupix_ipc_msg_t *msg)       -> 0 or -errno
 *   95 ipc_cancel(uint32_t tid)                       -> 0 or -errno
 *
 * All message envelopes are 64-byte fixed-width structs (version = 2)
 * carrying four 64-bit words, an optional capability fd with rights subset
 * enforcement, and an optional monotonic deadline.
 */
#define SYS_IPC_SEND_V2     91
#define SYS_IPC_RECV_V2     92
#define SYS_IPC_CALL_V2     93
#define SYS_IPC_REPLY_V2    94
#define SYS_IPC_CANCEL      95

/*
 * Non-blocking / targeted child reaping (kernel/mm/sched.c):
 *   96 waitpid(pid, int *status, options) -> reaped pid, 0 (WNOHANG), or -errno
 *
 * @pid == -1 (or 0) matches any child; @pid > 0 matches one child pid.
 * @options supports WAIT_WNOHANG (1), WAIT_WUNTRACED (2) and
 * WAIT_WCONTINUED (4); stop/continue statuses are (sig << 8) | 0x7f and
 * 0xffff.
 */
#define SYS_WAITPID         96

/*
 * Dynamic Device Manager (MUPIX 0.7-C, kernel/device/device.c):
 *   97 device_list(mupix_device_info_t *buf, uint32_t max, uint64_t *seq_out)
 *        -> count or -errno
 *   98 device_claim(dev_id, expected_gen, access, uint32_t *owner_gen_out)
 *        -> claimed capability fd or -errno (-EBUSY, -ENODEV, -EACCES)
 *   99 device_release(dev_fd)
 *        -> 0 or -errno (revokes claim + unmaps device MMIO VMAs)
 *  100 device_poll_event(uint64_t *after_seq_inout, mupix_device_event_t *out)
 *        -> 0 (event), -EAGAIN (none), -ERANGE (overflow -> resync via list)
 */
#define SYS_DEVICE_LIST        97
#define SYS_DEVICE_CLAIM       98
#define SYS_DEVICE_RELEASE     99
#define SYS_DEVICE_POLL_EVENT  100

/*
 * Driver SDK hardware resource syscalls (MUPIX 0.7-E, kernel/device/device.c):
 *  101 device_irq_wait(dev_fd, timeout_ms, uint32_t *count_out) -> 0 / -errno
 *  102 device_irq_ack(dev_fd)                                   -> 0 / -errno
 *  103 device_dma_alloc(dev_fd, size, flags)                    -> dma_fd / -errno
 *  104 device_dma_quiesce(dev_fd)                               -> 0 / -errno
 *  105 device_mmio_unmap(dev_fd, vaddr)                         -> 0 / -errno
 *  106 device_info(dev_fd, mupix_device_info_t *out)            -> 0 / -errno
 */
#define SYS_DEVICE_IRQ_WAIT    101
#define SYS_DEVICE_IRQ_ACK     102
#define SYS_DEVICE_DMA_ALLOC   103
#define SYS_DEVICE_DMA_QUIESCE 104
#define SYS_DEVICE_MMIO_UNMAP  105
#define SYS_DEVICE_INFO        106

/*
 * Unified Input Event stream (MUPIX 0.7-G, kernel/input/input.c):
 *  107 input_read(mupix_input_event_t *buf, uint32_t max, uint32_t timeout_ms)
 *        -> count (>= 1) or -errno (-EAGAIN, -ETIMEDOUT, -EINVAL, -EFAULT)
 */
#define SYS_INPUT_READ         107

/*
 * Scoped PCI configuration read (MUPIX 0.9-D, kernel/device/device.c):
 *  108 device_pci_read(dev_fd, offset, width, uint32_t *val_out) -> 0 / -errno
 *
 * Reads 1, 2, or 4 aligned bytes strictly within [0..255] of the named PCI
 * device's own BDF.  Never exposes arbitrary PCI bus/slot/func access.
 * This is read-only inspection: a device namespace handle with READ access
 * is enough, no exclusive claim is required (MMIO/port/IRQ still are).
 */
#define SYS_DEVICE_PCI_READ    108

/*
 * Probe points (MUPIX debug profile, kernel/debug/probe.c):
 *  109 probe(op, arg1, arg2, arg3) -> count / 0 / -errno
 *
 *   op = PROBE_OP_LIST  (0): arg1 = mupix_probe_info_t *buf,
 *                           arg2 = byte capacity.  Returns the number of
 *                           records copied (0 if none fit, -ERANGE when
 *                           the capacity is smaller than one record).
 *   op = PROBE_OP_SET   (1): arg1 = probe id, arg2 = 0/1.
 *   op = PROBE_OP_READ  (2): arg1 = mupix_probe_event_t *buf,
 *                           arg2 = byte capacity.  Drains events and
 *                           returns the number copied.
 *   op = PROBE_OP_CLEAR (3): resets counters and the event ring.
 *
 * Requires CAP_SYSLOG (Auth-A A7-09).
 * Returns -ENOSYS in a kernel built without CONFIG_PROBES.
 */
#define SYS_PROBE             109

/*
 * Signals (MUPIX S2, kernel/syscall/signal.c + kernel/mm/sched.c):
 *  110 sigaction(sig, const struct mupix_sigaction *act,
 *                 struct mupix_sigaction *oldact)   -> 0 or -errno
 *  111 sigprocmask(how, const sigset_t *set, sigset_t *oldset)
 *                                                    -> 0 or -errno
 *  112 sigreturn(uintptr_t frame)                     -> restores the context
 *
 * sigaction accepts only SA_NODEFER and SA_RESETHAND; SIGKILL/SIGSTOP are
 * refused with -EINVAL.  how is SIG_BLOCK(0)/SIG_UNBLOCK(1)/SIG_SETMASK(2)
 * and SIGKILL/SIGSTOP are silently removed from every mask.
 *
 * sigreturn is called by the libc trampoline with the pointer to its own
 * stack frame; a frame that is unreadable or corrupt is answered with
 * -EFAULT and the process is killed with SIGSEGV.  The user ABI structs
 * are in kernel/signal.h (struct mupix_sigaction, sigset_t = 64 bits).
 */
#define SYS_SIGACTION         110
#define SYS_SIGPROCMASK       111
#define SYS_SIGRETURN         112

/*
 * Process groups (S3, kernel/mm/sched.c + kernel/syscall/process.c):
 *  113 setpgid(pid, pgid) -> 0 or -errno
 *  114 getpgid(pid)       -> process group id or -errno
 *
 * pid 0 names the caller and pgid 0 means "the target's own pid", so
 * setpgid(0, 0) puts the caller in a new group.  A process may only
 * change its own group or that of a direct child.  Sessions do not exist
 * yet (04): every process is in the same implicit session, so a pgid is
 * accepted when it already names a process group (or is the target's own
 * new group).  The terminal's foreground group is built on these calls;
 * the tty side is the console control protocol (see <console.h>).
 */
#define SYS_SETPGID           113
#define SYS_GETPGID           114

/*
 * Identity, attribute and ACL surface (Auth-A A8, kernel/syscall/process.c
 * and kernel/syscall/filesystem.c):
 *
 *  115 geteuid()                                  -> effective user id
 *  116 getegid()                                  -> effective group id
 *  117 getgroups(size, gid_t *list)                -> count / -errno
 *  118 seteuid(uid)                               -> 0 / -errno
 *  119 setegid(gid)                               -> 0 / -errno
 *  120 setgroups(size, const gid_t *list)          -> 0 / -errno
 *  121 getcred(cred_info_t *out)                   -> 0 / -errno
 *  122 chmod(path, mode)                           -> 0 / -errno
 *  123 fchmod(fd, mode)                            -> 0 / -errno
 *  124 chown(path, uid, gid)                       -> 0 / -errno
 *  125 fchown(fd, uid, gid)                        -> 0 / -errno
 *  126 acl_get(path, acl_info_t *out)              -> 0 / -errno
 *  127 acl_set(path, const acl_info_t *acl)        -> 0 / -errno
 *  128 acl_delete(path)                           -> 0 / -errno
 *  129 cap_drop(permitted, effective, inheritable) -> 0 / -errno
 *  130 cap_set_inheritable(mask)                  -> 0 / -errno
 *
 * Syscalls 23/24/25/26 stay getuid/getgid/setuid/setgid (real ids for the
 * getters, the POSIX setuid() transition for the setters).  A uid or gid
 * argument of (uid_t)-1 means "leave unchanged" for chown/fchown, like
 * POSIX.  The ACL structs are in libc/include/security.h, cred_info_t in
 * libc/include/cred.h.
 */
#define SYS_GETEUID            115
#define SYS_GETEGID            116
#define SYS_GETGROUPS          117
#define SYS_SETEUID            118
#define SYS_SETEGID            119
#define SYS_SETGROUPS          120
#define SYS_GETCRED            121
#define SYS_CHMOD              122
#define SYS_FCHMOD             123
#define SYS_CHOWN              124
#define SYS_FCHOWN             125
#define SYS_ACL_GET            126
#define SYS_ACL_SET            127
#define SYS_ACL_DELETE         128
#define SYS_CAP_DROP           129
#define SYS_CAP_SET_INHERITABLE 130

/*
 * Credential tokens, IPC peer credentials and device policy (Auth-A A9/A10,
 * kernel/security/token.c, kernel/ipc/ipc.c, kernel/device/device.c):
 *
 *  131 token_create(const cred_spec_t *spec, unsigned flags, uint64_t expires_ns)
 *        -> token fd or -errno
 *        Needs CAP_CRED_ISSUE; spec.permitted must be a subset of the
 *        issuer's permitted set, and changing uid/gid fields needs
 *        CAP_SETUID/CAP_SETGID.  flags: TOKEN_ONE_SHOT.  expires_ns is an
 *        absolute CLOCK_MONOTONIC nanosecond deadline (0 = none).  On i386
 *        the 64-bit deadline arrives as two words (a2 = low, a3 = high);
 *        on the 64-bit architectures a2 is the whole value.
 *  132 token_apply(token_fd)                  -> 0 or -errno
 *        Replaces the calling process's credential (all threads) with the
 *        token's.  Needs TOKEN_ACCESS_APPLY on the handle; a consumed
 *        ONE_SHOT or an expired token is -EACCES.
 *  133 ipc_peer_cred(const mupix_ipc_msg_t *msg, cred_info_t *out)
 *        -> 0 or -errno
 *        The kernel-certified sender snapshot of the message this thread
 *        last received (it never changes, even if the sender later
 *        setuid's).  -ENOENT when there is no such message.
 *  134 device_set_security(const char *match, uid_t uid, gid_t gid, uint32_t mode)
 *        -> 0 or -errno
 *        Applies /etc/mupix/devices.policy: @match is a /devices node name,
 *        a device kind name ("block", "net", ...) or "*".  Needs
 *        CAP_DEVICE_CLAIM.  This is the init device policy hook.
 */
#define SYS_TOKEN_CREATE        131
#define SYS_TOKEN_APPLY         132
#define SYS_IPC_PEER_CRED       133
#define SYS_DEVICE_SET_SECURITY 134

/*
 * Mount namespace (task 02 V4, kernel/syscall/mount.c):
 *
 *  135 mount(const char *source, const char *target, const char *fstype,
 *            unsigned long flags, const void *data)   -> 0 or -errno
 *  136 umount(const char *target, int flags)           -> 0 or -errno
 *  137 root_switch(const char *new_root)                -> 0 or -errno
 *
 * All three require CAP_MOUNT (bit 9) in the effective set; without it
 * they return -EPERM.  fstype is "mupixfs", "userfs" or "dev"; MS_BIND
 * makes source a path instead.  data is the mount_userfs_data_t of
 * <mount.h> for userfs (the endpoint handle plus volume id and uid/gid/
 * fmask/dmask), NULL otherwise.  umount flags: MNT_DETACH detaches now and
 * frees at the last reference.  root_switch re-roots the CALLER at a
 * mount point and leaves other processes in the old tree.
 */
#define SYS_MOUNT      135
#define SYS_UMOUNT     136
#define SYS_ROOT_SWITCH 137

/*
 * Information classes (task 02 V6, kernel/syscall/query.c):
 *  138 sys_query(int32_t target, unsigned int class, void *buf, size_t len)
 *        -> bytes written or a negative errno
 *
 * The libc wrapper returns the kernel value unchanged (it does NOT set
 * errno; callers test for < 0).  Records and classes are in <query.h>.
 * MOUNT_LIST (7) is implemented now; the remaining classes are added by
 * the sys_query step.
 */
#define SYS_QUERY      138

/*
 * Kernel VFS rename (task 02 V5):
 *  139 rename(const char *oldpath, const char *newpath) -> 0 or -errno
 *
 * Unlike the libc rename() (which speaks the userspace FS server protocol),
 * this is the VFS path operation: it crosses providers, applies the mount
 * flags and returns EXDEV across mounts.
 */
#define SYS_RENAME     139

/*
 * /dev device node registration (task 02 V7, kernel/syscall/dev.c):
 *  140 dev_register(const char *name, int ep_handle, unsigned int type,
 *                   const mupix_dev_sec_t *sec)   -> 0 or -errno
 *  141 dev_unregister(const char *name)             -> 0 or -errno
 *
 * @type is DEVFS_TYPE_CHR or DEVFS_TYPE_BLK; @sec is the mupix_dev_sec_t
 * of <devfs.h> (owner uid/gid, permission bits at most 0777).  The node is
 * served by @ep_handle: open/read/write/ctl/poll/close are forwarded to it.
 * Registration needs write+search on /dev; a uid other than the caller's
 * effective uid or a gid outside its groups needs CAP_CHOWN.  Removal
 * needs the node owner or CAP_FOWNER; built-in nodes are -EPERM.
 */
#define SYS_DEV_REGISTER   140
#define SYS_DEV_UNREGISTER 141

/* openat(2) dirfd: resolve against the working directory. */
#define AT_FDCWD (-100)

/** Syscall handler: six machine-word arguments, machine-word result. */
typedef intptr_t (*syscall_fn_t)(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5);

/**
 * syscall_dispatch - Run syscall @number with @args
 *
 * Validates @number against the table (an unknown number prints one line
 * and returns -ENOSYS) and calls the handler.  The arch trap glue advances
 * the saved program counter; this function never touches a trap frame.
 */
intptr_t syscall_dispatch(uint32_t number, uintptr_t args[6]);

/*
 * User-space copy helpers.  Every pointer is validated against the active
 * address space before anything is accessed; on architectures where
 * supervisor code needs an explicit window to touch user pages (riscv64
 * sstatus.SUM) the arch user-access hooks bracket the access.
 *
 * They return 0 on success and -EFAULT when the range is rejected.
 */
int copy_from_user(void *dest, const void *src, size_t n);
int copy_to_user(void *dest, const void *src, size_t n);
int strncpy_from_user(char *dest, const char *src, size_t n);

/*
 * Arch hooks for operations that are genuinely platform-specific.  They
 * are implemented per architecture (arch/<arch>/kernel/syscall.c); the
 * generic layer only decides when to call them.
 */

/** Clear the console (VGA on i386; a no-op where the console cannot clear). */
void arch_syscall_clear_console(void);

/*
 * Architecture power hook (plan 0.10-03 §3.8, B19): the single backend the
 * shutdown coordinator's last step reaches through shutdown()/reboot().
 * i386/amd64 use ACPI S5 and RESET_REG (with the keyboard-controller and
 * triple-fault fallbacks), riscv64 uses SBI SRST.
 */
#define POWER_MODE_OFF   0u
#define POWER_MODE_RESET 1u

/**
 * Power the machine off or reset it.
 *
 * Does not return when the platform acts on the request.  Returns a
 * negative errno (-ENODEV when there is no usable path, -EINVAL for an
 * unknown mode) so the caller can keep the system running and report it.
 */
int arch_power(uint32_t mode);

/**
 * Read one console character.
 *
 * Returns the character (> 0), 0 when no input is pending, or -1 when the
 * platform has no input source at all (the read syscall then fails with
 * -ENODEV instead of spinning forever).
 */
int arch_syscall_getchar(void);

/*
 * Thread-local storage descriptors (i386 only, syscalls 88/89): @u_info is
 * the user pointer to a struct user_desc (kernel/tls.h).  The i386
 * implementation lives in arch/i386/kernel/tls.c; an architecture without
 * an LDT returns -ENOSYS.
 */
int arch_syscall_set_thread_area(uintptr_t u_info);
int arch_syscall_get_thread_area(uintptr_t u_info);

#endif /* KERNEL_SYSCALL_H */
