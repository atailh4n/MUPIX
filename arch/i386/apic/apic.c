// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/apic.h>
#include <arch/acpi.h>
#include <kernel/acpi_madt.h>
#include <arch/io.h>
#include <arch/ioapic.h>
#include <arch/lapic.h>
#include <kernel/console.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * APIC bring-up (see arch/apic.h).
 *
 * The MADT is obtained from the ACPI layer and parsed immediately: the
 * pointer returned by acpi_find_table() may point into a temporary
 * window that the next lookup tears down, so nothing is cached past the
 * parse -- madt_info is a plain copy.
 */

static bool apic_active;
static struct madt_info apic_madt;

bool apic_enabled(void)
{
    return apic_active;
}

const struct madt_info *apic_madt_info(void)
{
    return apic_active ? &apic_madt : 0;
}

static void apic_fallback(const char *why)
{
    console_puts("[--] apic: ");
    console_puts(why);
    console_puts(", staying on the 8259\n");
}

void apic_init(void)
{
    if (!acpi_get_info()->present)
    {
        apic_fallback("MADT missing");
        return;
    }

    const uint8_t *madt = (const uint8_t *)acpi_find_table("APIC");
    if (madt == NULL)
    {
        apic_fallback("MADT missing");
        return;
    }

    uint32_t len = 0;
    memcpy(&len, madt + 4, sizeof(len)); /* SDT header length field */

    struct madt_info info;
    if (madt_parse(madt, len, &info) != 0)
    {
        apic_fallback("MADT malformed");
        return;
    }

    if (info.ioapic_count == 0)
    {
        apic_fallback("no IOAPIC in MADT");
        return;
    }

    /* Kept for smp_init(): the MADT pointer itself is temporary. */
    apic_madt = info;

    /*
     * Switch with interrupts off: no handler may observe a half-routed
     * IRQ, and apic_active must be set before the IOAPIC lines are live.
     */
    asm volatile("cli");

    /* 32-bit kernel can only map a 32-bit LAPIC physical address. */
    if ((info.local_apic_address >> 32) != 0)
    {
        asm volatile("sti");
        apic_fallback("LAPIC above 4 GiB");
        return;
    }

    if (lapic_init((uint32_t)info.local_apic_address) != 0)
    {
        asm volatile("sti");
        apic_fallback("LAPIC not usable");
        return;
    }

    if (ioapic_init(&info) != 0)
    {
        lapic_disable();
        asm volatile("sti");
        apic_fallback("IOAPIC not usable");
        return;
    }

    /* The IOAPIC owns IRQ0/IRQ1 now; keep the 8259 remapped but silent. */
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);

    apic_active = true;

    asm volatile("sti");

    console_puts("[OK] apic: LAPIC @0x");
    console_put_hex(lapic_phys_base());
    console_puts(" id ");
    console_putdec(lapic_id());
    console_puts(", IOAPIC @0x");
    console_put_hex(ioapic_phys_base());
    console_puts(" ");
    console_putdec(ioapic_redir_count());
    console_puts(" lines, ");
    console_putdec(info.cpu_count);
    console_puts(info.cpu_count == 1 ? " CPU" : " CPUs");
    console_puts(", PIC masked\n");
}
