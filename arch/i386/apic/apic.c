#include <arch/apic.h>
#include <arch/acpi.h>
#include <arch/acpi_madt.h>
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

static void apic_put_dec(uint32_t value)
{
    char buf[10];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }

    while (value > 0 && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (i > 0)
        console_putc(buf[--i]);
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

    if (lapic_init(info.local_apic_address) != 0)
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
    apic_put_dec(lapic_id());
    console_puts(", IOAPIC @0x");
    console_put_hex(ioapic_phys_base());
    console_puts(" ");
    apic_put_dec(ioapic_redir_count());
    console_puts(" lines, ");
    apic_put_dec(info.cpu_count);
    console_puts(info.cpu_count == 1 ? " CPU" : " CPUs");
    console_puts(", PIC masked\n");
}
