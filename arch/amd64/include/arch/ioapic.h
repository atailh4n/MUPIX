/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_IOAPIC_H
#define ARCH_IOAPIC_H

#include <stdbool.h>
#include <stdint.h>
#include <kernel/acpi_madt.h>

int ioapic_init(const struct madt_info *madt);
void ioapic_route_irq(uint8_t irq, bool masked);
uint32_t ioapic_phys_base(void);
uint32_t ioapic_redir_count(void);

#endif /* ARCH_IOAPIC_H */
