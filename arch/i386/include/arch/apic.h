/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_APIC_H
#define ARCH_APIC_H

#include <stdbool.h>

/**
 * APIC bring-up (i386, BSP only)
 *
 * apic_init() parses the MADT, brings up the local APIC, routes the ISA
 * IRQs through the I/O APIC and silences the 8259.  When anything is
 * missing it leaves the 8259 path untouched and reports it.
 */

/** apic_init - Bring up LAPIC + IOAPIC on the BSP, or stay on the 8259. */
void apic_init(void);

/** apic_enabled - true when interrupts are delivered through the APIC. */
bool apic_enabled(void);

struct madt_info;

/**
 * apic_madt_info - Parsed MADT information, or NULL when the APIC path is
 * not active.  Valid after apic_init(); the data is a plain copy, so it
 * does not keep any ACPI table mapped.
 */
const struct madt_info *apic_madt_info(void);

#endif // ARCH_APIC_H
