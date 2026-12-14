#ifndef ARCH_PCI_H
#define ARCH_PCI_H

#include <stdint.h>

#include <kernel/pci.h>

/*
 * PCI/PCIe enumeration on riscv64 from the ECAM window described by the
 * device tree ("pci-host-ecam-generic").
 *
 * The shared types and pure helpers (device table entries, BAR size
 * decoding, window allocation) live in kernel/pci.h so the i386 driver and
 * the host test suite use the same code.  What is riscv64-specific is the
 * ECAM addressing below: config space of bus b, device d, function f,
 * register o lives at
 *
 *     ecam + (b << 20 | d << 15 | f << 12 | (o & 0xfff))
 *
 * The bus-range and the ECAM size from the DTB bound every access
 * (pci_ecam_offset), so a bad coordinate can never leave the mapped
 * window.  The hardware side (ECAM reads/writes, FDT discovery) lives in
 * arch/riscv64/drivers/pci.c.
 */

/* ECAM address layout: one 1 MiB region per bus, 32 KiB per device,
 * 4 KiB per function, 4 KiB of configuration space per function. */
#define PCI_ECAM_BUS_SHIFT 20
#define PCI_ECAM_DEV_SHIFT 15
#define PCI_ECAM_FN_SHIFT  12
#define PCI_ECAM_OFF_MASK  0xfffu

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
