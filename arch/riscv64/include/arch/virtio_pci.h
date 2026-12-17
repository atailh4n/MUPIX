/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_VIRTIO_PCI_H
#define ARCH_RISCV64_VIRTIO_PCI_H

#include <stdint.h>

#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/virtio_pci.h>

/*
 * riscv64 hooks for the shared virtio-pci transport
 * (kernel/virtio/virtio_pci.c).
 *
 * MMIO BARs are mapped into the direct map with paging_map_mmio(), which
 * may only extend the boot page-table arena before pmm_init() (see
 * arch/riscv64/include/arch/paging.h): probe the device early.  RISC-V has
 * no port I/O, so I/O BARs are rejected and the port accessors are never
 * reached.
 */

static inline int virtio_pci_arch_map_bar(uint64_t phys, uint64_t size,
                                          int is_io,
                                          virtio_pci_region_t *region)
{
    if (is_io)
        return -1; /* no I/O address space on riscv64 */

    paging_map_mmio(phys, size);
    region->base = (uintptr_t)DIRECT_MAP(phys);
    region->is_io = 0;
    return 0;
}

/* Port I/O does not exist on riscv64; the map hook above rejects I/O BARs,
 * so these are unreachable and only satisfy the shared transport's link. */
static inline uint8_t virtio_pci_arch_in8(uint16_t port)
{
    (void)port;
    return 0xff;
}

static inline uint16_t virtio_pci_arch_in16(uint16_t port)
{
    (void)port;
    return 0xffff;
}

static inline uint32_t virtio_pci_arch_in32(uint16_t port)
{
    (void)port;
    return 0xffffffffu;
}

static inline void virtio_pci_arch_out8(uint16_t port, uint8_t value)
{
    (void)port;
    (void)value;
}

static inline void virtio_pci_arch_out16(uint16_t port, uint16_t value)
{
    (void)port;
    (void)value;
}

static inline void virtio_pci_arch_out32(uint16_t port, uint32_t value)
{
    (void)port;
    (void)value;
}

#endif /* ARCH_RISCV64_VIRTIO_PCI_H */
