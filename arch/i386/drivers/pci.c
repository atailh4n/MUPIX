// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/pci.h>

#include <arch/io.h>
#include <arch/spinlock.h>
#include <kernel/console.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stdint.h>

/*
 * PCI configuration space on i386 with mechanism #1 (PCI 3.0, 3.2.3.3):
 * write the address word (kernel/pci.h: pci_config_address_x86) to port
 * 0xCF8, then move 1/2/4 bytes through port 0xCFC.
 *
 * This file only implements the accessors and the platform description;
 * the bus walk, BAR policy and listing are shared (kernel/pci/pci.c).
 *
 * The firmware (SeaBIOS on QEMU, or the platform ROM) has normally
 * programmed every BAR already, and its choices account for RAM, the
 * VGA/ROM hole and the LAPIC/IOAPIC, so a usable firmware BAR is kept and
 * only an unusable one is reassigned.  The fallback window starts above
 * the highest existing BAR and the RAM the PMM manages, and ends below
 * 0xFEC00000 (the IOAPIC: the LAPIC at 0xFEE00000 and the device MMIO
 * window are above it).
 *
 * Memory BARs are used through the device MMIO window
 * (arch/i386/kernel/mmio.c, uncached); I/O BARs through inb/outb.
 */

/* Address-space limits for a BAR (exclusive). */
#define PCI_MEM_LIMIT 0x100000000ull
#define PCI_IO_LIMIT  0x10000ull

/* Fallback assignment window bounds.  The top is the IOAPIC's address:
 * nothing may be placed at or above it.  The bottom is at least the first
 * MiB (BIOS/VGA) and normally the end of managed RAM. */
#define PCI_ASSIGN_MEM_TOP 0xFEC00000u
#define PCI_ASSIGN_MEM_MIN 0x00100000u
#define PCI_ASSIGN_IO_TOP  0x10000u
#define PCI_ASSIGN_IO_MIN  0x1000u /* 0x0000-0x0fff is the ISA DMA/PIC area */

static bool pci_enabled;
static spinlock_t pci_cfg_lock = SPINLOCK_INIT;

/*
 * Validate one access and produce the dword-aligned address word.  A
 * 4-byte access must be dword aligned, a 2-byte access word aligned; the
 * hardware always moves a dword, and the smaller widths are extracted or
 * merged around it (exactly like the old per-width helpers).
 */
static int config_address(uint32_t bus, uint32_t slot, uint32_t func,
                          uint32_t off, uint32_t width, uint32_t *addr)
{
    uint32_t value;

    if (!pci_enabled || !addr)
        return -1;
    if (width != 1 && width != 2 && width != 4)
        return -1;
    if (off > 0xfffu || off + width > 0x1000u)
        return -1;
    if (width == 4 && (off & 0x3u) != 0)
        return -1;
    if (width == 2 && (off & 0x1u) != 0)
        return -1;

    value = pci_config_address_x86(bus, slot, func, off & ~0x3u);
    if (value == 0)
        return -1;
    *addr = value;
    return 0;
}

int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out)
{
    uint32_t addr, value, irq;

    if (!out)
        return -1;
    if (config_address(bus, slot, func, off, width, &addr) != 0)
        return -1;

    spin_lock_irqsave(&pci_cfg_lock, &irq);
    outl(PCI_CONFIG_ADDRESS, addr);
    value = inl(PCI_CONFIG_DATA);
    spin_unlock_irqrestore(&pci_cfg_lock, irq);

    if (width == 1)
        value = (value >> ((off & 0x3u) * 8)) & 0xffu;
    else if (width == 2)
        value = (value >> ((off & 0x2u) * 8)) & 0xffffu;

    *out = value;
    return 0;
}

int arch_pci_config_write(uint8_t bus, uint8_t slot, uint8_t func,
                          uint16_t off, uint8_t width, uint32_t value)
{
    uint32_t addr, old, irq;

    if (config_address(bus, slot, func, off, width, &addr) != 0)
        return -1;

    spin_lock_irqsave(&pci_cfg_lock, &irq);
    if (width == 4)
    {
        outl(PCI_CONFIG_ADDRESS, addr);
        outl(PCI_CONFIG_DATA, value);
        spin_unlock_irqrestore(&pci_cfg_lock, irq);
        return 0;
    }

    /* Narrow writes are a read-modify-write of the containing dword. */
    outl(PCI_CONFIG_ADDRESS, addr);
    old = inl(PCI_CONFIG_DATA);
    if (width == 2)
    {
        const uint32_t shift = (off & 0x2u) * 8;

        old = (old & ~(0xffffu << shift)) | ((value & 0xffffu) << shift);
    }
    else
    {
        const uint32_t shift = (off & 0x3u) * 8;

        old = (old & ~(0xffu << shift)) | ((value & 0xffu) << shift);
    }
    outl(PCI_CONFIG_DATA, old);
    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    return 0;
}

/* Mechanism #1 latches bit 31 only for a bus the host bridge decodes. */
int arch_pci_bus_present(uint8_t bus)
{
    uint32_t addr, irq;
    int present;

    if (!pci_enabled)
        return 0;
    addr = 0x80000000u | ((uint32_t)bus << 16);
    spin_lock_irqsave(&pci_cfg_lock, &irq);
    outl(PCI_CONFIG_ADDRESS, addr);
    present = (inl(PCI_CONFIG_ADDRESS) & 0x80000000u) != 0;
    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    return present;
}

int arch_pci_init(pci_platform_t *platform)
{
    pci_enabled = false;

    /* Mechanism #1 probe: the address register must latch bit 31. */
    outl(PCI_CONFIG_ADDRESS, 0x80000000u);
    if ((inl(PCI_CONFIG_ADDRESS) & 0x80000000u) == 0)
    {
        console_puts("[--] pci: no configuration mechanism\n");
        return -1;
    }
    pci_enabled = true;

    if (!platform)
        return -1;

    platform->mem_limit = PCI_MEM_LIMIT;
    platform->io_limit = PCI_IO_LIMIT;
    platform->keep_firmware_bars = 1;
    platform->derive_windows = 1;
    platform->bar_hex_fixed = 1;

    /* Managed RAM is not usable for a BAR: the fallback memory window
     * starts above it (and above the first MiB in any case). */
    platform->mem_assign_min = (uint64_t)pmm_max_phys();
    if (platform->mem_assign_min < PCI_ASSIGN_MEM_MIN)
        platform->mem_assign_min = PCI_ASSIGN_MEM_MIN;
    platform->mem_assign_top = PCI_ASSIGN_MEM_TOP;
    platform->io_assign_min = PCI_ASSIGN_IO_MIN;
    platform->io_assign_top = PCI_ASSIGN_IO_TOP;

    return 0;
}
