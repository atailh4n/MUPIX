// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <device.h>

/*
 * Device capability wrappers (syscalls 76..81).
 *
 * The raw entry points return the kernel result unchanged and syscall()
 * applies the usual errno translation: a failure returns -1 with errno set.
 * dma_phys is the one exception worth remembering: a physical address is a
 * success value, so it comes back as an unsigned word -- only a value in
 * the kernel's negative-errno range would look like a failure, and a
 * page-aligned buffer cannot be there except at 0xFFFFF000 (sdk/ABI.md).
 */
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                         uintptr_t d, uintptr_t e);

int device_open(const char *name, unsigned int access)
{
    return (int)syscall(81, (uintptr_t)name, (uintptr_t)access, 0);
}

int mmio_map(int dev_fd, void *vaddr)
{
    return (int)syscall(76, (uintptr_t)dev_fd, (uintptr_t)vaddr, 0);
}

int io_in(int dev_fd, uint32_t port, uint32_t width)
{
    return (int)syscall(77, (uintptr_t)dev_fd, (uintptr_t)port,
                        (uintptr_t)width);
}

int io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    return (int)syscall5(78, (uintptr_t)dev_fd, (uintptr_t)port,
                         (uintptr_t)value, (uintptr_t)width, 0);
}

int dma_create(unsigned int size)
{
    return (int)syscall(79, (uintptr_t)size, 0, 0);
}

uintptr_t dma_phys(int fd)
{
    return syscall(80, (uintptr_t)fd, 0, 0);
}

int shm_size(int fd)
{
    return (int)syscall(90, (uintptr_t)fd, 0, 0);
}
