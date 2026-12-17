/* SPDX-License-Identifier: GPL-2.0-only */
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
#define SYS_PS       17
#define SYS_MEMINFO  18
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
 * Temporary network interface (kernel/net/udp.c, kernel/net/dns.c):
 *   70 net_resolve(const char *name, uint32_t *ip_out)   -> 0 or -errno
 *   71 net_ping(uint32_t ip, uint32_t seq,
 *              uint32_t *rtt_ns_out)                      -> 0 or -errno
 *
 * net_resolve is DNS over UDP (A records).  net_ping is the synchronous
 * ICMP echo of the existing stack: seq is truncated to 16 bits and the RTT
 * is in nanoseconds (sub-tick on riscv64, a 10 ms tick on i386).  Both are placeholders until a socket API
 * exists, so they are EXPERIMENTAL.
 */
#define SYS_NET_RESOLVE 70
#define SYS_NET_PING    71
/*
 * Experimental TCP client (kernel/net/tcp.c).  Temporary, like 70/71:
 * these are not a socket API and there is one kernel-global connection.
 *   72 net_connect(uint32 ip, uint32 port)             -> 0 or -errno
 *   73 net_send(const void *buf, uint32 len)            -> bytes or -errno
 *   74 net_recv(void *buf, uint32 max, uint32 timeout)  -> bytes or -errno
 *   75 net_disconnect()                                -> 0
 *
 * ip is host order (NET_IP4), port 1..65535, timeout in 100 Hz ticks.
 * net_recv returns 0 on an orderly close and -ECONNRESET after a RST.
 * See sdk/ABI.md section 3.1.
 */
#define SYS_NET_CONNECT    72
#define SYS_NET_SEND       73
#define SYS_NET_RECV       74
#define SYS_NET_DISCONNECT 75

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
 * allocates a root-owned, physical-address-queryable shm buffer (the
 * counterpart of shm_create); dma_phys returns its first frame and refuses
 * plain shm objects.  device_open resolves a name below /devices with the
 * caller's uid, so non-root callers get -EACCES.  io_out uses four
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
 *        sig 0 checks existence and permission only.  sig 9/15 terminate
 *        the whole process; its waitable status becomes 128+sig.  The
 *        caller's uid must match the target's, or the caller is root.
 *        pid 1 and init are always -EPERM; other unsupported signals are
 *        -EINVAL.
 *   84 proc_list(struct mupix_proc_info *buf, int max) -> count or -errno
 *        One row per THREAD (see kernel/sched.h).  The buffer is
 *        validated, the request capped at PROC_LIST_MAX, the snapshot
 *        taken under the scheduler lock and then copied out.
 *
 * Number 82 is reserved.
 */
#define SYS_KILL        83
#define SYS_PROC_LIST   84

/*
 * Service namespace (kernel/object/service.c, kernel/include/kernel/service.h).
 * Servers are discovered by NAME under /services instead of through
 * inherited fixed descriptors:
 *
 *   85 object_publish(fd, const char *name)   -> 0 or -errno
 *   86 object_unpublish(const char *name)      -> 0 or -errno
 *   87 service_open(const char *name, uint32_t access) -> fd or -errno
 *
 * A name is at most 63 bytes and contains no '/'.  Publishing and
 * unpublishing are root-only (-EACCES); publishing an object twice under
 * the same name is idempotent, a different object under an existing name is
 * -EEXIST.  service_open is the client entry point: it resolves the name and
 * installs a descriptor for the requested ACCESS_* mask, subject to the
 * service object's owner/mode (root gets ALL).  The name is a weak
 * reference: when the server's last handle closes, the service disappears.
 */
#define SYS_OBJECT_PUBLISH   85
#define SYS_OBJECT_UNPUBLISH 86
#define SYS_SERVICE_OPEN     87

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

/** Reset the machine.  Does not return on a working platform. */
void arch_syscall_reboot(void);

/** Power the machine off.  Returns only if the platform cannot do it. */
void arch_syscall_shutdown(void);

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
