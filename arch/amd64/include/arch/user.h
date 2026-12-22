// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_USER_H
#define ARCH_AMD64_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <arch/paging.h>

/*
 * amd64 user-access hooks and .ex_table-protected raw usercopy routines
 * (implemented in arch/amd64/boot/usercopy.S).
 *
 * When CR4.SMAP is enabled on the CPU, RFLAGS.AC is kept clear throughout
 * kernel mode and bracketed with STAC/CLAC only inside these helpers.
 */
extern bool arch_smap_enabled;

static inline uintptr_t arch_user_access_begin(void)
{
    if (!arch_smap_enabled)
        return 0;
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags));
    __asm__ volatile(".byte 0x0f, 0x01, 0xcb" ::: "memory", "cc"); /* stac */
    return (uintptr_t)(rflags & (1ULL << 18));
}

static inline void arch_user_access_end(uintptr_t old)
{
    if (arch_smap_enabled && !old)
        __asm__ volatile(".byte 0x0f, 0x01, 0xca" ::: "memory", "cc"); /* clac */
}

static inline uintptr_t arch_user_limit(void)
{
    return (uintptr_t)USER_TOP;
}

/* Returns 0 on success, -1 if a page fault occurred on the user address. */
int arch_usercopy_raw(void *dst, const void *src, size_t n);

/*
 * Copies a NUL-terminated string into dst[0..max-1].
 * Returns bytes copied including NUL (> 0), -1 on fault, -2 if truncated.
 */
int arch_strncpy_from_user_raw(char *dst, const char *src, size_t max);

#endif /* ARCH_AMD64_USER_H */
