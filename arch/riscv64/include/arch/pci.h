#ifndef ARCH_PCI_H
#define ARCH_PCI_H

#include <stdint.h>

/*
 * PCI/PCIe enumeration on riscv64 from the ECAM window described by the
 * device tree ("pci-host-ecam-generic").
 *
 * The pure helpers below (config-space offset computation, BAR size
 * decoding, window allocation) are inline so the host test suite can
 * compile this header directly and drive them with synthetic data; the
 * hardware side (ECAM reads/writes, FDT discovery) lives in
 * arch/riscv64/drivers/pci.c.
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

/* ECAM address layout: one 1 MiB region per bus, 32 KiB per device,
 * 4 KiB per function, 4 KiB of configuration space per function. */
#define PCI_ECAM_BUS_SHIFT 20
#define PCI_ECAM_DEV_SHIFT 15
#define PCI_ECAM_FN_SHIFT  12
#define PCI_ECAM_OFF_MASK  0xfffu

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

/* An address window (a DTB "ranges" entry) and the bump cursor in it.
 * base is the PCI-side address (what a BAR holds), cpu_base the CPU-side
 * physical address it translates to. */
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

/* ------------------------------------------------------------------ */
/* riscv64 driver (arch/riscv64/drivers/pci.c)                          */
/* ------------------------------------------------------------------ */

/* Enumerate the ECAM and fill the device table.  Returns the number of
 * devices found, or 0 when PCI is disabled (no ECAM node, bad DTB data). */
int pci_init(void);

uint8_t pci_config_read8(uint32_t bus, uint32_t slot, uint32_t func,
                         uint32_t off);
uint16_t pci_config_read16(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off);
uint32_t pci_config_read32(uint32_t bus, uint32_t slot, uint32_t func,
                           uint32_t off);
void pci_config_write16(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint16_t value);
void pci_config_write32(uint32_t bus, uint32_t slot, uint32_t func,
                        uint32_t off, uint32_t value);

/* Find the first device with this vendor/device id.  Returns 0 and copies
 * the descriptor into @out, or -1 when there is no match. */
int pci_find_device(uint16_t vendor, uint16_t device, pci_device_t *out);

/* Iterate the enumerated table: pci_next() returns NULL after the last. */
const pci_device_t *pci_first(void);
const pci_device_t *pci_next(const pci_device_t *dev);

#endif /* ARCH_PCI_H */
