// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/pci.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/console.h>
#include <kernel/fdt.h>

#include <stddef.h>
#include <string.h>

/*
 * PCIe configuration space on riscv64 over the ECAM described by the
 * device tree.
 *
 * QEMU virt exposes a "pci-host-ecam-generic" host bridge whose ECAM is
 * 256 MiB at 0x30000000 (one 1 MiB region per bus).  Config space of bus
 * b, device d, function f, register o lives at
 *
 *     ecam + (b << 20 | d << 15 | f << 12 | (o & 0xfff))
 *
 * The bus-range and the ECAM size from the DTB bound every access
 * (pci_ecam_offset), so a bad coordinate can never leave the mapped
 * window.
 *
 * This file keeps only the ECAM accessors, the device-tree discovery and
 * the platform description; the bus walk, BAR sizing/assignment and
 * listing are shared (kernel/pci/pci.c).  BAR windows come from the DTB
 * "ranges" (32-bit MMIO, 64-bit MMIO, I/O) and are handed to the shared
 * allocator.
 *
 * arch_pci_init() must run before pmm_init(): it maps the ECAM with
 * paging_map_mmio(), which may only extend the boot page-table arena
 * before the PMM reserves it (see arch/riscv64/include/arch/paging.h).
 */

/* ECAM geometry, from the DTB. */
static uint64_t ecam_base;
static uint64_t ecam_size;
static uint32_t ecam_bus_first;
static uint32_t ecam_bus_last;
static int pci_enabled;

/* Window indices in pci_platform_t::windows. */
#define WIN_IO    0u
#define WIN_MEM32 1u
#define WIN_MEM64 2u

/* ------------------------------------------------------------------ */
/* Config space access                                                 */
/* ------------------------------------------------------------------ */

static volatile uint8_t *config_ptr(uint8_t bus, uint8_t slot, uint8_t func,
                                   uint16_t off, uint8_t width)
{
    uint64_t offset;

    if (!pci_enabled)
        return NULL;
    if (pci_ecam_offset(bus, slot, func, off, width, ecam_size,
                        ecam_bus_first, ecam_bus_last, &offset) != 0)
        return NULL;
    return (volatile uint8_t *)(uintptr_t)DIRECT_MAP(ecam_base + offset);
}

int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out)
{
    volatile uint8_t *p = config_ptr(bus, slot, func, off, width);

    if (!p || !out)
        return -1;

    switch (width)
    {
    case 1:
        *out = *p;
        break;
    case 2:
        *out = *(volatile uint16_t *)p;
        break;
    case 4:
        *out = *(volatile uint32_t *)p;
        break;
    default:
        return -1;
    }
    return 0;
}

int arch_pci_config_write(uint8_t bus, uint8_t slot, uint8_t func,
                          uint16_t off, uint8_t width, uint32_t value)
{
    volatile uint8_t *p = config_ptr(bus, slot, func, off, width);

    if (!p)
        return -1;

    switch (width)
    {
    case 1:
        *p = (uint8_t)value;
        break;
    case 2:
        *(volatile uint16_t *)p = (uint16_t)value;
        break;
    case 4:
        *(volatile uint32_t *)p = value;
        break;
    default:
        return -1;
    }
    return 0;
}

int arch_pci_bus_present(uint8_t bus)
{
    return pci_enabled && bus >= ecam_bus_first && bus <= ecam_bus_last;
}

/* ------------------------------------------------------------------ */
/* Device tree discovery                                               */
/* ------------------------------------------------------------------ */

/*
 * Record every PCI window of "ranges": child PCI address -> parent CPU
 * address.  The first window of each kind (I/O, 32-bit, 64-bit MMIO) is
 * kept; a node with several windows of the same kind is not something
 * QEMU or the PCI binding produces.
 */
static void parse_ranges(pci_platform_t *platform, const void *prop,
                         uint32_t len, uint32_t child_cells,
                         uint32_t child_size_cells, uint32_t parent_cells)
{
    const uint32_t entry = child_cells + parent_cells + child_size_cells;

    if (!prop || entry == 0)
        return;

    for (uint32_t i = 0; i + entry <= len / 4; i += entry)
    {
        uint32_t phys_hi = fdt_read_bits32(prop, i);
        uint32_t space = (phys_hi >> 24) & 0x3u;
        uint64_t child = fdt_read_cells(prop, i + 1, child_cells - 1);
        uint64_t parent = fdt_read_cells(prop, i + child_cells, parent_cells);
        uint64_t size = fdt_read_cells(prop, i + child_cells + parent_cells,
                                      child_size_cells);
        pci_window_spec_t *spec;

        if (size == 0)
            continue;

        switch (space)
        {
        case 0x1: /* I/O space */
            spec = &platform->windows[WIN_IO];
            break;
        case 0x2: /* 32-bit memory */
            spec = &platform->windows[WIN_MEM32];
            break;
        case 0x3: /* 64-bit memory */
            spec = &platform->windows[WIN_MEM64];
            break;
        default: /* 0x0: config space (the ECAM itself), reserved */
            continue;
        }

        if (spec->win.size != 0)
            continue;
        spec->win.base = child;
        spec->win.size = size;
        spec->win.next = child;
        spec->win.cpu_base = parent;
        spec->is_io = (uint8_t)(space == 0x1);
        spec->is_64bit = (uint8_t)(space == 0x3);
        if (platform->window_count < WIN_MEM64 + 1)
            platform->window_count = (uint32_t)(spec - platform->windows) + 1;
    }
}

static void print_window(const char *name, const pci_window_t *win)
{
    if (win->size == 0)
        return;
    console_puts("[PCI] ");
    console_puts(name);
    console_puts(" ");
    console_puthex(win->base);
    console_puts("+");
    console_puthex(win->size);
    if (win->cpu_base != win->base)
    {
        console_puts(" (cpu ");
        console_puthex(win->cpu_base);
        console_puts(")");
    }
    console_putc('\n');
}

static int parse_ecam_node(pci_platform_t *platform)
{
    uint32_t node, len, addr_cells, size_cells;
    uint32_t child_cells = 3, child_size_cells = 2;
    const void *prop;

    if (fdt_find_compatible("pci-host-ecam-generic", &node) != 0)
    {
        console_puts("[--] pci: no ECAM node\n");
        return -1;
    }

    /* reg is in the root address space (the PCI node is a child of /). */
    fdt_cells(&addr_cells, &size_cells);
    prop = fdt_get_prop(node, "reg", &len);
    if (!prop || len < (addr_cells + size_cells) * 4)
        goto bad;
    ecam_base = fdt_read_cells(prop, 0, addr_cells);
    ecam_size = fdt_read_cells(prop, addr_cells, size_cells);
    if (ecam_base == 0 || ecam_size < (1u << 20))
        goto bad;

    ecam_bus_first = 0;
    ecam_bus_last = 0;
    prop = fdt_get_prop(node, "bus-range", &len);
    if (prop && len >= 8)
    {
        ecam_bus_first = fdt_read_bits32(prop, 0);
        ecam_bus_last = fdt_read_bits32(prop, 1);
    }
    if (ecam_bus_first > ecam_bus_last || ecam_bus_last > 255)
        goto bad;
    /* One 1 MiB ECAM region per bus, indexed by the absolute bus number. */
    if (((uint64_t)ecam_bus_last + 1) << PCI_ECAM_BUS_SHIFT > ecam_size)
        goto bad;

    prop = fdt_get_prop(node, "#address-cells", &len);
    if (prop && len >= 4)
        child_cells = fdt_read_bits32(prop, 0);
    prop = fdt_get_prop(node, "#size-cells", &len);
    if (prop && len >= 4)
        child_size_cells = fdt_read_bits32(prop, 0);
    if (child_cells < 2 || child_cells > 4 ||
        child_size_cells < 1 || child_size_cells > 4)
        goto bad;

    prop = fdt_get_prop(node, "ranges", &len);
    parse_ranges(platform, prop, len, child_cells, child_size_cells,
                 addr_cells);

    console_puts("[PCI] ECAM ");
    console_puthex(ecam_base);
    console_puts("+");
    console_puthex(ecam_size);
    console_puts(", bus ");
    console_putdec64(ecam_bus_first);
    console_puts("-");
    console_putdec64(ecam_bus_last);
    console_putc('\n');
    print_window("MMIO32", &platform->windows[WIN_MEM32].win);
    print_window("MMIO64", &platform->windows[WIN_MEM64].win);
    print_window("IO", &platform->windows[WIN_IO].win);
    if (platform->windows[WIN_MEM32].win.size == 0 &&
        platform->windows[WIN_MEM64].win.size == 0)
        console_puts("[PCI] no memory window: BARs will not be assigned\n");

    return 0;

bad:
    console_puts("[--] pci: invalid ECAM node\n");
    return -1;
}

int arch_pci_init(pci_platform_t *platform)
{
    ecam_base = 0;
    ecam_size = 0;
    ecam_bus_first = 0;
    ecam_bus_last = 0;
    pci_enabled = 0;

    if (!platform)
        return -1;

    memset(platform->windows, 0, sizeof(platform->windows));
    platform->window_count = 0;

    if (parse_ecam_node(platform) != 0)
        return -1;

    /* The ECAM is device memory: map it into the direct map before the
     * first config access.  Legal only before pmm_init() (paging.h). */
    paging_map_mmio(ecam_base, ecam_size);
    pci_enabled = 1;

    platform->mem_limit = 0x100000000ull;
    platform->io_limit = 0x10000ull;
    platform->keep_firmware_bars = 0;
    platform->derive_windows = 0;
    platform->bar_hex_fixed = 0;

    return 0;
}
