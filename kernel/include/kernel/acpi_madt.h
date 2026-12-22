// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ACPI_MADT_H
#define KERNEL_ACPI_MADT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * ACPI MADT (APIC) parser
 *
 * Pure: only <stdint.h>/<stddef.h>/<stdbool.h>, no architecture or kernel
 * headers, so the host test suite (tests/test_acpi_madt.c) exercises the
 * exact code the kernel runs.
 *
 * The kernel hands in the whole table (SDT header included) obtained from
 * acpi_find_table("APIC").  Only the fields the APIC bring-up needs are
 * decoded: local APIC address/flags, enabled processors, local NMI inputs,
 * I/O APICs and interrupt source overrides for the 16 ISA IRQs.
 */

#define MADT_MAX_CPUS      32
#define MADT_MAX_IOAPICS   4
#define MADT_MAX_ISA_IRQS  16

/* ACPI MADT entry types understood here. */
#define MADT_TYPE_LAPIC       0
#define MADT_TYPE_IOAPIC      1
#define MADT_TYPE_ISO         2
#define MADT_TYPE_LAPIC_NMI   4
#define MADT_TYPE_LAPIC_OVR   5
#define MADT_TYPE_X2APIC      9
#define MADT_TYPE_X2APIC_NMI  10

/* MADT flags bit 0: PC-AT dual 8259 compatible. */
#define MADT_FLAG_PCAT_COMPAT 0x1

/* Interrupt source override flags. */
#define MADT_ISO_POLARITY_MASK 0x3u
#define MADT_ISO_TRIGGER_MASK 0xCu
#define MADT_ISO_POLARITY_ACTIVE_LOW 0x3u
#define MADT_ISO_TRIGGER_LEVEL      0xCu

struct madt_iso
{
    bool present;
    uint8_t bus;
    uint8_t source;
    uint32_t gsi;
    uint16_t flags;
};

struct madt_ioapic
{
    uint8_t id;
    uint32_t address;
    uint32_t gsi_base;
};

struct madt_lint
{
    bool nmi;
    bool active_low;
    bool level;
};

struct madt_info
{
    uint64_t local_apic_address;
    uint32_t flags;
    bool pcat_compat;

    /* Enabled processors; the id array is capped, the count is not. */
    uint32_t cpu_count;
    uint32_t cpu_stored;
    uint32_t cpu_apic_ids[MADT_MAX_CPUS];
    struct madt_lint cpu_lint[MADT_MAX_CPUS][2];

    /* I/O APICs; the array is capped, the count is not. */
    uint32_t ioapic_count;
    uint32_t ioapic_stored;
    struct madt_ioapic ioapics[MADT_MAX_IOAPICS];

    /* Indexed by source ISA IRQ (bus 0 only). */
    struct madt_iso isos[MADT_MAX_ISA_IRQS];
};

/**
 * madt_parse - Decode a MADT table
 * @table: pointer to the complete table (SDT header + MADT body)
 * @len:   table length in bytes (from the SDT header)
 * @out:   zeroed and filled on entry; always safe to inspect
 *
 * Returns 0 on a fully valid entry walk, -1 when @len is below the 44-byte
 * minimum or an entry length is < 2 / crosses the table end.  Unknown
 * entry types are skipped; known entries that are too short are skipped.
 */
int madt_parse(const uint8_t *table, size_t len, struct madt_info *out);

#endif // KERNEL_ACPI_MADT_H
