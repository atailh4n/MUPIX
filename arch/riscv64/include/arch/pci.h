/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PCI_H
#define ARCH_PCI_H

#include <stdint.h>

#include <kernel/pci.h>

/*
 * PCI/PCIe configuration space on riscv64 from the ECAM window described
 * by the device tree ("pci-host-ecam-generic").
 *
 * The shared types and helpers (device table entries, BAR size decoding,
 * window allocation, the scan and BAR policy) live in kernel/pci.h and
 * kernel/pci/pci.c.  What is riscv64-specific is the ECAM addressing
 * below: config space of bus b, device d, function f, register o lives at
 *
 *     ecam + (b << 20 | d << 15 | f << 12 | (o & 0xfff))
 *
 * The bus-range and the ECAM size from the DTB bound every access
 * (pci_ecam_offset), so a bad coordinate can never leave the mapped
 * window.  The hardware side (ECAM reads/writes, FDT discovery) lives in
 * arch/riscv64/drivers/pci.c.
 */

/* ECAM address layout: one 1 MiB region per bus, 32 KiB per device,
 * 4 KiB per function, 4 KiB of configuration space per function. */
#define PCI_ECAM_BUS_SHIFT 20
#define PCI_ECAM_DEV_SHIFT 15
#define PCI_ECAM_FN_SHIFT  12
#define PCI_ECAM_OFF_MASK  0xfffu

/*
 * pci_ecam_offset - Offset of a config-space access inside the ECAM window
 *
 * Validates the device coordinates against the bus range, the offset and
 * width against one 4 KiB config space (and natural alignment), then the
 * resulting offset against the mapped ECAM size.  Returns 0 and the byte
 * offset, or -1 when the access is out of bounds.
 */
static inline int pci_ecam_offset(uint32_t bus, uint32_t slot, uint32_t func,
                                  uint32_t off, uint32_t width,
                                  uint64_t ecam_size, uint32_t bus_first,
                                  uint32_t bus_last, uint64_t *out)
{
    uint64_t offset;

    if (!out)
        return -1;
    if (bus > 255 || bus < bus_first || bus > bus_last)
        return -1;
    if (slot > 31 || func > 7)
        return -1;
    if (width != 1 && width != 2 && width != 4)
        return -1;
    if (off > PCI_ECAM_OFF_MASK || width > PCI_ECAM_OFF_MASK + 1 - off)
        return -1;
    if (off & (width - 1))
        return -1;

    offset = ((uint64_t)bus << PCI_ECAM_BUS_SHIFT) |
             ((uint64_t)slot << PCI_ECAM_DEV_SHIFT) |
             ((uint64_t)func << PCI_ECAM_FN_SHIFT) |
             (off & PCI_ECAM_OFF_MASK);

    if (offset > ecam_size || width > ecam_size - offset)
        return -1;
    *out = offset;
    return 0;
}

#endif /* ARCH_PCI_H */
