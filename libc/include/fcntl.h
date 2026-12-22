// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _FCNTL_H
#define _FCNTL_H

/*
 * File control (MUPIX syscalls 13, 44..47, 49; see sdk/ABI.md).
 *
 * The O_* values are the kernel's open-flag bits.  O_RDONLY, O_WRONLY and
 * O_RDWR are the access field (exactly one form per open); O_CLOEXEC and
 * O_NONBLOCK are handled by the descriptor layer, not the filesystem.
 */

#define O_RDONLY 0x1
#define O_WRONLY 0x2
#define O_RDWR   0x3
#define O_CREAT  0x4
#define O_TRUNC  0x8
#define O_APPEND 0x10
#define O_NONBLOCK 0x800
#define O_CLOEXEC  0x80000

/*
 * Maximum number of open file descriptors per process.  This mirrors
 * FD_MAX in kernel/include/kernel/fd.h; the two definitions must change
 * together.
 */
#define MUPIX_FD_MAX 64

/* fcntl(2) commands (Linux/musl numbering). */
#define F_DUPFD          0
#define F_GETFD          1
#define F_SETFD          2
#define F_GETFL          3
#define F_SETFL          4
#define F_DUPFD_CLOEXEC  1030
#define F_ENDPOINT_STATUS 2048 /* live: 0, dead: -EPIPE, wrong type: -EINVAL */

/* fcntl(2) FD_* flags for F_GETFD/F_SETFD. */
#define FD_CLOEXEC 1

int open(const char *path, int flags);

/*
 * openat(2): the same as open() with an explicit directory descriptor.
 * AT_FDCWD resolves against the working directory exactly like open().
 * The kernel VFS accepts only AT_FDCWD (any other dirfd is EBADF); the
 * libc additionally accepts an fssrv-backed directory descriptor and
 * resolves the path inside it.  mode is ignored.
 */
#define AT_FDCWD (-100)
int openat(int dirfd, const char *path, int flags, int mode);

/*
 * fcntl(fd, cmd, arg):
 *   F_DUPFD / F_DUPFD_CLOEXEC  new descriptor >= arg
 *   F_GETFD / F_SETFD          FD_CLOEXEC bit
 *   F_GETFL / F_SETFL          status flags (only O_NONBLOCK changes)
 * Returns the requested value or -1 with errno set.
 */
int fcntl(int fd, int cmd, int arg);

#endif /* _FCNTL_H */
