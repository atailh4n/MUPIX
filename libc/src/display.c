// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <display.h>
#include <stdint.h>

/*
 * Display capability wrappers (syscalls 55..58).
 *
 * The raw entry points apply the standard errno translation, so these
 * return -1 with errno set on failure exactly like the other libc
 * wrappers.
 */
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e);

int display_info(int fd, struct mupix_display_info *out)
{
    return (int)syscall(55, (uintptr_t)fd, (uintptr_t)out, 0);
}

int display_map(int fd, void *vaddr, int writable)
{
    return (int)syscall(56, (uintptr_t)fd, (uintptr_t)vaddr,
                        (uintptr_t)writable);
}

int display_flush(int fd, int x, int y, int w, int h)
{
    return (int)syscall5(57, (uintptr_t)fd, (uintptr_t)x, (uintptr_t)y,
                         (uintptr_t)w, (uintptr_t)h);
}

int display_read_input(int fd, char *buf, int len)
{
    return (int)syscall(58, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)len);
}
