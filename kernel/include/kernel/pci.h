#ifndef KERNEL_PCI_H
#define KERNEL_PCI_H

#include <stdint.h>

/*
 * Shared PCI definitions and pure helpers.
 *
 * Both architectures enumerate PCI with their own configuration-space
 * mechanism (i386: I/O ports 0xCF8/0xCFC, mechanism #1; riscv64: the ECAM
 * window described by the device tree) but describe the result with the
 * same types, and the BAR decoding / window allocation logic is identical.
 * Keeping it here means a driver written against one architecture's PCI
 * table compiles unchanged against the other's.
 *
 * Everything below is either a constant or an inline pure function: the
 * host test suite (tests/test_pci.c) compiles this header directly and
 * drives the helpers with synthetic data.
 */

/* Configuration space header offsets (PCI 3.0, chapter 6). */
#define PCI_VENDOR_ID      0x00
#define PCI_DEVICE_ID      0x02
#define PCI_COMMAND        0x04
#define PCI_STATUS         0x06
#define PCI_CLASS_REVISION 0x08
#define PCI_HEADER_TYPE    0x0e
#define PCI_BAR0           0x10
#define PCI_BAR(index)     (PCI_BAR0 + 4u * (index))
#define PCI_ROM_BAR        0x30
#define PCI_CONFIG_SPACE_SIZE 0x1000u

/* Command register bits. */
#define PCI_COMMAND_IO         0x0001u
#define PCI_COMMAND_MEMORY     0x0002u
#define PCI_COMMAND_BUS_MASTER 0x0004u

/* Header type: low 7 bits are the layout, bit 7 means multi-function. */
#define PCI_HEADER_TYPE_MASK 0x7fu
#define PCI_HEADER_MULTIFUNCTION 0x80u
#define PCI_HEADER_TYPE_NORMAL   0x00u
#define PCI_HEADER_TYPE_BRIDGE   0x01u

/* Vendor id of an absent device (all ones on the bus). */
#define PCI_VENDOR_NONE 0xffffu

/* BAR flag bits. */
#define PCI_BAR_IO        0x1u
#define PCI_BAR_TYPE_MASK 0x6u
#define PCI_BAR_TYPE_64   0x4u

/* A BAR is 16 bytes at minimum and must be naturally aligned. */
#define PCI_BAR_MIN_SIZE 16u

/* Class codes used by the boot listing / later drivers. */
#define PCI_CLASS_DISPLAY 0x03u
#define PCI_CLASS_BRIDGE  0x06u

/* Bridge subclass: a PCI-to-PCI bridge has a secondary bus number
 * (config offset 0x19) that a scan follows. */
#define PCI_SUBCLASS_PCI_BRIDGE 0x04u

/* Static device table filled by pci_init(). */
#define PCI_MAX_DEVICES 32

/* Upper bound on assigned BAR ranges remembered for occupancy checks. */
#define PCI_MAX_ASSIGNED (PCI_MAX_DEVICES * 6)

typedef struct pci_bar
{
    uint64_t base;    /* assigned address, 0 when not assigned */
    uint64_t size;    /* 0 for an absent BAR (or the upper half of a pair) */
    uint8_t is_io;
    uint8_t is_64bit;
} pci_bar_t;

typedef struct pci_device
{
    uint16_t vendor;
    uint16_t device;
    uint8_t bus;
    uint8_t slot;
    uint8_t func;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t header_type;
    pci_bar_t bar[6];
} pci_device_t;

/* A half-open [base, base + size) interval. */
typedef struct pci_range
{
    uint64_t base;
    uint64_t size;
} pci_range_t;

/* An address window (a DTB "ranges" entry, or a probe-derived window on
 * i386) and the bump cursor in it.  base is the PCI-side address (what a
 * BAR holds), cpu_base the CPU-side physical address it translates to. */
typedef struct pci_window
{
    uint64_t base;
    uint64_t size;
    uint64_t next;
    uint64_t cpu_base;
} pci_window_t;

/* ------------------------------------------------------------------ */
/* Pure helpers (host-tested)                                          */
/* ------------------------------------------------------------------ */

static inline int pci_is_power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

/* Round up to a power-of-two alignment.  Saturates on overflow so the
 * result can never wrap back below the input. */
static inline uint64_t pci_align_up(uint64_t value, uint64_t align)
{
    if (!pci_is_power_of_two(align))
        return value;
    if (value > ~(uint64_t)0 - (align - 1))
        return ~(uint64_t)0;
    return (value + align - 1) & ~(align - 1);
}

/*
 * pci_config_address_x86 - Mechanism #1 configuration address word
 *
 * The x86 configuration access mechanism (PCI 3.0, 3.2.3.3) writes this
 * word to port 0xCF8 and moves the data through 0xCFC:
 *
 *     bit 31      enable
 *     bits 23:16  bus
 *     bits 15:11  slot (device)
 *     bits 10:8   function
 *     bits 7:2    register (dword aligned)
 *
 * Coordinates outside the hardware limits (bus > 255, slot > 31,
 * function > 7) and unaligned or out-of-range register offsets return 0:
 * no valid address has bit 31 clear, so 0 is unambiguous as "invalid".
 * Used by the i386 driver; pure and host-tested.
 */
static inline uint32_t pci_config_address_x86(uint32_t bus, uint32_t slot,
                                              uint32_t func, uint32_t off)
{
    if (bus > 255 || slot > 31 || func > 7)
        return 0;
    if (off > 0xffu || (off & 0x3u) != 0)
        return 0;
    return 0x80000000u | (bus << 16) | (slot << 11) | (func << 8) | off;
}

/*
 * pci_bar_addr_ok - Is an address usable for a BAR of this size?
 *
 * @addr: candidate base address
 * @size: BAR size (a power of two, from the all-ones probe)
 * @limit: first address the BAR may not reach (4 GiB for 32-bit MMIO,
 *         0x10000 for x86 I/O space)
 *
 * A usable BAR is non-zero (zero is "unassigned"), naturally aligned
 * (the hardware decodes only the low address bits) and entirely below
 * @limit (checked with the subtraction form, so it cannot overflow).
 */
static inline int pci_bar_addr_ok(uint64_t addr, uint64_t size, uint64_t limit)
{
    if (addr == 0 || size == 0 || !pci_is_power_of_two(size))
        return 0;
    if ((addr & (size - 1)) != 0)
        return 0;
    if (addr >= limit || size > limit - addr)
        return 0;
    return 1;
}

/*
 * pci_range_overlaps - Does [base, base+size) overlap any taken range?
 *
 * Empty taken entries (size 0) are skipped.  Returns 1 on any overlap.
 */
static inline int pci_range_overlaps(const pci_range_t *taken,
                                     uint32_t taken_count, uint64_t base,
                                     uint64_t size)
{
    uint64_t end = base + size;

    if (size == 0 || end < base)
        return 0;
    for (uint32_t i = 0; i < taken_count; i++)
    {
        uint64_t taken_end;

        if (taken[i].size == 0)
            continue;
        taken_end = taken[i].base + taken[i].size;
        if (taken_end < taken[i].base)
            return 1;
        if (base < taken_end && taken[i].base < end)
            return 1;
    }
    return 0;
}

/*
 * pci_bar_size32 - Decode the size of a 32-bit BAR from its probe mask
 *
 * @mask: value read back after writing all ones
 * @is_io: the BAR is an I/O BAR (low two bits are flags, not address)
 *
 * size = ~mask + 1 with the flag bits removed.  Returns 0 for an
 * unimplemented BAR (all ones, or no address bits at all) and the raw
 * value otherwise: callers must still check that it is a power of two,
 * since a broken device can return a non-contiguous mask.
 */
static inline uint64_t pci_bar_size32(uint32_t mask, int is_io)
{
    uint32_t m;

    if (mask == 0xffffffffu)
        return 0;
    m = mask & (is_io ? ~0x3u : ~0xfu);
    if (m == 0)
        return 0;
    return (uint64_t)(~m + 1u);
}

/*
 * pci_bar_size64 - Decode the size of a 64-bit memory BAR pair
 *
 * The low word carries the flag bits in its low nibble; the high word is
 * pure address.  Returns 0 for an unimplemented BAR.
 */
static inline uint64_t pci_bar_size64(uint32_t mask_lo, uint32_t mask_hi)
{
    uint64_t mask;

    /* An unimplemented BAR reads back all ones, flag bits included. */
    if (mask_lo == 0xffffffffu && mask_hi == 0xffffffffu)
        return 0;
    mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & ~0xfu);
    if (mask == 0)
        return 0;
    return ~mask + 1;
}

static inline int pci_bar_is_io(uint32_t bar)
{
    return (bar & PCI_BAR_IO) != 0;
}

static inline int pci_bar_is_64bit(uint32_t bar)
{
    return !pci_bar_is_io(bar) && (bar & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64;
}

static inline int pci_header_multifunction(uint8_t header_type)
{
    return (header_type & PCI_HEADER_MULTIFUNCTION) != 0;
}

/* Number of BARs a header layout has (ROM BAR excluded). */
static inline uint32_t pci_header_bar_count(uint8_t header_type)
{
    switch (header_type & PCI_HEADER_TYPE_MASK)
    {
    case PCI_HEADER_TYPE_NORMAL:
        return 6;
    case PCI_HEADER_TYPE_BRIDGE:
        return 2;
    default:
        return 0;
    }
}

/*
 * pci_window_alloc - Reserve an aligned range inside a window
 *
 * @win: window and its bump cursor (advanced on success)
 * @size: BAR size, a power of two
 * @taken: already assigned ranges, checked for overlap
 * @taken_count: number of entries in @taken
 * @out: assigned address
 *
 * Starts at the cursor (or the window base, aligned), skips every range
 * that overlaps, and fails when the window is exhausted.  Occupancy is
 * checked explicitly as well as through the cursor so overlapping windows
 * (e.g. a 32-bit BAR placed in the 64-bit window) can never hand out the
 * same address twice.
 */
static inline int pci_window_alloc(pci_window_t *win, uint64_t size,
                                   const pci_range_t *taken,
                                   uint32_t taken_count, uint64_t *out)
{
    uint64_t candidate, limit;
    uint32_t guard;

    if (!win || !out || size == 0 || !pci_is_power_of_two(size))
        return -1;
    if (win->size == 0 || size > win->size)
        return -1;

    limit = win->base + win->size;
    if (limit < win->base)
        return -1;

    candidate = pci_align_up(win->next, size);
    if (candidate < win->base)
        candidate = pci_align_up(win->base, size);
    if (candidate < win->base)
        return -1;

    for (guard = 0; guard <= taken_count + 1; guard++)
    {
        uint32_t i;
        int moved = 0;

        if (candidate > limit || size > limit - candidate)
            return -1;

        for (i = 0; i < taken_count; i++)
        {
            uint64_t end;

            if (taken[i].size == 0)
                continue;
            end = taken[i].base + taken[i].size;
            if (end < taken[i].base)
                return -1;
            if (candidate < end && taken[i].base < candidate + size)
            {
                candidate = pci_align_up(end, size);
                moved = 1;
                break;
            }
        }

        if (!moved)
        {
            win->next = candidate + size;
            *out = candidate;
            return 0;
        }
    }
    return -1;
}

#endif /* KERNEL_PCI_H */
