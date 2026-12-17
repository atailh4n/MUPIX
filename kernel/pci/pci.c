// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/pci.h>

#include <kernel/console.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * Shared PCI enumeration: device table, BAR sizing and assignment,
 * listing and lookup (kernel/pci.h).
 *
 * The bus walk, header parsing and BAR policy are the same on every
 * architecture.  What stays arch-side (arch/<arch>/drivers/pci.c) is the
 * configuration-space access itself:
 *
 *   i386     mechanism #1: address word to 0xCF8, data through 0xCFC;
 *            a bus exists when bit 31 of the address register latches.
 *   riscv64  ECAM window from the device tree; the bus-range bounds the
 *            walk and the DTB "ranges" supply the BAR windows.
 *
 * BAR policy (both architectures):
 *
 *   - a firmware-assigned BAR is kept when the platform asks for it
 *     (keep_firmware_bars, i386) and the address is non-zero, naturally
 *     aligned, fully inside its address space and not overlapping an
 *     earlier BAR;
 *   - every other BAR is sized with the all-ones probe and placed by
 *     pci_window_alloc() in a window of its kind;
 *   - decode and bus mastering are enabled on each device that ends up
 *     with at least one BAR.
 *
 * The walk visits every bus number once, in order, gated by the arch's
 * present-bus check: bridges are followed implicitly because a bus behind
 * one decodes, and a flat range cannot grow the kernel stack.
 */

static pci_device_t devices[PCI_MAX_DEVICES];
static uint32_t device_count;

static pci_range_t assigned[PCI_MAX_ASSIGNED];
static uint32_t assigned_count;

/* Highest address handed out per kind, for the derived fallback windows. */
static uint64_t mem_top;
static uint64_t io_top;

static pci_platform_t platform;

/* ------------------------------------------------------------------ */
/* Configuration space access                                          */
/* ------------------------------------------------------------------ */

static int config_ok(uint32_t bus, uint32_t slot, uint32_t func,
                     uint32_t off, uint32_t width)
{
    if (bus > 255 || slot > 31 || func > 7)
        return 0;
    if (off > PCI_CONFIG_SPACE_SIZE - 1)
        return 0;
    if (width != 1 && width != 2 && width != 4)
        return 0;
    if (off + width > PCI_CONFIG_SPACE_SIZE)
        return 0;
    return 1;
}

uint32_t pci_config_read32(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    uint32_t value = 0xffffffffu;

    if (!config_ok(bus, slot, func, off, 4))
        return 0xffffffffu;
    if (arch_pci_config_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                             (uint16_t)off, 4, &value) != 0)
        return 0xffffffffu;
    return value;
}

uint16_t pci_config_read16(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    uint32_t value = 0xffffu;

    if (!config_ok(bus, slot, func, off, 2))
        return 0xffffu;
    if (arch_pci_config_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                             (uint16_t)off, 2, &value) != 0)
        return 0xffffu;
    return (uint16_t)value;
}

uint8_t pci_config_read8(uint32_t bus, uint32_t slot, uint32_t func,
                         uint32_t off)
{
    uint32_t value = 0xffu;

    if (!config_ok(bus, slot, func, off, 1))
        return 0xffu;
    if (arch_pci_config_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                             (uint16_t)off, 1, &value) != 0)
        return 0xffu;
    return (uint8_t)value;
}

void pci_config_write32(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint32_t value)
{
    if (!config_ok(bus, slot, func, off, 4))
        return;
    (void)arch_pci_config_write((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                (uint16_t)off, 4, value);
}

void pci_config_write16(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint16_t value)
{
    if (!config_ok(bus, slot, func, off, 2))
        return;
    (void)arch_pci_config_write((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                (uint16_t)off, 2, value);
}

/* ------------------------------------------------------------------ */
/* BAR probing and assignment                                          */
/* ------------------------------------------------------------------ */

/*
 * Size one BAR with the all-ones probe.  The caller has already disabled
 * decode in the command register.  For a 64-bit memory BAR the upper word
 * is probed as a pair (mask_hi); @is_64 is cleared for a BAR 5 pair, which
 * cannot be completed.
 */
static uint64_t probe_bar(uint32_t bus, uint32_t slot, uint32_t func,
                          uint32_t index, uint32_t orig, uint32_t orig_hi,
                          uint32_t bar_count, uint8_t *is_io_out,
                          uint8_t *is_64_out)
{
    uint32_t mask_lo, mask_hi = 0;
    uint8_t is_io = (uint8_t)pci_bar_is_io(orig);
    uint8_t is_64 = (uint8_t)pci_bar_is_64bit(orig);
    uint64_t size;

    if (is_64 && index + 1 >= bar_count)
        is_64 = 0;

    pci_config_write32(bus, slot, func, PCI_BAR(index), 0xffffffffu);
    mask_lo = pci_config_read32(bus, slot, func, PCI_BAR(index));
    if (is_64)
    {
        pci_config_write32(bus, slot, func, PCI_BAR(index + 1), 0xffffffffu);
        mask_hi = pci_config_read32(bus, slot, func, PCI_BAR(index + 1));
        pci_config_write32(bus, slot, func, PCI_BAR(index + 1), orig_hi);
    }
    pci_config_write32(bus, slot, func, PCI_BAR(index), orig);

    if (is_io)
        size = pci_bar_size32(mask_lo, 1);
    else if (is_64)
        size = pci_bar_size64(mask_lo, mask_hi);
    else
        size = pci_bar_size32(mask_lo, 0);

    size = pci_bar_size_valid(size);

    *is_io_out = is_io;
    *is_64_out = is_64;
    return size;
}

/* Remember a range so later assignments never overlap it. */
static void take_range(uint64_t base, uint64_t size, uint8_t is_io)
{
    if (assigned_count < PCI_MAX_ASSIGNED)
    {
        assigned[assigned_count].base = base;
        assigned[assigned_count].size = size;
        assigned_count++;
    }
    if (is_io)
    {
        if (base + size > io_top)
            io_top = base + size;
    }
    else if (base + size > mem_top)
    {
        mem_top = base + size;
    }
}

/* Keep the address the firmware programmed, if it is usable. */
static void take_firmware_bar(uint32_t index, uint32_t orig, uint32_t orig_hi,
                              uint64_t size, uint8_t is_io, uint8_t is_64,
                              pci_device_t *dev)
{
    uint64_t base = is_io ? (orig & ~0x3u) : (orig & ~0xfu);
    const uint64_t limit = is_io ? platform.io_limit : platform.mem_limit;

    if (is_64)
        base |= (uint64_t)orig_hi << 32;

    /* A 32-bit machine has no PAE: anything above 4 GiB is unreachable
     * from the CPU even though the (64-bit) BAR could hold it. */
    if (base > 0xffffffffu)
        return;

    if (!pci_bar_addr_ok(base, size, limit))
        return;
    if (pci_range_overlaps(assigned, assigned_count, base, size))
        return;

    dev->bar[index].base = base;
    take_range(base, size, is_io);
}

/*
 * Program a BAR that is unassigned (or unusable) from a window.  The
 * read-back check rejects a device that does not decode what it advertised
 * in the size probe.
 */
static int assign_bar(uint32_t bus, uint32_t slot, uint32_t func,
                      uint32_t index, uint64_t size, uint8_t is_io,
                      uint8_t is_64, uint32_t orig, uint64_t *addr_out)
{
    int wi = pci_window_for_bar(platform.windows, platform.window_count,
                                is_io, is_64);
    pci_window_t *win;
    uint64_t addr;
    uint32_t value;

    if (wi < 0)
        return -1;
    win = &platform.windows[wi].win;

    if (pci_window_alloc(win, size, assigned, assigned_count, &addr) != 0)
        return -1;
    /* A 32-bit BAR cannot hold an address above 4 GiB. */
    if (!is_64 && addr > 0xffffffffull)
        return -1;
    /* Address 0 is not usable: it is indistinguishable from "no BAR", and
     * an I/O window may start there.  Skip it once (the next
     * power-of-two aligned address is the BAR size). */
    if (addr == 0)
    {
        if (pci_window_alloc(win, size, assigned, assigned_count, &addr) != 0)
            return -1;
        if (addr == 0)
            return -1;
    }

    value = is_io ? ((uint32_t)addr & ~0x3u) | (orig & 0x3u)
                  : ((uint32_t)addr & ~0xfu) | (orig & 0xfu);
    pci_config_write32(bus, slot, func, PCI_BAR(index), value);
    if (is_64)
        pci_config_write32(bus, slot, func, PCI_BAR(index + 1),
                           (uint32_t)(addr >> 32));

    /* Read back: a BAR that does not hold the address is not usable. */
    if (pci_config_read32(bus, slot, func, PCI_BAR(index)) != value)
        return -1;
    if (is_64 && pci_config_read32(bus, slot, func, PCI_BAR(index + 1)) !=
                     (uint32_t)(addr >> 32))
        return -1;

    take_range(addr, size, is_io);
    *addr_out = addr;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Enumeration                                                         */
/* ------------------------------------------------------------------ */

static void put_hex_padded(uint64_t value, uint32_t digits)
{
    static const char hex[] = "0123456789abcdef";

    for (uint32_t i = digits; i > 0; i--)
        console_putc(hex[(value >> ((i - 1) * 4)) & 0xfu]);
}

/* The riscv64 boot transcripts use the arch console's 0x-prefixed,
 * minimal-width hex; i386 pads to 8 digits. */
static void put_bar_hex(uint64_t value)
{
    if (platform.bar_hex_fixed)
    {
        put_hex_padded(value, 8);
        return;
    }

    static const char hex[] = "0123456789abcdef";
    char buf[16];
    int i = 0;

    console_puts("0x");
    if (value == 0)
    {
        console_putc('0');
        return;
    }
    while (value && i < (int)sizeof(buf))
    {
        buf[i++] = hex[value & 0xfu];
        value >>= 4;
    }
    while (i > 0)
        console_putc(buf[--i]);
}

static void print_device(const pci_device_t *dev)
{
    console_puts("[PCI] ");
    put_hex_padded(dev->bus, 2);
    console_putc(':');
    put_hex_padded(dev->slot, 2);
    console_putc('.');
    console_putc((char)('0' + dev->func));
    console_putc(' ');
    put_hex_padded(dev->vendor, 4);
    console_putc(':');
    put_hex_padded(dev->device, 4);
    console_puts(" class ");
    put_hex_padded(dev->class_code, 2);
    console_putc('.');
    put_hex_padded(dev->subclass, 2);

    for (uint32_t i = 0; i < 6; i++)
    {
        if (dev->bar[i].size == 0)
            continue;
        console_puts(" BAR");
        console_putdec(i);
        console_puts(dev->bar[i].is_io ? " io " : " mem ");
        if (dev->bar[i].is_64bit)
            console_puts("64 ");
        if (dev->bar[i].base != 0)
            put_bar_hex(dev->bar[i].base);
        else
            console_puts("unassigned");
        console_putc('+');
        put_bar_hex(dev->bar[i].size);
    }
    console_putc('\n');
}

/*
 * Record one function: identity, BAR sizes, firmware addresses, and enable
 * decode.  Unassigned BARs are left for assign_all_bars() once every
 * firmware address is known (a derived fallback window starts above them).
 */
static void add_function(uint32_t bus, uint32_t slot, uint32_t func)
{
    pci_device_t *dev;
    uint32_t id, classrev, bar_count;
    uint16_t command;

    if (device_count >= PCI_MAX_DEVICES)
        return;

    dev = &devices[device_count];
    memset(dev, 0, sizeof(*dev));

    id = pci_config_read32(bus, slot, func, PCI_VENDOR_ID);
    classrev = pci_config_read32(bus, slot, func, PCI_CLASS_REVISION);
    dev->vendor = (uint16_t)id;
    dev->device = (uint16_t)(id >> 16);
    dev->bus = (uint8_t)bus;
    dev->slot = (uint8_t)slot;
    dev->func = (uint8_t)func;
    dev->class_code = (uint8_t)(classrev >> 24);
    dev->subclass = (uint8_t)(classrev >> 16);
    dev->prog_if = (uint8_t)(classrev >> 8);
    dev->header_type = pci_config_read8(bus, slot, func, PCI_HEADER_TYPE);

    /* Decode off while the BARs are flipped to all ones. */
    command = pci_config_read16(bus, slot, func, PCI_COMMAND);
    pci_config_write16(bus, slot, func, PCI_COMMAND, 0);

    bar_count = pci_header_bar_count(dev->header_type);
    for (uint32_t i = 0; i < bar_count && i < 6; i++)
    {
        uint32_t orig, orig_hi = 0;
        uint64_t size;
        uint8_t is_io, is_64;

        /* Upper half of a 64-bit pair: already consumed with its low
         * word, and never probed as a BAR of its own. */
        if (i > 0 && dev->bar[i - 1].is_64bit && dev->bar[i - 1].size != 0)
            continue;

        orig = pci_config_read32(bus, slot, func, PCI_BAR(i));
        if (pci_bar_is_64bit(orig) && i + 1 < bar_count)
            orig_hi = pci_config_read32(bus, slot, func, PCI_BAR(i + 1));

        size = probe_bar(bus, slot, func, i, orig, orig_hi, bar_count,
                         &is_io, &is_64);
        if (size == 0)
            continue;

        dev->bar[i].size = size;
        dev->bar[i].is_io = is_io;
        dev->bar[i].is_64bit = is_64;

        /* Keep the firmware address when the platform asks for it and it
         * is usable; otherwise the BAR stays 0 and assign_all_bars()
         * places it later. */
        if (platform.keep_firmware_bars)
            take_firmware_bar(i, orig, orig_hi, size, is_io, is_64, dev);
    }

    /* Decode is enabled again in assign_all_bars() after the deferred
     * assignment, so an unassigned BAR cannot respond at address 0. */
    pci_config_write16(bus, slot, func, PCI_COMMAND, command);

    device_count++;
}

/* Scan one bus: every slot's function 0, then the other functions of a
 * multifunction slot. */
static void scan_bus(uint32_t bus)
{
    for (uint32_t slot = 0; slot < 32; slot++)
    {
        uint8_t header;
        uint8_t functions = 1;

        if (pci_config_read16(bus, slot, 0, PCI_VENDOR_ID) == PCI_VENDOR_NONE)
            continue;

        /* Function 0 decides whether the slot is multi-function. */
        header = pci_config_read8(bus, slot, 0, PCI_HEADER_TYPE);
        if (pci_header_multifunction(header))
            functions = 8;

        for (uint32_t fn = 0; fn < functions; fn++)
        {
            if (fn > 0 &&
                pci_config_read16(bus, slot, fn, PCI_VENDOR_ID) ==
                    PCI_VENDOR_NONE)
                continue;

            add_function(bus, slot, fn);
        }
    }
}

/*
 * Build the fallback windows once every firmware BAR is known: start above
 * the highest existing BAR (and above managed RAM for memory), stop below
 * the IOAPIC / end of I/O space.
 *
 * This is deliberately conservative: a platform whose firmware left a BAR
 * unassigned and whose MMIO space is packed up to the top gets no
 * assignment (the BAR stays 0 and is printed as unassigned) rather than a
 * guess that might land on RAM or on the LAPIC.
 */
static void windows_init(void)
{
    uint64_t mem_base, io_base;
    pci_window_spec_t *mem, *io;

    if (!platform.derive_windows)
        return;

    mem_base = mem_top;
    if (mem_base < platform.mem_assign_min)
        mem_base = platform.mem_assign_min;
    mem_base = pci_align_up(mem_base, 0x1000);

    io_base = io_top;
    if (io_base < platform.io_assign_min)
        io_base = platform.io_assign_min;
    io_base = pci_align_up(io_base, 0x1000);

    platform.window_count = 0;

    mem = &platform.windows[platform.window_count++];
    memset(mem, 0, sizeof(*mem));
    mem->win.base = mem_base;
    mem->win.size = mem_base < platform.mem_assign_top
                        ? platform.mem_assign_top - mem_base
                        : 0;
    mem->win.next = mem_base;
    mem->win.cpu_base = mem_base;
    mem->is_io = 0;
    mem->is_64bit = 0;

    io = &platform.windows[platform.window_count++];
    memset(io, 0, sizeof(*io));
    io->win.base = io_base;
    io->win.size =
        io_base < platform.io_assign_top ? platform.io_assign_top - io_base : 0;
    io->win.next = io_base;
    io->win.cpu_base = io_base;
    io->is_io = 1;
    io->is_64bit = 0;
}

/* Second pass: assign the BARs left unusable, then enable memory/I-O
 * decode and bus mastering on every device that has one. */
static void assign_all_bars(void)
{
    for (uint32_t d = 0; d < device_count; d++)
    {
        pci_device_t *dev = &devices[d];
        uint16_t command;
        int have_mem = 0, have_io = 0;

        for (uint32_t i = 0; i < 6; i++)
        {
            uint64_t addr;

            if (dev->bar[i].size == 0 || dev->bar[i].base != 0)
            {
                if (dev->bar[i].size != 0)
                {
                    if (dev->bar[i].is_io)
                        have_io = 1;
                    else
                        have_mem = 1;
                }
                continue;
            }
            if (assign_bar(dev->bus, dev->slot, dev->func, i,
                           dev->bar[i].size, dev->bar[i].is_io,
                           dev->bar[i].is_64bit,
                           pci_config_read32(dev->bus, dev->slot, dev->func,
                                             PCI_BAR(i)),
                           &addr) != 0)
                continue;

            dev->bar[i].base = addr;
            if (dev->bar[i].is_io)
                have_io = 1;
            else
                have_mem = 1;
        }

        command = pci_config_read16(dev->bus, dev->slot, dev->func,
                                    PCI_COMMAND);
        command &= (uint16_t)~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
        if (have_mem)
            command |= PCI_COMMAND_MEMORY;
        if (have_io)
            command |= PCI_COMMAND_IO;
        if (have_mem || have_io)
            command |= PCI_COMMAND_BUS_MASTER;
        pci_config_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND,
                           command);
    }
}

int pci_init(void)
{
    device_count = 0;
    assigned_count = 0;
    mem_top = 0;
    io_top = 0;
    memset(&platform, 0, sizeof(platform));

    /* The arch probes its configuration mechanism, prints the reason when
     * there is none, and fills the platform description (windows, BAR
     * policy).  Without PCI the boot continues with an empty table. */
    if (arch_pci_init(&platform) != 0)
        return 0;

    for (uint32_t bus = 0; bus < 256; bus++)
    {
        if (!arch_pci_bus_present((uint8_t)bus))
            continue;
        scan_bus(bus);
    }

    windows_init();
    assign_all_bars();

    /* Only now is every BAR final: the listing shows what was kept from
     * the firmware and what was placed by the fallback assignment. */
    for (uint32_t i = 0; i < device_count; i++)
        print_device(&devices[i]);

    if (device_count == 0)
    {
        console_puts("[--] pci: none\n");
    }
    else
    {
        console_puts("[OK] pci: ");
        console_putdec(device_count);
        console_puts(" device(s)\n");
    }
    return (int)device_count;
}

int pci_find_device(uint16_t vendor, uint16_t device, pci_device_t *out)
{
    for (uint32_t i = 0; i < device_count; i++)
    {
        if (devices[i].vendor == vendor && devices[i].device == device)
        {
            if (out)
                *out = devices[i];
            return 0;
        }
    }
    return -1;
}

const pci_device_t *pci_first(void)
{
    return device_count != 0 ? &devices[0] : NULL;
}

const pci_device_t *pci_next(const pci_device_t *dev)
{
    uintptr_t index;

    if (!dev)
        return NULL;
    index = (uintptr_t)((const uint8_t *)dev - (const uint8_t *)devices);
    if (index % sizeof(devices[0]) != 0)
        return NULL;
    index /= sizeof(devices[0]);
    if (index + 1 >= device_count)
        return NULL;
    return &devices[index + 1];
}
