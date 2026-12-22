// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_PCI_H
#define KERNEL_PCI_H

#include <stdint.h>

/*
 * Shared PCI definitions, pure helpers, platform hooks and driver API.
 *
 * Both architectures talk to configuration space with their own mechanism
 * (i386: I/O ports 0xCF8/0xCFC, mechanism #1; riscv64: the ECAM window
 * described by the device tree) but describe the result with the same
 * types.  The BAR decoding / window allocation helpers are inline pure
 * functions and the enumeration itself lives in kernel/pci/pci.c, driven
 * by the arch callbacks declared below; each arch keeps only its
 * configuration-space accessors and platform discovery
 * (arch/<arch>/drivers/pci.c).
 *
 * The host test suite (tests/test_pci.c) compiles this header directly and
 * drives the pure helpers with synthetic data; the arch callbacks are only
 * declared, never called there.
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
#define PCI_CAPABILITY_LIST 0x34u
#define PCI_INTERRUPT_LINE  0x3cu
#define PCI_INTERRUPT_PIN   0x3du
#define PCI_CONFIG_SPACE_SIZE 0x1000u

/* Command register bits. */
#define PCI_COMMAND_IO           0x0001u
#define PCI_COMMAND_MEMORY       0x0002u
#define PCI_COMMAND_BUS_MASTER   0x0004u
#define PCI_COMMAND_INTX_DISABLE 0x0400u

/* Status register bits. */
#define PCI_STATUS_CAP_LIST 0x0010u

/* Standard PCI capability IDs (PCI 3.0 / PCIe). */
#define PCI_CAP_ID_MSI  0x05u
#define PCI_CAP_ID_VNDR 0x09u
#define PCI_CAP_ID_PCIE 0x10u
#define PCI_CAP_ID_MSIX 0x11u

/* MSI Message Control register bits (offset cap + 2). */
#define PCI_MSI_CTRL_ENABLE   0x0001u
#define PCI_MSI_CTRL_MME_MASK 0x0070u
#define PCI_MSI_CTRL_64BIT    0x0080u
#define PCI_MSI_CTRL_PVM      0x0100u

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
#define PCI_MAX_DEVICES 64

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

/* Number of address windows a platform can hand to the BAR allocator
 * (I/O, 32-bit memory, 64-bit memory). */
#define PCI_MAX_WINDOWS 3

/* One allocatable window plus the kind of BAR it serves. */
typedef struct pci_window_spec
{
    pci_window_t win;
    uint8_t is_io;
    uint8_t is_64bit;
} pci_window_spec_t;

/*
 * Platform description filled by arch_pci_init() before enumeration.
 *
 * The scan, BAR sizing, assignment and listing in kernel/pci/pci.c are the
 * same everywhere; what differs between the two architectures is where
 * configuration space lives and which address windows exist:
 *
 *   i386     mechanism #1 port I/O; no device tree, so the windows are
 *            derived after the scan from the highest firmware BAR and the
 *            RAM the PMM manages (derive_windows), and a usable firmware
 *            BAR is kept as is (keep_firmware_bars).  8-digit BAR hex.
 *   riscv64  ECAM window from the DTB; the memory/I-O windows come from
 *            the DTB "ranges" (windows prefilled below) and every BAR is
 *            assigned from them.  "0x"-prefixed minimal BAR hex.
 */
typedef struct pci_platform
{
    /* Address-space limits (exclusive) for validating a firmware BAR. */
    uint64_t mem_limit;
    uint64_t io_limit;

    uint8_t keep_firmware_bars;
    uint8_t derive_windows;

    /* BAR hex style: 1 = fixed 8 digits (i386), 0 = "0x" minimal (riscv64). */
    uint8_t bar_hex_fixed;

    /* Fallback window bounds, used when derive_windows is set. */
    uint64_t mem_assign_min;
    uint64_t mem_assign_top;
    uint64_t io_assign_min;
    uint64_t io_assign_top;

    /* Prefilled windows, used when derive_windows is clear. */
    pci_window_spec_t windows[PCI_MAX_WINDOWS];
    uint32_t window_count;
} pci_platform_t;

/* ------------------------------------------------------------------ */
/* Arch hooks (arch/<arch>/drivers/pci.c)                               */
/* ------------------------------------------------------------------ */

/*
 * arch_pci_config_read/write - One configuration-space access
 *
 * @bus/@slot/@func: device coordinates
 * @off: byte offset inside the 4 KiB config space
 * @width: 1, 2 or 4 bytes
 * @out / @value: data
 *
 * Returns 0 on success, -1 when the coordinates are invalid, PCI is not
 * available, or the access is unsupported (I/O space on riscv64).
 */
int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out);
int arch_pci_config_write(uint8_t bus, uint8_t slot, uint8_t func,
                          uint16_t off, uint8_t width, uint32_t value);

/* Does this bus number decode?  i386 latches bit 31 of the address
 * register; riscv64 checks the DTB bus-range. */
int arch_pci_bus_present(uint8_t bus);

/* Probe the arch configuration mechanism (ports or ECAM) and fill
 * @platform.  Returns 0 when PCI is usable, -1 after printing the reason
 * (the caller then reports no devices and continues the boot). */
int arch_pci_init(pci_platform_t *platform);

/* Allocate one exclusive MSI vector on architectures that support it
 * (amd64 LAPIC).  Returns 0 and fills @out_irq (logical IRQ registered
 * with device_irq_dispatch), @out_addr (MSI target address), and
 * @out_data (MSI message data), or -1 if MSI is unavailable. */
int arch_pci_alloc_msi(uint32_t *out_irq, uint64_t *out_addr,
                       uint32_t *out_data);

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
 * pci_bar_addr_ok_for_width - Validate a firmware BAR for 32-bit vs 64-bit CPU
 *
 * On 32-bit targets without PAE, any BAR at or above 4 GiB is unreachable by
 * the CPU even if the device implements a 64-bit BAR; on 64-bit targets any
 * naturally aligned BAR below @limit (e.g. 48-bit physical address space) is
 * directly mappable.
 */
static inline int pci_bar_addr_ok_for_width(uint64_t addr, uint64_t size,
                                            uint64_t limit, int phys_is_64bit)
{
    if (!phys_is_64bit && addr > 0xffffffffull)
        return 0;
    return pci_bar_addr_ok(addr, size, limit);
}

/*
 * pci_msi_format_x86 - Encode x86/amd64 LAPIC MSI address and data words
 *
 * Physical destination mode (DM=0, RH=0), fixed delivery mode (000),
 * edge-triggered (TM=0).  Requires an 8-bit xAPIC destination ID and an
 * external interrupt vector in [0x20, 0xFE].
 */
static inline int pci_msi_format_x86(uint32_t dest_apic_id, uint8_t vector,
                                     uint64_t *addr_out, uint32_t *data_out)
{
    if (!addr_out || !data_out)
        return -1;
    if (dest_apic_id > 0xffu || vector < 0x20u || vector == 0xffu)
        return -1;
    *addr_out = 0xFEE00000ULL | ((uint64_t)dest_apic_id << 12);
    *data_out = (uint32_t)vector;
    return 0;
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

/*
 * pci_bar_size_valid - Accept a probed BAR size, or return 0
 *
 * A BAR is at least 16 bytes and its size must be a power of two: a
 * device that reports a non-contiguous mask has no usable BAR.
 */
static inline uint64_t pci_bar_size_valid(uint64_t size)
{
    if (size < PCI_BAR_MIN_SIZE || !pci_is_power_of_two(size))
        return 0;
    return size;
}

/*
 * pci_window_for_bar - Index of the window a BAR of this kind uses
 *
 * I/O BARs take the first I/O window.  A 64-bit memory BAR prefers a
 * 64-bit window, a 32-bit one a 32-bit window; when the preferred kind is
 * absent the first window of the right space is used (a 32-bit window can
 * carry a 64-bit BAR below 4 GiB).  Returns -1 when no window matches.
 */
static inline int pci_window_for_bar(const pci_window_spec_t *windows,
                                     uint32_t count, int is_io, int is_64)
{
    int fallback = -1;

    for (uint32_t i = 0; i < count; i++)
    {
        if ((int)windows[i].is_io != is_io)
            continue;
        if (is_io)
            return (int)i;
        if (is_64 == (int)windows[i].is_64bit)
            return (int)i;
        if (fallback < 0)
            fallback = (int)i;
    }
    return fallback;
}

/* ------------------------------------------------------------------ */
/* Shared driver (kernel/pci/pci.c)                                     */
/* ------------------------------------------------------------------ */

/* Enumerate the PCI buses and fill the device table.  Returns the number
 * of devices found (0 when there is no PCI at all, printed as a clean
 * fallback line). */
int pci_init(void);

/*
 * Register every enumerated normal PCI endpoint that was not already claimed
 * by an early boot driver into the dynamic Device Manager (MUPIX 0.7-H).
 * Returns the number of newly registered PCI devices.
 */
int pci_register_devices(void);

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

/* Walk the PCI capability list starting at 0x34 and return the config offset
 * of @cap_id, or -1 if absent / malformed. */
int pci_find_capability(uint32_t bus, uint32_t slot, uint32_t func,
                        uint8_t cap_id);

/* Program and enable single-vector PCI MSI (capability 0x05) on a function
 * and disable its legacy INTx assertion.  Returns 0 on success, -1 otherwise. */
int pci_enable_msi(uint32_t bus, uint32_t slot, uint32_t func,
                   uint64_t addr, uint32_t data);

/* Find the first device with this vendor/device id.  Returns 0 and copies
 * the descriptor into @out, or -1 when there is no match. */
int pci_find_device(uint16_t vendor, uint16_t device, pci_device_t *out);

/* Iterate the enumerated table: pci_next() returns NULL after the last. */
const pci_device_t *pci_first(void);
const pci_device_t *pci_next(const pci_device_t *dev);

#endif /* KERNEL_PCI_H */
