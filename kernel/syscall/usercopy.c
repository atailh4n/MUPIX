// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>
#include <arch/user.h>

#include <kernel/errno.h>
#include <kernel/lockdep.h>
#include <kernel/syscall.h>

/*
 * Exception-table-protected usercopy helpers.
 *
 * Every user pointer is bounds-checked against arch_user_limit() in O(1)
 * (preventing wraparound or kernel-half access), then copied through the
 * per-arch .ex_table-protected raw routine so a concurrent munmap/mprotect
 * from a sibling thread produces -EFAULT cleanly instead of a kernel panic.
 */

int copy_from_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    lockdep_assert_no_locks("copy_from_user under spinlock");

    if (!dest || !src || !paging_user_range_in_bounds((uintptr_t)src, n))
        return -EFAULT;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_usercopy_raw(dest, src, n);
    arch_user_access_end(old);
    return rc < 0 ? -EFAULT : 0;
}

int copy_to_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    lockdep_assert_no_locks("copy_to_user under spinlock");

    if (!dest || !src || !paging_user_range_in_bounds((uintptr_t)dest, n))
        return -EFAULT;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_usercopy_raw(dest, src, n);
    arch_user_access_end(old);
    return rc < 0 ? -EFAULT : 0;
}

int strncpy_from_user(char *dest, const char *src, size_t n)
{
    lockdep_assert_no_locks("strncpy_from_user under spinlock");
    if (!dest || !src || n == 0)
        return -EFAULT;

    const uintptr_t base = (uintptr_t)src;
    const uintptr_t ulimit = arch_user_limit();
    if (base >= ulimit)
        return -EFAULT;

    const size_t avail = (size_t)(ulimit - base);
    const size_t limit = (n < avail) ? n : avail;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_strncpy_from_user_raw(dest, src, limit);
    arch_user_access_end(old);

    if (rc == -1)
        return -EFAULT;
    if (rc == -2)
    {
        /* Hit user/kernel boundary before NUL -> EFAULT; hit caller cap -> ENAMETOOLONG. */
        if (limit < n)
            return -EFAULT;
        return -ENAMETOOLONG;
    }
    return rc;
}
