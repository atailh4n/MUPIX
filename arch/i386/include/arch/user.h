/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_USER_H
#define ARCH_I386_USER_H

#include <stddef.h>
#include <stdint.h>
#include <arch/memlayout.h>

/*
 * i386 user-access hooks and exception-table-protected raw usercopy routines
 * (implemented in arch/i386/boot/usercopy.S).
 */

static inline uintptr_t arch_user_access_begin(void)
{
    return 0;
}

static inline void arch_user_access_end(uintptr_t old)
{
    (void)old;
}

static inline uintptr_t arch_user_limit(void)
{
    return (uintptr_t)KERNEL_VIRT_BASE;
}

/* Returns 0 on success, -1 if a page fault occurred on the user address. */
int arch_usercopy_raw(void *dst, const void *src, size_t n);

/*
 * Copies a NUL-terminated string into dst[0..max-1].
 * Returns bytes copied including NUL (> 0), -1 on fault, -2 if truncated.
 */
int arch_strncpy_from_user_raw(char *dst, const char *src, size_t max);

#endif /* ARCH_I386_USER_H */
