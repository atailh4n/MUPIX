#include <arch/pci.h>

#include <arch/io.h>
#include <kernel/console.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * PCI enumeration on i386 with configuration mechanism #1: write the
 * address word (kernel/pci.h: pci_config_address_x86) to port 0xCF8, then
 * move 1/2/4 bytes through port 0xCFC.  A bus that does not exist does
 * not latch bit 31 of the address register, which is how "no PCI" is
 * detected without ever faulting.
 *
 * BAR policy: the firmware (SeaBIOS on QEMU, or the platform ROM) has
 * normally programmed every BAR already, and its choices account for RAM,
 * the VGA/ROM hole and the LAPIC/IOAPIC.  Reassigning blindly would risk
 * moving a working device onto RAM, so:
 *
 *   - a firmware-assigned BAR is kept when it is non-zero, naturally
 *     aligned, fully inside its address space (4 GiB memory, 64 KiB I/O)
 *     and does not overlap an earlier BAR;
 *   - only a BAR that is left unassigned (or unusable) is sized with the
 *     all-ones probe and placed by pci_window_alloc() in a window that
 *     starts above the highest existing BAR of its kind and above the
 *     RAM the PMM manages, and ends below 0xFEC00000 (the IOAPIC: the
 *     LAPIC at 0xFEE00000 and the device MMIO window are above it);
 *   - decode and bus mastering are enabled on each device that ends up
 *     with at least one BAR.
 *
 * Memory BARs are used through the device MMIO window
 * (arch/i386/kernel/mmio.c, uncached); I/O BARs through inb/outb.
 */

/* Address-space limits for a BAR (exclusive). */
#define PCI_MEM_LIMIT 0x100000000ull
#define PCI_IO_LIMIT  0x10000ull

/* Fallback assignment windows.  The top is the IOAPIC's address: nothing
 * may be placed at or above it.  The bottom is at least the first MiB
 * (BIOS/VGA) and normally the end of managed RAM. */
#define PCI_ASSIGN_MEM_TOP 0xFEC00000u
#define PCI_ASSIGN_MEM_MIN 0x00100000u
#define PCI_ASSIGN_IO_TOP  0x10000u
#define PCI_ASSIGN_IO_MIN  0x1000u /* 0x0000-0x0fff is the ISA DMA/PIC area */

/* Secondary bus number register of a PCI-to-PCI bridge header. */
#define PCI_BRIDGE_SECONDARY_BUS 0x19

static pci_device_t devices[PCI_MAX_DEVICES];
static uint32_t device_count;

static pci_range_t assigned[PCI_MAX_ASSIGNED];
static uint32_t assigned_count;

/* Highest address handed out per kind, for the fallback windows. */
static uint64_t mem_top;
static uint64_t io_top;

static pci_window_t mem_window;
static pci_window_t io_window;

static bool pci_enabled;

/* ------------------------------------------------------------------ */
/* Configuration space access                                          */
/* ------------------------------------------------------------------ */

static uint32_t config_address(uint32_t bus, uint32_t slot, uint32_t func,
                               uint32_t off)
{
    return pci_config_address_x86(bus, slot, func, off);
}

/* Does this bus exist?  Mechanism #1 latches bit 31 only for a bus the
 * host bridge actually decodes. */
static bool bus_present(uint32_t bus)
{
    uint32_t addr;

    if (!pci_enabled)
        return false;
    addr = 0x80000000u | (bus << 16);
    outl(PCI_CONFIG_ADDRESS, addr);
    return (inl(PCI_CONFIG_ADDRESS) & 0x80000000u) != 0;
}

uint32_t pci_config_read32(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    uint32_t addr = config_address(bus, slot, func, off);

    if (addr == 0)
        return 0xffffffffu;
    outl(PCI_CONFIG_ADDRESS, addr);
    return inl(PCI_CONFIG_DATA);
}

uint16_t pci_config_read16(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off)
{
    uint32_t value = pci_config_read32(bus, slot, func, off & ~0x3u);

    return (uint16_t)(value >> ((off & 0x2u) * 8));
}

uint8_t pci_config_read8(uint32_t bus, uint32_t slot, uint32_t func,
                         uint32_t off)
{
    uint32_t value = pci_config_read32(bus, slot, func, off & ~0x3u);

    return (uint8_t)(value >> ((off & 0x3u) * 8));
}

void pci_config_write32(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint32_t value)
{
    uint32_t addr = config_address(bus, slot, func, off);

    if (addr == 0)
        return;
    outl(PCI_CONFIG_ADDRESS, addr);
    outl(PCI_CONFIG_DATA, value);
}

void pci_config_write16(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint16_t value)
{
    const uint32_t shift = (off & 0x2u) * 8;
    uint32_t old = pci_config_read32(bus, slot, func, off & ~0x3u);

    old &= ~(0xffffu << shift);
    old |= (uint32_t)value << shift;
    pci_config_write32(bus, slot, func, off & ~0x3u, old);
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
    const uint64_t limit = is_io ? PCI_IO_LIMIT : PCI_MEM_LIMIT;

    if (is_64)
        base |= (uint64_t)orig_hi << 32;

    /* i386 has no PAE: anything above 4 GiB is unreachable from the CPU
     * even though the (64-bit) BAR could hold it. */
    if (base > 0xffffffffu)
        return;

    if (!pci_bar_addr_ok(base, size, limit))
        return;
    if (pci_range_overlaps(assigned, assigned_count, base, size))
        return;

    dev->bar[index].base = base;
    take_range(base, size, is_io);
}

/* Program a BAR that is unassigned (or unusable) from the fallback
 * window.  The read-back check rejects a device that does not decode what
 * it advertised in the size probe. */
static int assign_bar(uint32_t bus, uint32_t slot, uint32_t func,
                      uint32_t index, uint64_t size, uint8_t is_io,
                      uint8_t is_64, uint32_t orig, uint64_t *addr_out)
{
    pci_window_t *win = is_io ? &io_window : &mem_window;
    uint64_t addr;
    uint32_t value;

    if (pci_window_alloc(win, size, assigned, assigned_count, &addr) != 0)
        return -1;
    /* A 32-bit BAR cannot hold an address above 4 GiB. */
    if (!is_64 && addr > 0xffffffffull)
        return -1;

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
        console_putdec(i);
        console_puts(dev->bar[i].is_io ? " io " : " mem ");
        if (dev->bar[i].is_64bit)
            console_puts("64 ");
        if (dev->bar[i].base != 0)
            put_hex(dev->bar[i].base, 8);
        else
            console_puts("unassigned");
        console_putc('+');
        put_hex(dev->bar[i].size, 8);
    }
    console_putc('\n');
}

/*
 * Record one function: identity, BAR sizes, firmware addresses, and enable
 * decode.  Unassigned BARs are left for assign_all_bars() once every
 * firmware address is known (the fallback window starts above them).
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

        /* Keep the firmware address when it is usable; otherwise the BAR
         * stays 0 and assign_all_bars() places it later. */
        take_firmware_bar(i, orig, orig_hi, size, is_io, is_64, dev);
    }

    /* Decode is enabled again in assign_all_bars() after the deferred
     * assignment, so an unassigned BAR cannot respond at address 0. */
    pci_config_write16(bus, slot, func, PCI_COMMAND, command);

    device_count++;
}

/*
 * Open the fallback windows once every firmware BAR is known: start above
 * the highest existing BAR (and above managed RAM for memory), stop below
 * the IOAPIC / end of I/O space.
 *
 * This is deliberately conservative: a platform whose firmware left a BAR
 * unassigned and whose MMIO space is packed up to 0xFEC00000 gets no
 * assignment (the BAR stays 0 and is printed as unassigned) rather than a
 * guess that might land on RAM or on the LAPIC.
 */
static void windows_init(void)
{
    uint64_t mem_base = mem_top;
    uint64_t io_base = io_top;

    if (mem_base < PCI_ASSIGN_MEM_MIN)
        mem_base = PCI_ASSIGN_MEM_MIN;
    if (mem_base < (uint64_t)pmm_max_phys())
        mem_base = (uint64_t)pmm_max_phys();
    mem_base = pci_align_up(mem_base, 0x1000);

    mem_window.base = mem_base;
    mem_window.size =
        mem_base < PCI_ASSIGN_MEM_TOP ? PCI_ASSIGN_MEM_TOP - mem_base : 0;
    mem_window.next = mem_base;
    mem_window.cpu_base = mem_base;

    if (io_base < PCI_ASSIGN_IO_MIN)
        io_base = PCI_ASSIGN_IO_MIN;
    io_base = pci_align_up(io_base, 0x1000);

    io_window.base = io_base;
    io_window.size =
        io_base < PCI_ASSIGN_IO_TOP ? PCI_ASSIGN_IO_TOP - io_base : 0;
    io_window.next = io_base;
    io_window.cpu_base = io_base;
}

/* Second pass: assign the BARs the firmware left unusable, then enable
 * memory/I-O decode and bus mastering on every device that has one. */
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

/* Scan one bus: every slot's function 0, then the other functions of a
 * multifunction slot.  Secondary buses of bridges are pushed on the
 * work list (an explicit queue, so a deep bridge chain cannot grow the
 * kernel stack). */
static void scan_bus(uint32_t bus, uint8_t *queue, uint32_t *tail)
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
            uint8_t fn_header;

            if (fn > 0 &&
                pci_config_read16(bus, slot, fn, PCI_VENDOR_ID) ==
                    PCI_VENDOR_NONE)
                continue;

            add_function(bus, slot, fn);

            fn_header = pci_config_read8(bus, slot, fn, PCI_HEADER_TYPE);
            if ((fn_header & PCI_HEADER_TYPE_MASK) == PCI_HEADER_TYPE_BRIDGE)
            {
                uint8_t secondary =
                    pci_config_read8(bus, slot, fn,
                                     PCI_BRIDGE_SECONDARY_BUS);

                if (secondary != 0 && *tail < 256)
                    queue[(*tail)++] = secondary;
            }
        }
    }
}

int pci_init(void)
{
    uint8_t queue[256];
    uint8_t seen[256 / 8];
    uint32_t head = 0, tail = 0;

    device_count = 0;
    assigned_count = 0;
    mem_top = 0;
    io_top = 0;
    pci_enabled = 1;

    /* Mechanism #1 probe: the address register must latch bit 31. */
    outl(PCI_CONFIG_ADDRESS, 0x80000000u);
    if ((inl(PCI_CONFIG_ADDRESS) & 0x80000000u) == 0)
    {
        pci_enabled = 0;
        console_puts("[--] pci: no configuration mechanism\n");
        return 0;
    }

    memset(seen, 0, sizeof(seen));
    queue[tail++] = 0;

    while (head < tail)
    {
        uint32_t bus = queue[head++];

        if (seen[bus >> 3] & (1u << (bus & 7u)))
            continue;
        seen[bus >> 3] |= (uint8_t)(1u << (bus & 7u));

        if (!bus_present(bus))
            continue;
        scan_bus(bus, queue, &tail);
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
