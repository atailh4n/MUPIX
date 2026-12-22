// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ACPI_MCFG_H
#define KERNEL_ACPI_MCFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * ACPI MCFG (PCI Express Memory-Mapped Configuration Space) parser
 *
 * Pure: only <stdint.h>/<stddef.h>/<stdbool.h>, no architecture or kernel
 * headers, so the host test suite compiles and exercises the exact code the
 * kernel runs (PCI Firmware Specification 3.0+, Section 4.1.2).
 *
 * Table layout:
 *   0..35   ACPI SDT header ("MCFG", length, revision, checksum, ...)
 *   36..43  8 reserved bytes
 *   44..N   16-byte Configuration Space Base Address Allocation structures:
 *             +0  uint64_t base_address  (ECAM physical base for bus 0)
 *             +8  uint16_t segment_group (PCI segment group number)
 *             +10 uint8_t  start_bus
 *             +11 uint8_t  end_bus
 *             +12 uint32_t reserved
 */

#define MCFG_MAX_ENTRIES 8u

struct mcfg_entry
{
    uint64_t base_address;
    uint16_t segment_group;
    uint8_t  start_bus;
    uint8_t  end_bus;
};

struct mcfg_info
{
    uint32_t entry_count;  /* total valid entries seen in the table */
    uint32_t entry_stored; /* entries stored in entries[] (<= MCFG_MAX_ENTRIES) */
    struct mcfg_entry entries[MCFG_MAX_ENTRIES];
};

/**
 * mcfg_parse - Decode an ACPI MCFG table
 * @table: pointer to complete table (SDT header included)
 * @len:   table length in bytes
 * @out:   zeroed and filled on entry; always safe to inspect
 *
 * Returns 0 on valid parse (even if 0 entries remain after filtering), or -1
 * when @table/@out is NULL, @len < 44, signature != "MCFG", checksum fails,
 * or declared SDT length disagrees with @len.  Entries with base_address == 0,
 * unaligned base_address (not 1 MiB aligned), start_bus > end_bus, or
 * address-space wraparound are skipped cleanly.
 */
int mcfg_parse(const uint8_t *table, size_t len, struct mcfg_info *out);

/**
 * mcfg_find_bus - Look up the ECAM entry covering (@segment, @bus)
 *
 * Returns a pointer to the matching entry inside @info, or NULL if none.
 */
const struct mcfg_entry *mcfg_find_bus(const struct mcfg_info *info,
                                       uint16_t segment, uint8_t bus);

/**
 * mcfg_ecam_phys - Compute the 4 KiB-aligned ECAM physical page for (seg,B,D,F)
 *
 * Per PCI Firmware Spec 4.1.2, base_address always corresponds to bus 0 of the
 * segment group, so the function page is:
 *     base_address + (bus << 20) + (slot << 15) + (func << 12)
 *
 * Returns 0 on success and writes *@phys_out, or -1 if out of bounds.
 */
int mcfg_ecam_phys(const struct mcfg_info *info, uint16_t segment, uint8_t bus,
                   uint8_t slot, uint8_t func, uint64_t *phys_out);

#endif /* KERNEL_ACPI_MCFG_H */
