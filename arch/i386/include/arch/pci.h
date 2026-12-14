#ifndef ARCH_PCI_H
#define ARCH_PCI_H

#include <stdint.h>

#include <kernel/pci.h>

/*
 * PCI enumeration on i386 with configuration mechanism #1 (PCI 3.0,
 * 3.2.3.3): an address dword is written to I/O port 0xCF8 and the data is
 * moved through 0xCFC.  The shared PCI types and pure helpers are in
 * kernel/pci.h; the driver is arch/i386/drivers/pci.c.
 *
 * BAR policy (no device tree here, the firmware usually programmed the
 * devices already):
 *
 *  - a BAR whose firmware-assigned address is non-zero, naturally
 *    aligned, inside the address space of its kind (4 GiB for memory,
 *    64 KiB for I/O) and not overlapping an earlier BAR is kept as is;
 *  - only an unassigned (or unusable) BAR is sized with the all-ones
 *    probe and placed above the highest existing BAR of its kind (see
 *    pci_init() for the exact windows);
 *  - memory and I/O decode plus bus mastering are enabled on every
 *    device that ends up with at least one BAR.
 *
 * The kernel maps memory BARs through the device MMIO window
 * (arch/i386/kernel/mmio.c); I/O BARs are reached with inb/outb.
 */

/* Mechanism #1 I/O ports. */
#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

/* Enumerate the PCI buses and fill the device table.
 *
 * Follows PCI-to-PCI bridges from bus 0, so a device behind a bridge is
 * still found; a topology with no bridge only scans bus 0.  Returns the
 * number of devices found (0 when there is no PCI at all, printed as a
 * clean fallback line). */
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
