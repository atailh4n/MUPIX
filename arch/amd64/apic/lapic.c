// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/lapic.h>
#include <arch/acpi.h>
#include <arch/io.h>
#include <arch/mmio.h>
#include <arch/spinlock.h>
#include <kernel/console.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * 64-bit Local APIC supporting BOTH xAPIC (MMIO) and x2APIC (MSR 0x800+off/16)
 * so modern Intel/AMD UEFI platforms that boot with x2APIC enabled work
 * without #GP faults.
 */

#define IA32_APIC_BASE_MSR 0x1Bu
#define APIC_BASE_BSP      (1ULL << 8)
#define APIC_BASE_X2APIC   (1ULL << 10)
#define APIC_BASE_ENABLE   (1ULL << 11)
#define APIC_BASE_MASK     0x000FFFFFFFFFF000ULL

#define LAPIC_ID          0x020u
#define LAPIC_TPR         0x080u
#define LAPIC_EOI         0x0B0u
#define LAPIC_SVR         0x0F0u
#define LAPIC_ESR         0x280u
#define LAPIC_ICR_LOW     0x300u
#define LAPIC_ICR_HIGH    0x310u
#define LAPIC_LVT_TIMER   0x320u
#define LAPIC_LVT_THERMAL 0x330u
#define LAPIC_LVT_PERF    0x340u
#define LAPIC_LVT_LINT0   0x350u
#define LAPIC_LVT_LINT1   0x360u
#define LAPIC_LVT_ERROR   0x370u
#define LAPIC_TIMER_INIT  0x380u
#define LAPIC_TIMER_CUR   0x390u
#define LAPIC_TIMER_DIV   0x3E0u

#define LAPIC_SVR_ENABLE   (1u << 8)
#define LAPIC_LVT_MASK     (1u << 16)
#define LAPIC_LVT_PERIODIC (1u << 17)

#define LAPIC_TIMER_DIV16  0x3u
#define LAPIC_TIMER_HZ     100u
#define PM_TIMER_HZ        3579545u
#define LAPIC_CALIB_COUNT  100000u

#define LAPIC_ICR_DELIVERY_STATUS (1u << 12)
#define LAPIC_ICR_LEVEL_ASSERT    (1u << 14)
#define LAPIC_ICR_DM_INIT         (5u << 8)
#define LAPIC_ICR_DM_SIPI         (6u << 8)
#define LAPIC_ICR_DEST_SHIFT      24
#define LAPIC_ICR_SPIN            1000000u

static volatile uint32_t *lapic;
static uint64_t lapic_phys;
static bool lapic_ready;
static bool x2apic_mode;
static uint32_t lapic_timer_count;

static inline uint32_t lapic_read(uint32_t off)
{
    if (x2apic_mode)
        return (uint32_t)rdmsr64(0x800u + (off >> 4));
    return lapic[off / 4];
}

static inline void lapic_write(uint32_t off, uint32_t value)
{
    if (x2apic_mode)
    {
        wrmsr64(0x800u + (off >> 4), value);
        return;
    }
    lapic[off / 4] = value;
}

static void lapic_configure(void)
{
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_TIMER, lapic_read(LAPIC_LVT_TIMER) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_THERMAL, lapic_read(LAPIC_LVT_THERMAL) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_PERF, lapic_read(LAPIC_LVT_PERF) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT0, lapic_read(LAPIC_LVT_LINT0) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT1, lapic_read(LAPIC_LVT_LINT1) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_ERROR, lapic_read(LAPIC_LVT_ERROR) | LAPIC_LVT_MASK);

    lapic_write(LAPIC_ESR, 0);
    if (!x2apic_mode)
        (void)lapic_read(LAPIC_ESR);

    lapic_write(LAPIC_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
}

int lapic_init(uint64_t madt_base)
{
    uint64_t base = rdmsr64(IA32_APIC_BASE_MSR);

    if (!(base & APIC_BASE_ENABLE))
    {
        base |= APIC_BASE_ENABLE;
        wrmsr64(IA32_APIC_BASE_MSR, base);
    }

    if (!(base & APIC_BASE_BSP))
        return -1;

    x2apic_mode = (base & APIC_BASE_X2APIC) != 0;
    lapic_phys = (madt_base != 0) ? (madt_base & APIC_BASE_MASK)
                                  : (base & APIC_BASE_MASK);

    if (!x2apic_mode)
    {
        if (lapic_phys == 0)
            return -1;
        lapic = (volatile uint32_t *)mmio_map((phys_addr_t)lapic_phys, 4096,
                                              "LAPIC");
        if (!lapic)
            return -1;
    }

    lapic_configure();
    lapic_ready = true;
    return 0;
}

int lapic_init_ap(void)
{
    if (!x2apic_mode && !lapic)
        return -1;

    uint64_t base = rdmsr64(IA32_APIC_BASE_MSR);
    if (!(base & APIC_BASE_ENABLE))
        base |= APIC_BASE_ENABLE;
    if (x2apic_mode)
        base |= APIC_BASE_X2APIC;
    wrmsr64(IA32_APIC_BASE_MSR, base);

    lapic_configure();
    return 0;
}

static int lapic_icr_idle(void)
{
    if (x2apic_mode)
        return 0;
    for (uint32_t i = 0; i < LAPIC_ICR_SPIN; i++)
    {
        if (!(lapic_read(LAPIC_ICR_LOW) & LAPIC_ICR_DELIVERY_STATUS))
            return 0;
    }
    return -1;
}

static int lapic_send_ipi(uint32_t apic_id, uint32_t low)
{
    if (x2apic_mode)
    {
        wrmsr64(0x830u, ((uint64_t)apic_id << 32) | low);
        return 0;
    }
    if (!lapic || lapic_icr_idle() != 0)
        return -1;
    lapic_write(LAPIC_ICR_HIGH, (apic_id & 0xFFu) << LAPIC_ICR_DEST_SHIFT);
    lapic_write(LAPIC_ICR_LOW, low);
    return lapic_icr_idle();
}

int lapic_send_init(uint32_t apic_id)
{
    return lapic_send_ipi(apic_id, LAPIC_ICR_DM_INIT | LAPIC_ICR_LEVEL_ASSERT);
}

int lapic_send_sipi(uint32_t apic_id, uint8_t vector)
{
    return lapic_send_ipi(apic_id,
                          LAPIC_ICR_DM_SIPI | LAPIC_ICR_LEVEL_ASSERT | vector);
}

int lapic_send_ipi_all_others(uint8_t vector)
{
    const uint32_t low = (3u << 18) | LAPIC_ICR_LEVEL_ASSERT | vector;
    if (x2apic_mode)
    {
        wrmsr64(0x830u, low);
        return 0;
    }
    if (!lapic || lapic_icr_idle() != 0)
        return -1;
    lapic_write(LAPIC_ICR_HIGH, 0);
    lapic_write(LAPIC_ICR_LOW, low);
    return lapic_icr_idle();
}

void lapic_disable(void)
{
    if (!x2apic_mode && !lapic)
        return;
    lapic_write(LAPIC_SVR, lapic_read(LAPIC_SVR) & ~LAPIC_SVR_ENABLE);
    lapic_ready = false;
}

bool lapic_enabled(void)
{
    return lapic_ready;
}

uint32_t lapic_id(void)
{
    if (x2apic_mode)
        return lapic_read(LAPIC_ID);
    return lapic ? ((lapic_read(LAPIC_ID) >> 24) & 0xFFu) : 0;
}

uint64_t lapic_phys_base(void)
{
    return lapic_phys;
}

void lapic_eoi(void)
{
    if (x2apic_mode || lapic)
        lapic_write(LAPIC_EOI, 0);
}

int lapic_timer_calibrate(void)
{
    if (!x2apic_mode && !lapic)
        return -1;

    const uint32_t flags = irq_disable_save();

    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LAPIC_LVT_MASK);
    lapic_write(LAPIC_TIMER_DIV, LAPIC_TIMER_DIV16);

    const struct acpi_info *info = acpi_get_info();
    uint64_t elapsed_pm = 0;

    if (info->pm_timer_supported)
    {
        const uint32_t mask = info->pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
        const uint32_t start = acpi_pm_timer_read();

        lapic_write(LAPIC_TIMER_INIT, LAPIC_CALIB_COUNT);
        for (uint32_t guard = 0; guard < 100000000u; guard++)
        {
            if (lapic_read(LAPIC_TIMER_CUR) == 0)
                break;
        }
        elapsed_pm = (acpi_pm_timer_read() - start) & mask;
    }
    else
    {
        const uint16_t pit = (uint16_t)(1193180u / 100u);

        outb(0x43, 0x30);
        outb(0x40, (uint8_t)(pit & 0xFFu));
        outb(0x40, (uint8_t)((pit >> 8) & 0xFFu));

        lapic_write(LAPIC_TIMER_INIT, LAPIC_CALIB_COUNT);
        for (uint32_t guard = 0; guard < 10000000u; guard++)
        {
            outb(0x43, 0x00);
            const uint8_t lo = inb(0x40);
            const uint8_t hi = inb(0x40);
            if ((uint16_t)(lo | ((uint16_t)hi << 8)) == 0)
                break;
        }

        lapic_timer_count = LAPIC_CALIB_COUNT - lapic_read(LAPIC_TIMER_CUR);

        outb(0x43, 0x36);
        outb(0x40, (uint8_t)(pit & 0xFFu));
        outb(0x40, (uint8_t)((pit >> 8) & 0xFFu));

        irq_restore(flags);
        return lapic_timer_count ? 0 : -1;
    }

    irq_restore(flags);

    if (elapsed_pm == 0)
        return -1;

    const uint64_t num = (uint64_t)LAPIC_CALIB_COUNT * (PM_TIMER_HZ / LAPIC_TIMER_HZ);
    const uint64_t count = (num + elapsed_pm / 2) / elapsed_pm;
    if (count == 0 || count > 0xFFFFFFFFULL)
        return -1;

    lapic_timer_count = (uint32_t)count;

    console_puts("[OK] lapic timer: ");
    console_put_hex(lapic_timer_count);
    console_puts(" counts / 10ms\n");
    return 0;
}

void lapic_timer_start(void)
{
    if ((!x2apic_mode && !lapic) || lapic_timer_count == 0)
        return;
    lapic_write(LAPIC_TIMER_DIV, LAPIC_TIMER_DIV16);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LAPIC_LVT_PERIODIC);
    lapic_write(LAPIC_TIMER_INIT, lapic_timer_count);
}

void lapic_timer_start_ap(void)
{
    lapic_timer_start();
}
