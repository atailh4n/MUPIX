// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <sys/mman.h>
#include <errno.h>

extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e, uintptr_t f);

void *mmap(void *addr, size_t len, int prot, int flags, int fd,
           uint32_t offset)
{
    return (void *)syscall6(39, (uintptr_t)addr, (uintptr_t)len,
                            (uintptr_t)prot, (uintptr_t)flags,
                            (uintptr_t)fd, (uintptr_t)offset);
}

int munmap(void *addr, size_t len)
{
    return (int)syscall(40, (uintptr_t)addr, (uintptr_t)len, 0);
}

int mprotect(void *addr, size_t len, int prot)
{
    return (int)syscall(41, (uintptr_t)addr, (uintptr_t)len,
                        (uintptr_t)prot);
}

void *brk(void *addr)
{
    return (void *)syscall(38, (uintptr_t)addr, 0, 0);
}

void *sbrk(intptr_t increment)
{
    void *old = brk(NULL);

    if (increment == 0)
        return old;

    void *want = (void *)((char *)old + increment);
    void *got = brk(want);

    if (got != want)
    {
        errno = ENOMEM;
        return (void *)-1;
    }

    return old;
}
