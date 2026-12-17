/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_APIC_H
#define ARCH_APIC_H

#include <stdbool.h>
#include <kernel/acpi_madt.h>

void apic_init(void);
bool apic_enabled(void);
const struct madt_info *apic_madt_info(void);

#endif /* ARCH_APIC_H */
