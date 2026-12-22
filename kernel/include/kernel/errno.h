// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ERRNO_H
#define KERNEL_ERRNO_H

/**
 * Syscall-boundary error numbers.
 *
 * The numeric values live in the one shared header,
 * libc/include/errno-num.h, which libc includes too: the kernel and
 * userland can never disagree about a value.  They are exactly Linux's
 * (and therefore musl's) errno values.  That is deliberate: a future musl
 * port on MUPIX needs no translation table, and a reader who knows Linux
 * errno already knows these.  Only the numbers are shared with Linux --
 * the MUPIX syscall ABI returns them NEGATED in the result register (see
 * sdk/ABI.md).
 *
 * These constants are the vocabulary of the SYSCALL BOUNDARY only.
 * Subsystems keep their own descriptive internal status codes
 * (VFS_ERR_*, FAT32_ERR_*, OBJ_ERR_*); kernel/syscall/errno.c maps them
 * to these values on the way out.
 */

#include <errno-num.h>

#endif /* KERNEL_ERRNO_H */
