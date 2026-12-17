// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stdlib.h>

/*
 * Raw i386 syscall entry points.  These return the kernel result
 * unchanged; the public wrappers in libc/src/errno.c apply the
 * errno translation (negative errno -> -1 + errno).
 */
uintptr_t __syscall_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c)
{
    uintptr_t ret;
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c)
        : "memory");
    return ret;
}

/*
 * Five-argument form (i386 IPC send): the kernel ABI takes args in
 * ebx/ecx/edx/esi/edi, so the fourth and fifth words go in esi/edi.
 */
uintptr_t __syscall5_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                         uintptr_t d, uintptr_t e)
{
    uintptr_t ret;
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e)
        : "memory");
    return ret;
}
