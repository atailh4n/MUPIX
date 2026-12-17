/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DEVICE_H
#define KERNEL_DEVICE_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>

/**
 * Device objects and the device capability syscalls
 * (kernel/device/device.c, syscalls 76..81).
 *
 * A DEVICE OBJECT is the capability that lets a ring-3 driver reach one
 * piece of hardware.  At boot every driver registers a description of the
 * window it owns (an MMIO range, an I/O port range, or both) and, once the
 * object manager exists, device_init() creates one object per entry and
 * names it in the object namespace:
 *
 *     /devices/<name>      e.g. /devices/hda, /devices/vda, /devices/virtio-net
 *
 * The object body records the window.  Device objects are owned by uid 0
 * with mode 0: only root (the owner) gets OBJECT_ACCESS_ALL, every other
 * requester is denied at open time.  A server obtains the capability by
 * opening the name (device_open) or by receiving it over IPC; either way
 * the handle's access mask is the authority that the window syscalls
 * (mmio_map, io_in, io_out) and the DMA physical-address query check.
 *
 * The device object has no read/write: it is a capability that other
 * syscalls consume, not a data stream.
 */

/* Device kinds, recorded in the body for a server that inspects them. */
#define DEVICE_KIND_BLOCK 1u
#define DEVICE_KIND_NET   2u
#define DEVICE_KIND_GPU   3u

/* Boot-time registry capacity (one entry per drivable device). */
#define DEVICE_MAX 16

/*
 * One hardware window.  mmio_* is the memory-mapped register window
 * (virtio-mmio slot, PCI BAR); io_* is the x86 port range (ATA command
 * block).  A device may have either or both; the unused fields are 0.
 */
typedef struct device_desc
{
    const char *name;   /* object name below /devices, e.g. "hda" */
    uint32_t kind;      /* DEVICE_KIND_* */
    phys_addr_t mmio_base;
    size_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t irq;
} device_desc_t;

/**
 * device_register - Record one drivable device (boot only)
 *
 * Called by the arch drivers (ATA, virtio-blk, virtio-net, virtio-gpu)
 * while they discover hardware.  It only fills a static table: the object
 * manager does not exist yet at that point on either architecture, so
 * device_init() creates the objects later.  A duplicate name or a full
 * table is rejected.  No lock: registration runs on the boot CPU before
 * any other task exists.
 *
 * Returns 0 or -1.
 */
int device_register(const device_desc_t *desc);

/**
 * device_init - Create and name the device objects
 *
 * Called once from kernel_main() after object_init().  Creates the
 * /devices directory and one root-owned, mode-0 object per registered
 * window, keeps one kernel reference on each (the name is a weak
 * reference) and prints one boot line per device.  Returns 0 or -1.
 */
int device_init(void);

/**
 * device_open - Open a device by name and install a descriptor
 * @name:   kernel string, resolved below /devices ("vda", "/vda")
 * @access: requested access mask (OBJECT_ACCESS_*)
 *
 * Resolves the name in the object namespace with the caller's uid as the
 * requester, so a non-root caller is denied (-EACCES) by the object's
 * mode.  Returns the fd or a negative errno.
 */
int device_open(const char *name, uint32_t access);

/**
 * device_mmio_map - Map a device's MMIO window into the caller (76)
 * @dev_fd: device capability with READ|WRITE
 * @vaddr:  page-aligned address inside the user/device MMIO area
 *
 * Maps [mmio_base, mmio_base+mmio_size) user-accessible (U=1) and
 * uncached where the architecture can express it, records it as a
 * VMA_KIND_DEVICE node holding a reference on the device object, and
 * returns 0.  The caller may then read/write the registers directly.
 * A device without an MMIO window is -ENODEV.  Returns 0 or a negative
 * errno.
 */
int device_mmio_map(int dev_fd, uintptr_t vaddr);

/**
 * device_io_in - Read an x86 I/O port of a device (77)
 * @dev_fd: device capability with READ
 * @port:   port number, must lie in the device's recorded range
 * @width:  1, 2 or 4 bytes
 *
 * Returns the zero-extended value, or a negative errno.  On riscv64
 * there is no port space: -ENODEV.
 */
int device_io_in(int dev_fd, uint32_t port, uint32_t width);

/**
 * device_io_out - Write an x86 I/O port of a device (78)
 * @dev_fd: device capability with WRITE
 * @port:   port number, must lie in the device's recorded range
 * @value:  truncated to @width
 * @width:  1, 2 or 4 bytes
 *
 * Returns 0, or a negative errno.  On riscv64: -ENODEV.
 */
int device_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width);

/*
 * User/device MMIO area.
 *
 * mmio_map() only accepts addresses inside this fixed window, which is
 * reserved for device register mappings and kept far away from the
 * image, heap, mmap area and stack.  The address is the caller's choice
 * inside the window, so a server can map several devices at known,
 * distinct addresses.  The same constants are published to userland in
 * libc/include/device.h (sdk/ABI.md documents the layout).
 *
 *   i386    [0xA0000000, 0xB0000000)   256 MiB, 512 MiB below the stack
 *   riscv64 [0x3F00000000, 0x3F10000000) 256 MiB, high in the 256 GiB user half
 *
 * A mapping never overlaps an existing VMA or page-table entry, so the
 * window is only a namespace: mmap could still place something there
 * first, in which case mmio_map fails cleanly.
 */
#if defined(__i386__)
#define DEVICE_MMIO_AREA_BASE 0xA0000000u
#else
#define DEVICE_MMIO_AREA_BASE 0x3F00000000ull
#endif
#define DEVICE_MMIO_AREA_SIZE 0x10000000u
#define DEVICE_PAGE_SIZE 4096u

/*
 * Pure helpers (host-tested in tests/test_device.c).
 */

/**
 * device_mmio_area_ok - Is [vaddr, vaddr+len) a legal device mapping slot?
 * @vaddr:    requested address
 * @len:      byte length
 * @area_base: first address of the device area
 * @area_size: size of the device area
 *
 * Requires a non-empty, page-aligned range that fits entirely in
 * [area_base, area_base+area_size), checked with the subtraction form so a
 * wrapped vaddr+len can never pass.
 */
static inline int device_mmio_area_ok(uintptr_t vaddr, size_t len,
                                      uintptr_t area_base, size_t area_size)
{
    if (len == 0 || area_size == 0)
        return 0;
    if ((vaddr & (DEVICE_PAGE_SIZE - 1)) != 0)
        return 0;
    if (vaddr < area_base)
        return 0;
    if (len > area_size || vaddr - area_base > area_size - len)
        return 0;
    return 1;
}

/**
 * device_port_range_ok - Is a port access inside a device's I/O range?
 * @port:  first port
 * @width: bytes (1, 2 or 4)
 * @io_base: first port of the device
 * @io_size: number of ports
 *
 * The whole access must fit: port >= io_base and width <= io_size -
 * (port - io_base).  A width other than 1/2/4 or an empty range fails.
 * Subtraction, not port + width, so it cannot wrap at 0x10000.
 */
static inline int device_port_range_ok(uint32_t port, uint32_t width,
                                       uint32_t io_base, uint32_t io_size)
{
    uint32_t off;

    if (width != 1 && width != 2 && width != 4)
        return 0;
    if (io_size == 0 || port < io_base)
        return 0;
    off = port - io_base;
    if (off >= io_size)
        return 0;
    return width <= io_size - off;
}

#endif /* KERNEL_DEVICE_H */
