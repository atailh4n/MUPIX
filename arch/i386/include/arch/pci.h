/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PCI_H
#define ARCH_PCI_H

#include <stdint.h>

#include <kernel/pci.h>

/*
 * PCI on i386 with configuration mechanism #1 (PCI 3.0, 3.2.3.3): an
 * address dword is written to I/O port 0xCF8 and the data is moved through
 * 0xCFC.  The shared PCI types and helpers are in kernel/pci.h, the bus
 * walk / BAR policy / listing in kernel/pci/pci.c, and this architecture's
 * accessors and platform description in arch/i386/drivers/pci.c.
 *
 * BAR policy (no device tree here, the firmware usually programmed the
 * devices already):
 *
 *  - a BAR whose firmware-assigned address is non-zero, naturally
 *    aligned, inside the address space of its kind (4 GiB for memory,
 *    64 KiB for I/O) and not overlapping an earlier BAR is kept as is;
 *  - only an unassigned (or unusable) BAR is sized with the all-ones
 *    probe and placed above the highest existing BAR of its kind;
 *  - memory and I/O decode plus bus mastering are enabled on every
 *    device that ends up with at least one BAR.
 *
 * The kernel maps memory BARs through the device MMIO window
 * (arch/i386/kernel/mmio.c); I/O BARs are reached with inb/outb.
 */

/* Mechanism #1 I/O ports. */
#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

#endif /* ARCH_PCI_H */
