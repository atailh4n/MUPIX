#include <arch/pci.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/console.h>
#include <kernel/fdt.h>

#include <stddef.h>
#include <string.h>

/*
 * PCIe enumeration over the ECAM described by the device tree.
 *
 * QEMU virt exposes a "pci-host-ecam-generic" host bridge whose ECAM is
 * 256 MiB at 0x30000000 (one 1 MiB region per bus).  Everything below bus
 * 0 is reached through that flat window: config space of bus b, device d,
 * function f, register o lives at
 *
 *     ecam + (b << 20 | d << 15 | f << 12 | (o & 0xfff))
 *
 * The bus-range and the ECAM size from the DTB bound every access
 * (pci_ecam_offset), so a bad coordinate can never leave the mapped
 * window.
 *
 * BARs are discovered with the standard all-ones probe and assigned from
 * the DTB "ranges" windows (32-bit MMIO, 64-bit MMIO, I/O).  The pure
 * helpers for all of that live in arch/pci.h and are host-tested.
 *
 * pci_init() must run before pmm_init(): it maps the ECAM with
 * paging_map_mmio(), which may only extend the boot page-table arena
 * before the PMM reserves it (see arch/riscv64/include/arch/paging.h).
 */

/* ECAM geometry, from the DTB. */
static uint64_t ecam_base;
static uint64_t ecam_size;
static uint32_t ecam_bus_first;
static uint32_t ecam_bus_last;
static int pci_enabled;

/* MMIO / I/O windows from "ranges".  base is the PCI-side address that
 * goes into a BAR; cpu_base is the CPU-side translation (they are equal
 * for the memory windows on QEMU virt, and differ for I/O). */
static pci_window_t mem32_window;
static pci_window_t mem64_window;
static pci_window_t io_window;

static pci_device_t devices[PCI_MAX_DEVICES];
static uint32_t device_count;

static pci_range_t assigned[PCI_MAX_ASSIGNED];
static uint32_t assigned_count;

/* ------------------------------------------------------------------ */
/* Config space access                                                 */
/* ------------------------------------------------------------------ */

static volatile uint8_t *config_ptr(uint32_t bus, uint32_t slot, uint32_t func,
                                   uint32_t off, uint32_t width)
{
    uint64_t offset;

    if (!pci_enabled)
        return NULL;
    if (pci_ecam_offset(bus, slot, func, off, width, ecam_size,
                        ecam_bus_first, ecam_bus_last, &offset) != 0)
        return NULL;
    return (volatile uint8_t *)(uintptr_t)DIRECT_MAP(ecam_base + offset);
}

uint8_t pci_config_read8(uint32_t bus, uint32_t slot, uint32_t func,
                         uint32_t off)
{
    volatile uint8_t *p = config_ptr(bus, slot, func, off, 1);

    return p ? *p : (uint8_t)0xff;
}

uint16_t pci_config_read16(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    volatile uint16_t *p = (volatile uint16_t *)config_ptr(bus, slot, func,
                                                          off, 2);

    return p ? *p : (uint16_t)0xffff;
}

uint32_t pci_config_read32(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    volatile uint32_t *p = (volatile uint32_t *)config_ptr(bus, slot, func,
                                                          off, 4);

    return p ? *p : 0xffffffffu;
}

void pci_config_write16(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint16_t value)
{
    volatile uint16_t *p = (volatile uint16_t *)config_ptr(bus, slot, func,
                                                          off, 2);

    if (p)
        *p = value;
}

void pci_config_write32(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint32_t value)
{
    volatile uint32_t *p = (volatile uint32_t *)config_ptr(bus, slot, func,
                                                          off, 4);

    if (p)
        *p = value;
}

/* ------------------------------------------------------------------ */
/* Device tree discovery                                               */
/* ------------------------------------------------------------------ */

/* Record every PCI window of "ranges": child PCI address -> parent CPU
 * address.  The first window of each kind (I/O, 32-bit, 64-bit MMIO) is
 * kept; a node with several windows of the same kind is not something
 * QEMU or the PCI binding produces. */
static void parse_ranges(const void *prop, uint32_t len, uint32_t child_cells,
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
        pci_window_t *win;

        if (size == 0)
            continue;

        switch (space)
        {
        case 0x1: /* I/O space */
            win = &io_window;
            break;
        case 0x2: /* 32-bit memory */
            win = &mem32_window;
            break;
        case 0x3: /* 64-bit memory */
            win = &mem64_window;
            break;
        default: /* 0x0: config space (the ECAM itself), reserved */
            continue;
        }

        if (win->size != 0)
            continue;
        win->base = child;
        win->size = size;
        win->next = child;
        win->cpu_base = parent;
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

static int parse_ecam_node(void)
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
    parse_ranges(prop, len, child_cells, child_size_cells, addr_cells);

    console_puts("[PCI] ECAM ");
    console_puthex(ecam_base);
    console_puts("+");
    console_puthex(ecam_size);
    console_puts(", bus ");
    console_putdec64(ecam_bus_first);
    console_puts("-");
    console_putdec64(ecam_bus_last);
    console_putc('\n');
    print_window("MMIO32", &mem32_window);
    print_window("MMIO64", &mem64_window);
    print_window("IO", &io_window);
    if (mem32_window.size == 0 && mem64_window.size == 0)
        console_puts("[PCI] no memory window: BARs will not be assigned\n");

    return 0;

bad:
    console_puts("[--] pci: invalid ECAM node\n");
    return -1;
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

    /* A device may report a non-contiguous mask; only a power of two
     * describes a real BAR. */
    if (size < PCI_BAR_MIN_SIZE || !pci_is_power_of_two(size))
        size = 0;

    *is_io_out = is_io;
    *is_64_out = is_64;
    return size;
}

static int assign_bar(uint32_t bus, uint32_t slot, uint32_t func,
                      uint32_t index, uint64_t size, uint8_t is_io,
                      uint8_t is_64, uint32_t orig, uint64_t *addr_out)
{
    pci_window_t *win;
    uint64_t addr;
    uint32_t value;

    if (is_io)
        win = &io_window;
    else if (is_64 && mem64_window.size != 0)
        win = &mem64_window;
    else
        win = &mem32_window;

    if (win->size == 0)
        return -1;
    if (pci_window_alloc(win, size, assigned, assigned_count, &addr) != 0)
        return -1;
    /* A 32-bit BAR cannot hold an address above 4 GiB. */
    if (!is_64 && addr > 0xffffffffull)
        return -1;
    /* Address 0 is not usable: it is indistinguishable from "no BAR",
     * and the first I/O window on QEMU virt starts there.  Skip it (the
     * next power-of-two aligned address is the BAR size). */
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

    if (assigned_count < PCI_MAX_ASSIGNED)
    {
        assigned[assigned_count].base = addr;
        assigned[assigned_count].size = size;
        assigned_count++;
    }
    *addr_out = addr;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Enumeration                                                         */
/* ------------------------------------------------------------------ */

static void put_hex(uint64_t value, uint32_t digits)
{
    static const char hex[] = "0123456789abcdef";

    for (uint32_t i = digits; i > 0; i--)
        console_putc(hex[(value >> ((i - 1) * 4)) & 0xfu]);
}

static void print_device(const pci_device_t *dev)
{
    console_puts("[PCI] ");
    put_hex(dev->bus, 2);
    console_putc(':');
    put_hex(dev->slot, 2);
    console_putc('.');
    console_putc((char)('0' + dev->func));
    console_putc(' ');
    put_hex(dev->vendor, 4);
    console_putc(':');
    put_hex(dev->device, 4);
    console_puts(" class ");
    put_hex(dev->class_code, 2);
    console_putc('.');
    put_hex(dev->subclass, 2);

    for (uint32_t i = 0; i < 6; i++)
    {
        if (dev->bar[i].size == 0)
            continue;
        console_puts(" BAR");
        console_putdec64(i);
        console_puts(dev->bar[i].is_io ? " io " : " mem ");
        if (dev->bar[i].is_64bit)
            console_puts("64 ");
        if (dev->bar[i].base != 0)
            console_puthex(dev->bar[i].base);
        else
            console_puts("unassigned");
        console_putc('+');
        console_puthex(dev->bar[i].size);
    }
    console_putc('\n');
}

static void add_function(uint32_t bus, uint32_t slot, uint32_t func)
{
    pci_device_t *dev;
    uint32_t id, classrev, bar_count;
    uint16_t command;
    int have_mem = 0, have_io = 0;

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
        uint64_t size, addr;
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

        if (assign_bar(bus, slot, func, i, size, is_io, is_64, orig,
                       &addr) == 0)
        {
            dev->bar[i].base = addr;
            if (is_io)
                have_io = 1;
            else
                have_mem = 1;
        }
    }

    if (have_mem || have_io)
    {
        uint16_t cmd = (uint16_t)(command &
                                 ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY));

        if (have_mem)
            cmd |= PCI_COMMAND_MEMORY;
        if (have_io)
            cmd |= PCI_COMMAND_IO;
        cmd |= PCI_COMMAND_BUS_MASTER;
        pci_config_write16(bus, slot, func, PCI_COMMAND, cmd);
    }
    else
    {
        /* Nothing assigned: leave the device as we found it. */
        pci_config_write16(bus, slot, func, PCI_COMMAND, command);
    }

    print_device(dev);
    device_count++;
}

static void scan_bus(uint32_t bus)
{
    for (uint32_t slot = 0; slot < 32; slot++)
    {
        uint8_t header;
        uint16_t vendor = pci_config_read16(bus, slot, 0, PCI_VENDOR_ID);

        if (vendor == PCI_VENDOR_NONE)
            continue;

        /* Function 0 decides whether the slot is multi-function. */
        header = pci_config_read8(bus, slot, 0, PCI_HEADER_TYPE);
        add_function(bus, slot, 0);

        if (!pci_header_multifunction(header))
            continue;
        for (uint32_t fn = 1; fn < 8; fn++)
        {
            if (pci_config_read16(bus, slot, fn, PCI_VENDOR_ID) !=
                PCI_VENDOR_NONE)
                add_function(bus, slot, fn);
        }
    }
}

int pci_init(void)
{
    device_count = 0;
    assigned_count = 0;
    pci_enabled = 0;
    memset(&mem32_window, 0, sizeof(mem32_window));
    memset(&mem64_window, 0, sizeof(mem64_window));
    memset(&io_window, 0, sizeof(io_window));

    if (parse_ecam_node() != 0)
        return 0;

    /* The ECAM is device memory: map it into the direct map before the
     * first config access.  Legal only before pmm_init() (paging.h). */
    paging_map_mmio(ecam_base, ecam_size);
    pci_enabled = 1;

    for (uint32_t bus = ecam_bus_first; bus <= ecam_bus_last; bus++)
        scan_bus(bus);

    if (device_count == 0)
    {
        console_puts("[--] pci: none\n");
    }
    else
    {
        console_puts("[OK] pci: ");
        console_putdec64(device_count);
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
