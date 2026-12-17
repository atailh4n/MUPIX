/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_VIRTIO_PCI_H
#define ARCH_I386_VIRTIO_PCI_H

#include <stdint.h>

#include <arch/io.h>
#include <arch/mmio.h>
#include <kernel/virtio_pci.h>

/*
 * i386 hooks for the shared virtio-pci transport
 * (kernel/virtio/virtio_pci.c).
 *
 * MMIO BARs are mapped uncached into the device MMIO window
 * (arch/i386/kernel/mmio.c); I/O BARs stay port numbers and are accessed
 * with inb/outb.  The transport itself is architecture-independent.
 */

/*
 * virtio_pci_arch_map_bar - Make one PCI BAR CPU-accessible
 * @phys: BAR base (PCI address, or port number for an I/O BAR)
 * @size: BAR size in bytes
 * @is_io: the BAR is I/O space
 * @region: receives the mapped base and the access kind
 *
 * Returns 0, or -1 when the BAR cannot be mapped (MMIO window
 * exhausted).
 */
static inline int virtio_pci_arch_map_bar(uint64_t phys, uint64_t size,
                                          int is_io,
                                          virtio_pci_region_t *region)
{
    if (is_io)
    {
        /* x86 I/O space is 16-bit; the PCI driver validates I/O BARs
         * against it before they get here. */
        if (phys >= 0x10000u)
            return -1;
        region->base = (uintptr_t)phys;
        region->is_io = 1;
        return 0;
    }

    /* i386 has no PAE: only 32-bit physical addresses are reachable. */
    if (phys > 0xffffffffu)
        return -1;

    void *virt = mmio_map((phys_addr_t)phys, (size_t)size, "virtio-pci");

    if (!virt)
        return -1;
    region->base = (uintptr_t)virt;
    region->is_io = 0;
    return 0;
}

static inline uint8_t virtio_pci_arch_in8(uint16_t port)
{
    return inb(port);
}

static inline uint16_t virtio_pci_arch_in16(uint16_t port)
{
    return inw(port);
}

static inline uint32_t virtio_pci_arch_in32(uint16_t port)
{
    return inl(port);
}

static inline void virtio_pci_arch_out8(uint16_t port, uint8_t value)
{
    outb(port, value);
}

static inline void virtio_pci_arch_out16(uint16_t port, uint16_t value)
{
    outw(port, value);
}

static inline void virtio_pci_arch_out32(uint16_t port, uint32_t value)
{
    outl(port, value);
}

#endif /* ARCH_I386_VIRTIO_PCI_H */
