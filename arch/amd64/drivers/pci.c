// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/pci.h>
#include <arch/acpi.h>
#include <arch/io.h>
#include <arch/mmio.h>
#include <arch/paging.h>
#include <arch/spinlock.h>
#include <kernel/acpi_mcfg.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PCI_MEM_LIMIT      0x0001000000000000ULL /* 48-bit physical BARs */
#define PCI_IO_LIMIT       0x10000ULL
#define PCI_ASSIGN_MEM_TOP 0xFEC00000u
#define PCI_ASSIGN_MEM_MIN 0x00100000u
#define PCI_ASSIGN_IO_TOP  0x10000u
#define PCI_ASSIGN_IO_MIN  0x1000u

static bool pci_io_enabled;
static bool pci_ecam_enabled;
static struct mcfg_info pci_mcfg;
static volatile uint8_t *ecam_window;
static uint64_t ecam_phys_base;   /* MCFG base, for windowed addressing */
static int ecam_windowed;        /* the whole MCFG range is mapped once */
static uint64_t ecam_pte_flags;
static spinlock_t pci_cfg_lock = SPINLOCK_INIT;

static int config_offset_ok(uint16_t off, uint8_t width)
{
    if (width != 1 && width != 2 && width != 4)
        return 0;
    if (off > 0xfffu || (uint32_t)off + width > 0x1000u)
        return 0;
    if ((off & (width - 1u)) != 0)
        return 0;
    return 1;
}

/*
 * Fast path: the whole MCFG range was mapped once at init, so a config
 * access is a plain load/store, no page-table update and no TLB work.
 * Returns NULL when the range is not windowed (the slow remap path below).
 */
static volatile uint8_t *ecam_direct(uint8_t bus, uint8_t slot, uint8_t func,
                                    uint16_t off)
{
    uint64_t func_phys = 0;

    if (!ecam_windowed || !ecam_window)
        return NULL;
    if (mcfg_ecam_phys(&pci_mcfg, 0, bus, slot, func, &func_phys) != 0)
        return NULL;
    if (func_phys < ecam_phys_base)
        return NULL;
    return ecam_window + (func_phys - ecam_phys_base) + off;
}

static int ecam_read(uint8_t bus, uint8_t slot, uint8_t func,
                     uint16_t off, uint8_t width, uint32_t *out)
{
    uint64_t func_phys = 0;

    volatile uint8_t *direct = ecam_direct(bus, slot, func, off);
    if (direct)
    {
        if (width == 1)
            *out = *direct;
        else if (width == 2)
            *out = *(volatile uint16_t *)direct;
        else
            *out = *(volatile uint32_t *)direct;
        return 0;
    }

    if (!pci_ecam_enabled || !ecam_window)
        return -1;
    if (mcfg_ecam_phys(&pci_mcfg, 0, bus, slot, func, &func_phys) != 0)
        return -1;

    uint32_t irq;
    spin_lock_irqsave(&pci_cfg_lock, &irq);

    if (paging_map_kernel_page((uint64_t)(uintptr_t)ecam_window, func_phys,
                               ecam_pte_flags) < 0)
    {
        spin_unlock_irqrestore(&pci_cfg_lock, irq);
        return -1;
    }

    volatile uint8_t *p = ecam_window + off;
    uint32_t val = 0;
    if (width == 1)
        val = *p;
    else if (width == 2)
        val = *(volatile uint16_t *)p;
    else
        val = *(volatile uint32_t *)p;

    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    *out = val;
    return 0;
}

static int ecam_write(uint8_t bus, uint8_t slot, uint8_t func,
                      uint16_t off, uint8_t width, uint32_t value)
{
    uint64_t func_phys = 0;

    volatile uint8_t *direct = ecam_direct(bus, slot, func, off);
    if (direct)
    {
        if (width == 1)
            *direct = (uint8_t)value;
        else if (width == 2)
            *(volatile uint16_t *)direct = (uint16_t)value;
        else
            *(volatile uint32_t *)direct = value;
        return 0;
    }

    if (!pci_ecam_enabled || !ecam_window)
        return -1;
    if (mcfg_ecam_phys(&pci_mcfg, 0, bus, slot, func, &func_phys) != 0)
        return -1;

    uint32_t irq;
    spin_lock_irqsave(&pci_cfg_lock, &irq);

    if (paging_map_kernel_page((uint64_t)(uintptr_t)ecam_window, func_phys,
                               ecam_pte_flags) < 0)
    {
        spin_unlock_irqrestore(&pci_cfg_lock, irq);
        return -1;
    }

    volatile uint8_t *p = ecam_window + off;
    if (width == 1)
        *p = (uint8_t)value;
    else if (width == 2)
        *(volatile uint16_t *)p = (uint16_t)value;
    else
        *(volatile uint32_t *)p = value;

    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    return 0;
}

int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out)
{
    if (!out || !config_offset_ok(off, width))
        return -1;

    if (pci_ecam_enabled && ecam_read(bus, slot, func, off, width, out) == 0)
        return 0;

    if (!pci_io_enabled || off > 0xffu)
        return -1;

    const uint32_t addr = pci_config_address_x86(bus, slot, func,
                                                 (uint32_t)off & ~0x3u);
    if (addr == 0)
        return -1;

    uint32_t irq;
    spin_lock_irqsave(&pci_cfg_lock, &irq);
    outl(PCI_CONFIG_ADDRESS, addr);
    uint32_t value = inl(PCI_CONFIG_DATA);
    spin_unlock_irqrestore(&pci_cfg_lock, irq);

    if (width == 1)
        value = (value >> ((off & 0x3u) * 8u)) & 0xffu;
    else if (width == 2)
        value = (value >> ((off & 0x2u) * 8u)) & 0xffffu;

    *out = value;
    return 0;
}

int arch_pci_config_write(uint8_t bus, uint8_t slot, uint8_t func,
                          uint16_t off, uint8_t width, uint32_t value)
{
    if (!config_offset_ok(off, width))
        return -1;

    if (pci_ecam_enabled && ecam_write(bus, slot, func, off, width, value) == 0)
        return 0;

    if (!pci_io_enabled || off > 0xffu)
        return -1;

    const uint32_t addr = pci_config_address_x86(bus, slot, func,
                                                 (uint32_t)off & ~0x3u);
    if (addr == 0)
        return -1;

    uint32_t irq;
    spin_lock_irqsave(&pci_cfg_lock, &irq);
    if (width == 4)
    {
        outl(PCI_CONFIG_ADDRESS, addr);
        outl(PCI_CONFIG_DATA, value);
    }
    else
    {
        outl(PCI_CONFIG_ADDRESS, addr);
        uint32_t old = inl(PCI_CONFIG_DATA);
        if (width == 2)
        {
            const uint32_t shift = (off & 0x2u) * 8u;
            old = (old & ~(0xffffu << shift)) | ((value & 0xffffu) << shift);
        }
        else
        {
            const uint32_t shift = (off & 0x3u) * 8u;
            old = (old & ~(0xffu << shift)) | ((value & 0xffu) << shift);
        }
        outl(PCI_CONFIG_DATA, old);
    }
    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    return 0;
}

int arch_pci_bus_present(uint8_t bus)
{
    /*
     * With ECAM the MCFG bus range is the only valid window.  Falling back
     * to the legacy port probe would scan buses the firmware never
     * described, and the config accessor would then read ECAM addresses
     * outside the mapped range (a hard freeze on real chipsets).
     */
    if (pci_ecam_enabled)
        return mcfg_find_bus(&pci_mcfg, 0, bus) != NULL;
    if (!pci_io_enabled)
        return 0;

    uint32_t irq;
    spin_lock_irqsave(&pci_cfg_lock, &irq);
    const uint32_t addr = 0x80000000u | ((uint32_t)bus << 16);
    outl(PCI_CONFIG_ADDRESS, addr);
    const int present = (inl(PCI_CONFIG_ADDRESS) & 0x80000000u) != 0;
    spin_unlock_irqrestore(&pci_cfg_lock, irq);
    return present;
}

static void probe_acpi_mcfg(void)
{
    pci_ecam_enabled = false;
    ecam_window = NULL;
    memset(&pci_mcfg, 0, sizeof(pci_mcfg));

    if (!acpi_get_info()->present)
        return;

    const uint8_t *mcfg = (const uint8_t *)acpi_find_table("MCFG");
    if (!mcfg)
        return;

    uint32_t len = 0;
    memcpy(&len, mcfg + 4, sizeof(len));

    if (mcfg_parse(mcfg, len, &pci_mcfg) != 0 || pci_mcfg.entry_stored == 0)
        return;

    const struct mcfg_entry *seg0 = NULL;
    for (uint32_t i = 0; i < pci_mcfg.entry_stored; i++)
    {
        if (pci_mcfg.entries[i].segment_group == 0)
        {
            seg0 = &pci_mcfg.entries[i];
            break;
        }
    }
    if (!seg0)
        return;

    /*
     * Reserve a single 4 KiB uncached virtual slot in MMIO_WINDOW_BASE and
     * remap it per PCIe function under pci_cfg_lock.  This gives full 4 KiB
     * extended config space across all 256 buses without consuming 256 MiB
     * of kernel MMIO virtual address space.
     */
    ecam_pte_flags = PTE_PRESENT | PTE_RW | PTE_PCD | PTE_PWT |
                     (paging_nx_enabled() ? PTE_NX : 0ULL);
    ecam_window = (volatile uint8_t *)mmio_map((phys_addr_t)seg0->base_address,
                                               PMM_FRAME_SIZE, "pcie-ecam");
    if (!ecam_window)
        return;

    pci_ecam_enabled = true;
    console_puts("[OK] pci: ECAM 0x");
    console_put_hex(seg0->base_address);
    console_puts(" bus ");
    console_putdec(seg0->start_bus);
    console_putc('-');
    console_putdec(seg0->end_bus);
    console_putc('\n');
}

int arch_pci_init(pci_platform_t *platform)
{
    pci_io_enabled = false;
    pci_ecam_enabled = false;

    probe_acpi_mcfg();

    outl(PCI_CONFIG_ADDRESS, 0x80000000u);
    if ((inl(PCI_CONFIG_ADDRESS) & 0x80000000u) != 0)
        pci_io_enabled = true;

    if (!pci_ecam_enabled && !pci_io_enabled)
    {
        console_puts("[--] pci: no configuration mechanism\n");
        return -1;
    }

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
