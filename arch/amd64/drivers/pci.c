// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/pci.h>
#include <arch/io.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <stdbool.h>
#include <stdint.h>

#define PCI_MEM_LIMIT      0x0001000000000000ULL /* 48-bit physical BARs */
#define PCI_IO_LIMIT       0x10000ULL
#define PCI_ASSIGN_MEM_TOP 0xFEC00000u
#define PCI_ASSIGN_MEM_MIN 0x00100000u
#define PCI_ASSIGN_IO_TOP  0x10000u
#define PCI_ASSIGN_IO_MIN  0x1000u

static bool pci_enabled;

static int config_address(uint32_t bus, uint32_t slot, uint32_t func,
                          uint32_t off, uint32_t width, uint32_t *addr)
{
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

    uint32_t value = pci_config_address_x86(bus, slot, func, off & ~0x3u);
    if (value == 0)
        return -1;
    *addr = value;
    return 0;
}

int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out)
{
    uint32_t addr, value;

    if (!out || config_address(bus, slot, func, off, width, &addr) != 0)
        return -1;

    outl(PCI_CONFIG_ADDRESS, addr);
    value = inl(PCI_CONFIG_DATA);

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
    uint32_t addr, old;

    if (config_address(bus, slot, func, off, width, &addr) != 0)
        return -1;

    if (width == 4)
    {
        outl(PCI_CONFIG_ADDRESS, addr);
        outl(PCI_CONFIG_DATA, value);
        return 0;
    }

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
    return 0;
}

int arch_pci_bus_present(uint8_t bus)
{
    if (!pci_enabled)
        return 0;
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16);
    outl(PCI_CONFIG_ADDRESS, addr);
    return (inl(PCI_CONFIG_ADDRESS) & 0x80000000u) != 0;
}

int arch_pci_init(pci_platform_t *platform)
{
    pci_enabled = false;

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

    uint64_t ram_top = (uint64_t)pmm_max_phys();
    if (ram_top > 0xE0000000ULL)
        ram_top = 0xE0000000ULL;
    platform->mem_assign_min = ram_top < PCI_ASSIGN_MEM_MIN ? PCI_ASSIGN_MEM_MIN : ram_top;
    platform->mem_assign_top = PCI_ASSIGN_MEM_TOP;
    platform->io_assign_min = PCI_ASSIGN_IO_MIN;
    platform->io_assign_top = PCI_ASSIGN_IO_TOP;
    return 0;
}
