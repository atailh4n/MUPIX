/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_IOAPIC_H
#define ARCH_IOAPIC_H

#include <stdbool.h>
#include <stdint.h>
#include <kernel/acpi_madt.h>

/**
 * I/O APIC (i386)
 *
 * Uses the first I/O APIC from the MADT.  Redirection entries are
 * programmed through the IOREGSEL/IOWIN window (mapped via arch/mmio.h).
 * ISA IRQs are routed to vectors 0x20 + irq, exactly the IDT vectors the
 * 8259 path used, so the interrupt dispatcher is unchanged.
 */

/**
 * ioapic_init - Mask every redirection entry and route the kernel IRQs
 * @madt: parsed MADT information (must have at least one I/O APIC)
 *
 * Sets the I/O APIC id, masks all entries, then routes IRQ0 (PIT) and
 * IRQ1 (keyboard) through ioapic_route_irq().  Returns 0 on success and
 * -1 when there is no I/O APIC or the page cannot be mapped.
 */
int ioapic_init(const struct madt_info *madt);

/**
 * ioapic_route_irq - Program one ISA IRQ's redirection entry
 * @irq:    ISA IRQ (0..15)
 * @masked: leave the entry masked
 *
 * GSI = interrupt-source-override GSI when present, else @irq.  Polarity
 * and trigger follow the ISO flags (default: edge, active high);
 * destination is the BSP LAPIC id.
 */
void ioapic_route_irq(uint8_t irq, bool masked);

/** ioapic_phys_base - physical I/O APIC base, or 0 when not mapped. */
uint32_t ioapic_phys_base(void);

/** ioapic_redir_count - number of redirection entries. */
uint32_t ioapic_redir_count(void);

#endif // ARCH_IOAPIC_H
