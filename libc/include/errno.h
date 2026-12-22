// SPDX-License-Identifier: GPL-2.0-only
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
 * The numeric values are not defined here: <errno-num.h> is the single
 * source shared with the kernel (kernel/include/kernel/errno.h includes
 * the same file).  The values are Linux's (and musl's).
 *
 * errno is per thread via __errno_location() (POSIX/C convention).
 */

#include <errno-num.h>

/* The standard accessor; returns the address of the calling thread's errno. */
int *__errno_location(void);

#define errno (*__errno_location())

#endif /* _ERRNO_H */
