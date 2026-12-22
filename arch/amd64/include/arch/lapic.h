// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_LAPIC_H
#define ARCH_LAPIC_H

#include <stdbool.h>
#include <stdint.h>

#define LAPIC_TIMER_VECTOR     0x30u
#define LAPIC_MSI_VECTOR_BASE  0x40u
#define LAPIC_MSI_VECTOR_COUNT 32u
#define LAPIC_MSI_IRQ_BASE     32u
#define LAPIC_TLB_IPI_VECTOR   0xFEu
#define LAPIC_SPURIOUS_VECTOR  0xFFu

int lapic_init(uint64_t madt_base);
int lapic_init_ap(void);
void lapic_enable_nmis(void);
void lapic_disable(void);
bool lapic_enabled(void);
uint32_t lapic_id(void);
uint64_t lapic_phys_base(void);
void lapic_eoi(void);

int lapic_send_init(uint32_t apic_id);
int lapic_send_sipi(uint32_t apic_id, uint8_t vector);
int lapic_send_ipi_all_others(uint8_t vector);

int lapic_timer_calibrate(void);
void lapic_timer_start(void);
void lapic_timer_start_ap(void);

#endif /* ARCH_LAPIC_H */
