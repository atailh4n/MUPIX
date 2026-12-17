/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _ERRNO_H
#define _ERRNO_H

/*
 * Userland errno.
 *
 * The kernel syscall ABI returns a NEGATIVE errno in the result register
 * on failure (e.g. -ENOENT).  The libc syscall wrappers translate that
 * into the familiar C convention: they return -1 and store the positive
 * error number in errno.
 *
 * The numeric values are Linux's (and musl's).  They are duplicated from
 * the kernel's kernel/include/kernel/errno.h on purpose: userland builds
 * against libc/include only and never sees a kernel header.
 *
 * errno is a plain global in this libc, i.e. per PROCESS, not per thread.
 * The kernel now offers %gs-based TLS on i386 (set_thread_area, see
 * sdk/ABI.md), but this libc does not build a TLS block yet; musl does,
 * and there errno is per thread.
 */

extern int errno;

/* The standard accessor; returns the address of the current errno. */
int *__errno_location(void);

#define EPERM   1
#define ENOENT  2
#define ESRCH   3
#define EINTR   4
#define EIO     5
#define ENXIO   6
#define E2BIG   7
#define ENOEXEC 8
#define EBADF   9
#define ECHILD  10
#define EAGAIN  11
#define ENOMEM  12
#define EACCES  13
#define EFAULT  14
#define ENOTBLK 15
#define EBUSY   16
#define EEXIST  17
#define EXDEV   18
#define ENODEV  19
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define ENFILE  23
#define EMFILE  24
#define ENOTTY  25
#define ETXTBSY 26
#define EFBIG   27
#define ENOSPC  28
#define ESPIPE  29
#define EROFS   30
#define EMLINK  31
#define EPIPE   32
#define EDOM    33
#define ERANGE  34
#define EDEADLK 35
#define ENAMETOOLONG 36
#define ENOLCK  37
#define ENOSYS  38
#define ENOTEMPTY 39
#define ELOOP   40
#define ENOTSUP 95

#define EADDRINUSE 98
#define ECONNRESET 104
#define ENOTCONN 107
#define ETIMEDOUT 110
#define ECONNREFUSED 111

#define EOPNOTSUPP ENOTSUP
#define EWOULDBLOCK EAGAIN

#endif /* _ERRNO_H */
