/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ERRNO_H
#define KERNEL_ERRNO_H

/**
 * Syscall-boundary error numbers.
 *
 * The numeric values are exactly Linux's (and therefore musl's) errno
 * values.  That is deliberate: a future musl port on MUPIX needs no
 * translation table, and a reader who knows Linux errno already knows
 * these.  Only the numbers are shared with Linux -- the MUPIX syscall
 * ABI returns them NEGATED in the result register (see sdk/ABI.md).
 *
 * These constants are the vocabulary of the SYSCALL BOUNDARY only.
 * Subsystems keep their own descriptive internal status codes
 * (VFS_ERR_*, FAT32_ERR_*, OBJ_ERR_*); kernel/syscall/errno.c maps them
 * to these values on the way out.
 */

#define EPERM   1   /* operation not permitted */
#define ENOENT  2   /* no such file or directory */
#define ESRCH   3   /* no such process */
#define EINTR   4   /* interrupted system call */
#define EIO     5   /* input/output error */
#define ENXIO   6   /* no such device or address */
#define E2BIG   7   /* argument list too long */
#define ENOEXEC 8   /* exec format error */
#define EBADF   9   /* bad file descriptor */
#define ECHILD  10  /* no child processes */
#define EAGAIN  11  /* resource temporarily unavailable */
#define ENOMEM  12  /* out of memory */
#define EACCES  13  /* permission denied */
#define EFAULT  14  /* bad address */
#define ENOTBLK 15  /* block device required */
#define EBUSY   16  /* resource busy */
#define EEXIST  17  /* file exists */
#define EXDEV   18  /* cross-device link */
#define ENODEV  19  /* no such device */
#define ENOTDIR 20  /* not a directory */
#define EISDIR  21  /* is a directory */
#define EINVAL  22  /* invalid argument */
#define ENFILE  23  /* too many open files in system */
#define EMFILE  24  /* too many open files */
#define ENOTTY  25  /* inappropriate ioctl */
#define ETXTBSY 26  /* text file busy */
#define EFBIG   27  /* file too large */
#define ENOSPC  28  /* no space left on device */
#define ESPIPE  29  /* illegal seek */
#define EROFS   30  /* read-only file system */
#define EMLINK  31  /* too many links */
#define EPIPE   32  /* broken pipe */
#define EDOM    33  /* math argument out of domain */
#define ERANGE  34  /* result too large */
#define EDEADLK 35  /* resource deadlock would occur */
#define ENAMETOOLONG 36 /* file name too long */
#define ENOLCK  37  /* no record locks available */
#define ENOSYS  38  /* function not implemented */
#define ENOTEMPTY 39 /* directory not empty */
#define ELOOP   40  /* too many symbolic links / path components */

#define ENOTSUP 95  /* operation not supported */

#define ECONNRESET 104 /* connection reset by peer (TCP RST) */
#define ENOTCONN 107 /* transport endpoint is not connected */
#define ETIMEDOUT 110 /* connection timed out (futex wait deadline) */
#define ECONNREFUSED 111 /* connection refused (TCP RST) */

/* POSIX aliases. */
#define EOPNOTSUPP ENOTSUP
#define EWOULDBLOCK EAGAIN

#endif /* KERNEL_ERRNO_H */
