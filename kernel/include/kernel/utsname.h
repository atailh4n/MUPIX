/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_UTSNAME_H
#define KERNEL_UTSNAME_H

#include <stddef.h>
#include <kernel/version.h>

/**
 * uname(2) result (syscall 54).
 *
 * The layout is the one a Linux libc expects on any architecture: six
 * NUL-terminated fields of MUPIX_UTSNAME_LEN bytes, in this order.  It is
 * shared ABI (sdk/ABI.md section 3.1) and is mirrored in
 * libc/include/sys/utsname.h.
 *
 * This header is header-only (static inline) so the same code runs in the
 * kernel and in the host test suite.
 */

#define MUPIX_UTSNAME_LEN 65

struct mupix_utsname
{
    char sysname[MUPIX_UTSNAME_LEN];
    char nodename[MUPIX_UTSNAME_LEN];
    char release[MUPIX_UTSNAME_LEN];
    char version[MUPIX_UTSNAME_LEN];
    char machine[MUPIX_UTSNAME_LEN];
    char domainname[MUPIX_UTSNAME_LEN];
};

/* The values the kernel reports. */
#define MUPIX_UNAME_SYSNAME   "MUPIX"
#define MUPIX_UNAME_NODENAME  "mupix"
#define MUPIX_UNAME_RELEASE   MUPIX_VERSION_STRING
#define MUPIX_UNAME_VERSION   MUPIX_VERSION_FULL " kernel"
#define MUPIX_UNAME_DOMAIN    ""

/* The architecture name, from the compiler's predefined macros. */
#if defined(__riscv) && (__riscv_xlen == 64)
#define MUPIX_UNAME_MACHINE "riscv64"
#elif defined(__x86_64__)
#define MUPIX_UNAME_MACHINE "x86_64"
#elif defined(__i386__)
#define MUPIX_UNAME_MACHINE "i386"
#else
#define MUPIX_UNAME_MACHINE "unknown"
#endif

/**
 * utsname_copy_field - Copy @src into a fixed uname field
 *
 * Always NUL-terminates, truncates to @cap - 1 bytes and zero-fills the
 * rest, so the whole struct is deterministic (no stack bytes leak to
 * userland).
 */
static inline void utsname_copy_field(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    if (src)
    {
        while (src[i] && i + 1 < cap)
        {
            dst[i] = src[i];
            i++;
        }
    }
    while (i < cap)
        dst[i++] = '\0';
}

/** mupix_utsname_build - Fill @u with the values uname(2) reports. */
static inline void mupix_utsname_build(struct mupix_utsname *u)
{
    utsname_copy_field(u->sysname, MUPIX_UTSNAME_LEN, MUPIX_UNAME_SYSNAME);
    utsname_copy_field(u->nodename, MUPIX_UTSNAME_LEN, MUPIX_UNAME_NODENAME);
    utsname_copy_field(u->release, MUPIX_UTSNAME_LEN, MUPIX_UNAME_RELEASE);
    utsname_copy_field(u->version, MUPIX_UTSNAME_LEN, MUPIX_UNAME_VERSION);
    utsname_copy_field(u->machine, MUPIX_UTSNAME_LEN, MUPIX_UNAME_MACHINE);
    utsname_copy_field(u->domainname, MUPIX_UTSNAME_LEN, MUPIX_UNAME_DOMAIN);
}

#endif /* KERNEL_UTSNAME_H */
