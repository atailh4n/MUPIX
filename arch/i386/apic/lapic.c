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

/**
 * Local APIC (see arch/lapic.h).
 *
 * Register offsets are byte offsets from the LAPIC page; the page is
 * accessed as an array of volatile uint32_t.
 */

#define IA32_APIC_BASE_MSR 0x1Bu
#define APIC_BASE_ENABLE   (1u << 11)
#define APIC_BASE_BSP      (1u << 8)
#define APIC_BASE_MASK     0xFFFFF000u

/* Register offsets. */
#define LAPIC_ID       0x020u
#define LAPIC_TPR      0x080u
#define LAPIC_EOI      0x0B0u
#define LAPIC_SVR      0x0F0u
#define LAPIC_ESR      0x280u
#define LAPIC_ICR_LOW  0x300u
#define LAPIC_ICR_HIGH 0x310u
#define LAPIC_LVT_TIMER   0x320u
#define LAPIC_TIMER_INIT  0x380u
#define LAPIC_TIMER_CUR   0x390u
#define LAPIC_TIMER_DIV   0x3E0u
#define LAPIC_LVT_THERMAL 0x330u
#define LAPIC_LVT_PERF    0x340u
#define LAPIC_LVT_LINT0   0x350u
#define LAPIC_LVT_LINT1   0x360u
#define LAPIC_LVT_ERROR   0x370u

#define LAPIC_SVR_ENABLE  (1u << 8)
#define LAPIC_LVT_MASK    (1u << 16)
#define LAPIC_LVT_PERIODIC (1u << 17)

/* Divide configuration: value 3 selects the divide-by-16 clock. */
#define LAPIC_TIMER_DIV16 0x3u
#define LAPIC_TIMER_HZ    100u
#define PM_TIMER_HZ       3579545u
/*
 * Small enough that CALIB_COUNT * (PM_HZ/HZ) fits in 32 bits (no 64-bit
 * division in the freestanding kernel): 100000 * 35795 = 3.58e9.
 */
#define LAPIC_CALIB_COUNT 100000u

/* ICR low bits. */
#define LAPIC_ICR_DELIVERY_STATUS (1u << 12)
#define LAPIC_ICR_LEVEL_ASSERT    (1u << 14)
#define LAPIC_ICR_DM_INIT        (5u << 8)
#define LAPIC_ICR_DM_SIPI        (6u << 8)
#define LAPIC_ICR_DEST_SHIFT     24

/* Bounded spin for the delivery-status bit. */
#define LAPIC_ICR_SPIN 1000000u

static volatile uint32_t *lapic;
static uint32_t lapic_phys;
static bool lapic_ready;

/* Count for one 100 Hz period, measured once on the BSP. */
static uint32_t lapic_timer_count;

static inline uint32_t lapic_read(uint32_t off)
{
    return lapic[off / 4];
}

static inline void lapic_write(uint32_t off, uint32_t value)
{
    lapic[off / 4] = value;
}

static uint32_t rdmsr(uint32_t msr)
{
    uint32_t lo;
    uint32_t hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return lo;
}

static void wrmsr(uint32_t msr, uint32_t lo, uint32_t hi)
{
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static void lapic_configure(void)
{
    /*
     * Configure before enabling: mask every LVT source and set TPR 0
     * first, then set the SVR enable bit last.  Enabling the LAPIC with
     * an unmasked LINT0 can deliver a stale ExtINT/spurious interrupt
     * as soon as interrupts are re-enabled.
     */
    lapic_write(LAPIC_TPR, 0);

    lapic_write(LAPIC_LVT_TIMER, lapic_read(LAPIC_LVT_TIMER) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_THERMAL, lapic_read(LAPIC_LVT_THERMAL) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_PERF, lapic_read(LAPIC_LVT_PERF) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT0, lapic_read(LAPIC_LVT_LINT0) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT1, lapic_read(LAPIC_LVT_LINT1) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_ERROR, lapic_read(LAPIC_LVT_ERROR) | LAPIC_LVT_MASK);

    /* Clear the error status: write then read back (ESR). */
    lapic_write(LAPIC_ESR, 0);
    (void)lapic_read(LAPIC_ESR);

    /* Software-enable with the spurious vector. */
    lapic_write(LAPIC_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
}

int lapic_init(uint32_t madt_base)
{
    uint32_t base = rdmsr(IA32_APIC_BASE_MSR);
    uint32_t msr_base = base & APIC_BASE_MASK;

    /*
     * Enable the APIC if the firmware left it off.  The BSP bit is
     * authoritative: an AP must not take this path (it uses
     * lapic_init_ap()).
     */
    if (!(base & APIC_BASE_ENABLE))
    {
        wrmsr(IA32_APIC_BASE_MSR, base | APIC_BASE_ENABLE, 0);
        base |= APIC_BASE_ENABLE;
    }

    if (!(base & APIC_BASE_BSP))
        return -1;

    lapic_phys = (madt_base != 0) ? (madt_base & APIC_BASE_MASK) : msr_base;
    if (lapic_phys == 0)
        return -1;

    lapic = (volatile uint32_t *)mmio_map(lapic_phys, 4096, "LAPIC");
    if (lapic == NULL)
        return -1;

    lapic_configure();

    lapic_ready = true;
    return 0;
}

int lapic_init_ap(void)
{
    if (lapic == NULL)
        return -1;

    /*
     * Same physical LAPIC page, but each CPU sees its own registers
     * through it.  Do not touch lapic_ready: that is the BSP's state.
     */
    lapic_configure();
    return 0;
}

static int lapic_icr_idle(void)
{
    for (uint32_t i = 0; i < LAPIC_ICR_SPIN; i++)
    {
        if (!(lapic_read(LAPIC_ICR_LOW) & LAPIC_ICR_DELIVERY_STATUS))
            return 0;
    }
    return -1;
}

static int lapic_send_ipi(uint32_t apic_id, uint32_t low)
{
    if (lapic == NULL)
        return -1;

    if (lapic_icr_idle() != 0)
        return -1;

    lapic_write(LAPIC_ICR_HIGH, (apic_id & 0xFFu) << LAPIC_ICR_DEST_SHIFT);
    lapic_write(LAPIC_ICR_LOW, low);

    return lapic_icr_idle();
}

int lapic_send_init(uint32_t apic_id)
{
    /* INIT: delivery mode 5, level assert, edge trigger. */
    return lapic_send_ipi(apic_id, LAPIC_ICR_DM_INIT | LAPIC_ICR_LEVEL_ASSERT);
}

int lapic_send_sipi(uint32_t apic_id, uint8_t vector)
{
    /* STARTUP: delivery mode 6, level assert, edge trigger, vector. */
    return lapic_send_ipi(apic_id,
                          LAPIC_ICR_DM_SIPI | LAPIC_ICR_LEVEL_ASSERT | vector);
}

int lapic_send_ipi_all_others(uint8_t vector)
{
    if (lapic == NULL)
        return -1;
    if (lapic_icr_idle() != 0)
        return -1;

    /* Shorthand 3 (All Excluding Self), Fixed delivery mode (0), Level assert. */
    lapic_write(LAPIC_ICR_HIGH, 0);
    lapic_write(LAPIC_ICR_LOW, (3u << 18) | LAPIC_ICR_LEVEL_ASSERT | vector);
    return lapic_icr_idle();
}

void lapic_disable(void)
{
    if (lapic == NULL)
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
    return lapic ? ((lapic_read(LAPIC_ID) >> 24) & 0xFFu) : 0;
}

uint32_t lapic_phys_base(void)
{
    return lapic_phys;
}

void lapic_eoi(void)
{
    if (lapic)
        lapic_write(LAPIC_EOI, 0);
}

/* ------------------------------------------------------------------ */
/* LAPIC timer: one calibration on the BSP, periodic on every CPU      */
/* ------------------------------------------------------------------ */

int lapic_timer_calibrate(void)
{
    if (!lapic)
        return -1;

    const uint32_t flags = irq_disable_save();

    /* Masked one-shot, divisor 16. */
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LAPIC_LVT_MASK);
    lapic_write(LAPIC_TIMER_DIV, LAPIC_TIMER_DIV16);

    const struct acpi_info *info = acpi_get_info();
    uint32_t elapsed_pm = 0;

    if (info->pm_timer_supported)
    {
        const uint32_t mask = info->pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
        const uint32_t start = acpi_pm_timer_read();

        lapic_write(LAPIC_TIMER_INIT, LAPIC_CALIB_COUNT);
        while (lapic_read(LAPIC_TIMER_CUR) != 0)
            ;

        elapsed_pm = (acpi_pm_timer_read() - start) & mask;
    }
    else
    {
        /*
         * Fallback: PIT channel 0 in mode 0 with a 10 ms count.  The
         * counter is polled until it reaches zero (it stops there), so
         * the elapsed LAPIC counts are one 10 ms period.
         */
        const uint16_t pit = (uint16_t)(1193180u / 100u);

        outb(0x43, 0x30); /* channel 0, lobyte/hibyte, mode 0 */
        outb(0x40, pit & 0xFF);
        outb(0x40, (pit >> 8) & 0xFF);

        lapic_write(LAPIC_TIMER_INIT, LAPIC_CALIB_COUNT);
        for (;;)
        {
            outb(0x43, 0x00); /* latch */
            const uint8_t lo = inb(0x40);
            const uint8_t hi = inb(0x40);
            if ((uint16_t)(lo | (hi << 8)) == 0)
                break;
        }

        lapic_timer_count = LAPIC_CALIB_COUNT - lapic_read(LAPIC_TIMER_CUR);

        /* Restore the 100 Hz PIT tick for the pre-LAPIC timer window. */
        outb(0x43, 0x36);
        outb(0x40, pit & 0xFF);
        outb(0x40, (pit >> 8) & 0xFF);

        irq_restore(flags);
        return lapic_timer_count ? 0 : -1;
    }

    irq_restore(flags);

    if (elapsed_pm == 0)
        return -1;

    /*
     * counts/s = CALIB * PM_HZ / elapsed_pm; one 100 Hz period is 1/100 s.
     * The product is kept below 2^32 by the CALIB_COUNT choice above.
     */
    const uint32_t num = LAPIC_CALIB_COUNT * (PM_TIMER_HZ / LAPIC_TIMER_HZ);
    const uint32_t count = (num + elapsed_pm / 2) / elapsed_pm;

    if (count == 0)
        return -1;

    lapic_timer_count = count;

    console_puts("[OK] lapic timer: ");
    console_put_hex(count);
    console_puts(" counts / 10ms (PM ticks ");
    console_put_hex(elapsed_pm);
    console_puts(")\n");

    return 0;
}

void lapic_timer_start(void)
{
    if (!lapic || lapic_timer_count == 0)
        return;

    lapic_write(LAPIC_TIMER_DIV, LAPIC_TIMER_DIV16);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LAPIC_LVT_PERIODIC);
    lapic_write(LAPIC_TIMER_INIT, lapic_timer_count);
}

void lapic_timer_start_ap(void)
{
    lapic_timer_start();
}
