// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/futex.h>
#include <kernel/pmm.h>
#include <kernel/shmem.h>
#include <kernel/user_vm.h>

#include "internal.h"

/*
 * Shared-memory syscalls (kernel/mm/shmem.c):
 *
 *   33 shm_create(size)          -> fd or -errno
 *   34 shm_map(fd, vaddr, flags) -> 0 or -errno
 *   35 shm_unmap(vaddr)          -> 0 or -errno
 *   90 shm_size(fd)              -> byte size or -errno
 */
intptr_t sys_shm_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_shmem(shm_create((size_t)a0));
}

intptr_t sys_shm_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd;
    uint32_t flags;
    if (arg_to_fd(a0, &fd) < 0 || arg_to_u32(a2, &flags) < 0)
        return errno_from_shmem(-1);
    return errno_from_shmem(shm_map(fd, a1, flags));
}

intptr_t sys_shm_unmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_shmem(shm_unmap(a0));
}

intptr_t sys_shm_size(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    size_t sz = 0;
    int fd, rc;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    rc = shm_size(fd, &sz);
    return rc < 0 ? rc : (intptr_t)sz;
}

/*
 * Address-space syscalls (kernel/mm/user_vm.c).
 *
 * brk is POSIX-style: it never reports an error, an out-of-range request
 * simply leaves the break where it was.  mmap/munmap/mprotect return a
 * negative errno directly.
 */
intptr_t sys_brk(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return user_brk(a0);
}

intptr_t sys_mmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    /* Reject 64-bit upper-bit truncation bypasses on offset/fd/prot/flags. */
    if (a5 != 0)
        return -EINVAL;
    if (a2 > 0xFFFFFFFFULL || a3 > 0xFFFFFFFFULL)
        return -EINVAL;
    const intptr_t fd_full = (intptr_t)a4;
    if (fd_full >= 0)
        return -ENODEV;
    if (fd_full != -1 && (int32_t)a4 != -1)
        return -EBADF;
    return user_mmap((void *)a0, (size_t)a1, (int)a2, (int)a3, -1, 0);
}

intptr_t sys_munmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return user_munmap((void *)a0, (size_t)a1);
}

intptr_t sys_mprotect(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int prot;
    if (arg_to_i32(a2, &prot) < 0)
        return -EINVAL;
    return user_mprotect((void *)a0, (size_t)a1, prot);
}

/**
 * sys_futex - Wait on / wake a user-space lock word
 *
 * Args: a0 = word address, a1 = operation, a2 = expected value / wake
 * count, a3 = timeout (or requeue address), a4 = second address, a5 =
 * bitset for the *_BITSET operations.  The implementation and the full
 * ABI notes live in kernel/ipc/futex.c and kernel/include/kernel/futex.h.
 */
intptr_t sys_futex(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    return futex_syscall(a0, a1, a2, a3, a4, a5);
}
