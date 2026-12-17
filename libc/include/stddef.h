/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _STDDEF_H
#define _STDDEF_H

#define NULL ((void*)0)

/*
 * Compiler-provided types: size_t/ptrdiff_t must match the target's data
 * model (32-bit on i386, 64-bit on riscv64) or pointer arithmetic and
 * every allocation size silently truncate on LP64.
 */
typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;
typedef __WCHAR_TYPE__ wchar_t;

/*
 * C11 7.17: the type with the greatest alignment requirement.  clang's
 * predefined alignment for the target's widest scalar is the right
 * choice: 8 on i386 (long long/double) and 16 on riscv64 (long double).
 * The kernel heap uses it so kmalloc() returns storage suitable for any
 * object, not just 4-byte-friendly ones.
 */
typedef struct {
    long long __ll;
    long double __ld;
} max_align_t;

#endif
