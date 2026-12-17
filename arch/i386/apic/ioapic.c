// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/ioapic.h>
#include <arch/lapic.h>
#include <arch/mmio.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * I/O APIC (see arch/ioapic.h).
 *
 * Indirection registers: IOREGSEL at 0x00, IOWIN at 0x10 (word index 4).
 */

#define IOAPIC_IOREGSEL 0x00u
#define IOAPIC_IOWIN    0x10u

#define IOAPIC_ID   0x00u
#define IOAPIC_VER  0x01u
#define IOAPIC_REDTBL 0x10u

#define IOAPIC_ID_SHIFT   24
#define IOAPIC_ID_MASK    0x0Fu
#define IOAPIC_VER_ENTRIES_SHIFT 16
#define IOAPIC_VER_ENTRIES_MASK  0xFFu

#define IOAPIC_REDIR_MASK      (1u << 16)
#define IOAPIC_REDIR_POLARITY  (1u << 13) /* 1 = active low */
#define IOAPIC_REDIR_TRIGGER   (1u << 15) /* 1 = level */
#define IOAPIC_REDIR_DEST_SHIFT 24

static volatile uint32_t *ioapic;
static struct madt_info ioapic_madt;
static uint32_t ioapic_base;
static uint32_t ioapic_entries;
static uint32_t ioapic_gsi_base;
static bool ioapic_ready;

static uint32_t ioapic_read(uint32_t reg)
{
    ioapic[IOAPIC_IOREGSEL / 4] = reg;
    return ioapic[IOAPIC_IOWIN / 4];
}

static void ioapic_write(uint32_t reg, uint32_t value)
{
    ioapic[IOAPIC_IOREGSEL / 4] = reg;
    ioapic[IOAPIC_IOWIN / 4] = value;
}

int ioapic_init(const struct madt_info *madt)
{
    if (madt == NULL || madt->ioapic_count == 0)
        return -1;

    ioapic_madt = *madt;

    const struct madt_ioapic *io = &madt->ioapics[0];
    ioapic_gsi_base = io->gsi_base;
    ioapic_base = io->address;

    ioapic = (volatile uint32_t *)mmio_map(ioapic_base, 4096, "IOAPIC");
    if (ioapic == NULL)
        return -1;

    /* Program the id from the MADT (bits 24..27). */
    uint32_t id = ioapic_read(IOAPIC_ID);
    id = (id & ~(IOAPIC_ID_MASK << IOAPIC_ID_SHIFT)) |
         (((uint32_t)io->id & IOAPIC_ID_MASK) << IOAPIC_ID_SHIFT);
    ioapic_write(IOAPIC_ID, id);

    const uint32_t ver = ioapic_read(IOAPIC_VER);
    ioapic_entries = ((ver >> IOAPIC_VER_ENTRIES_SHIFT) & IOAPIC_VER_ENTRIES_MASK) + 1u;

    /* Mask everything before routing anything. */
    for (uint32_t i = 0; i < ioapic_entries; i++)
    {
        ioapic_write(IOAPIC_REDTBL + 2 * i, IOAPIC_REDIR_MASK);
        ioapic_write(IOAPIC_REDTBL + 2 * i + 1, 0);
    }

    ioapic_ready = true;

    /* The IRQs the kernel actually uses today. */
    ioapic_route_irq(0, false); /* PIT: scheduler tick */
    ioapic_route_irq(1, false); /* PS/2 keyboard */

    return 0;
}

void ioapic_route_irq(uint8_t irq, bool masked)
{
    if (!ioapic_ready || irq >= MADT_MAX_ISA_IRQS)
        return;

    const struct madt_iso *iso = &ioapic_madt.isos[irq];
    const uint32_t gsi = iso->present ? iso->gsi : irq;

    if (gsi < ioapic_gsi_base || (gsi - ioapic_gsi_base) >= ioapic_entries)
        return;

    const uint32_t pin = gsi - ioapic_gsi_base;
    const uint16_t flags = iso->present ? iso->flags : 0;

    /* Default for ISA is edge, active high; the ISO bits override it. */
    const bool active_low =
        (flags & MADT_ISO_POLARITY_MASK) == MADT_ISO_POLARITY_ACTIVE_LOW;
    const bool level =
        (flags & MADT_ISO_TRIGGER_MASK) == MADT_ISO_TRIGGER_LEVEL;

    uint32_t low = 0x20u + irq; /* same vector as the 8259 path */
    if (active_low)
        low |= IOAPIC_REDIR_POLARITY;
    if (level)
        low |= IOAPIC_REDIR_TRIGGER;
    if (masked)
        low |= IOAPIC_REDIR_MASK;

    const uint32_t high = (lapic_id() & 0xFFu) << IOAPIC_REDIR_DEST_SHIFT;

    /* Mask while updating so the entry is never half-programmed. */
    const uint32_t reg = IOAPIC_REDTBL + 2 * pin;
    ioapic_write(reg, ioapic_read(reg) | IOAPIC_REDIR_MASK);
    ioapic_write(reg + 1, high);
    ioapic_write(reg, low);
}

uint32_t ioapic_phys_base(void)
{
    return ioapic_base;
}

uint32_t ioapic_redir_count(void)
{
    return ioapic_entries;
}
