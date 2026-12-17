/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/device.h
#ifndef DEVICE_H
#define DEVICE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Device capabilities (syscalls 76..81, sdk/ABI.md section 7.3).
 *
 * A device capability is a descriptor for a /devices/<name> object, owned by
 * root.  It is the authority for the window syscalls below: mmio_map needs
 * read+write, io_in needs read and io_out needs write.  A server normally
 * receives the descriptor over IPC or opens it by name as root.
 *
 *   device_open(name, access)   fd for a device below /devices, or -1
 *   mmio_map(fd, vaddr)         map the register window at vaddr, 0 or -1
 *   io_in(fd, port, width)      read 1/2/4 port bytes, value or -1
 *   io_out(fd, port, val, w)    write 1/2/4 port bytes, 0 or -1
 *   dma_create(size)           DMA buffer fd (root only), or -1
 *   dma_phys(fd)               first physical frame of a DMA buffer, or -1
 *
 * Access bits are the object manager's (same values as in unistd.h).
 */
#define DEVICE_ACCESS_READ  (1u << 0)
#define DEVICE_ACCESS_WRITE (1u << 1)

/*
 * The user/device MMIO area: mmio_map only accepts page-aligned addresses
 * inside this fixed window, which the kernel keeps away from the image,
 * heap, mmap area and stack (kernel/device.h documents the layout).
 *
 *   i386    [0xA0000000, 0xB0000000)     256 MiB
 *   riscv64 [0x3F00000000, 0x3F10000000) 256 MiB
 */
#if __SIZEOF_POINTER__ == 4
#define MUPIX_DEVICE_AREA_BASE 0xA0000000u
#else
#define MUPIX_DEVICE_AREA_BASE 0x3F00000000ull
#endif
#define MUPIX_DEVICE_AREA_SIZE 0x10000000u

int device_open(const char *name, unsigned int access);

/* Map the device's MMIO window at vaddr (page aligned, in the area above). */
int mmio_map(int dev_fd, void *vaddr);

/* x86 port access inside the device's recorded range (riscv64: ENODEV). */
int io_in(int dev_fd, uint32_t port, uint32_t width);
int io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width);

/* A DMA-capable buffer: shm_create plus a physical-address query. */
int dma_create(unsigned int size);
uintptr_t dma_phys(int fd);

#endif /* DEVICE_H */
