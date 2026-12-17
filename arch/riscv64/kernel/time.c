// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/paging.h>
#include <arch/timer.h>
#include <kernel/fdt.h>
#include <kernel/time.h>

/*
 * riscv64 platform time hooks.
 *
 * Sub-tick time comes from rdtime (the timebase-frequency is known from
 * the device tree and the timer already proved the CSR usable at boot).
 *
 * The wall clock comes from a goldfish RTC node in the device tree when
 * one exists (compatible "google,goldfish-rtc"; QEMU virt exposes it when
 * started with -device goldfish_rtc).  The device reports NANOSECONDS
 * since the Unix epoch in two 32-bit registers; Linux's rtc-goldfish
 * driver divides by NSEC_PER_SEC for the same value.  Its MMIO window is
 * mapped through the direct map by paging.c's map_devices().
 *
 * Without the device there is no battery-backed clock: arch_time_rtc_epoch
 * returns -1 and the kernel anchors realtime at the Unix epoch (documented
 * in kernel/time/timekeeper.c).  Nothing here crashes or blocks on a
 * missing node.
 */

#define GOLDFISH_RTC_TIME_LOW  0x00
#define GOLDFISH_RTC_TIME_HIGH 0x04

static uint64_t rtc_base;
static int rtc_probed;

static uint32_t rtc_read32(uint32_t off)
{
    return *(volatile uint32_t *)(uintptr_t)(rtc_base + off);
}

static void rtc_probe(void)
{
    uint32_t node, len, addr_cells, size_cells;
    const void *reg;

    if (rtc_probed)
        return;
    rtc_probed = 1;

    if (fdt_find_compatible("google,goldfish-rtc", &node) != 0)
        return;

    fdt_cells(&addr_cells, &size_cells);
    reg = fdt_get_prop(node, "reg", &len);
    if (!reg || len < (addr_cells + size_cells) * 4)
        return;

    const uint64_t base = fdt_read_cells(reg, 0, addr_cells);

    if (base == 0)
        return;
    rtc_base = (uint64_t)DIRECT_MAP(base);
}

int64_t arch_time_rtc_epoch(void)
{
    rtc_probe();
    if (!rtc_base)
        return -1;

    /* Two 32-bit reads can tear across a 32-bit boundary: read the high
     * word on both sides of the low one and retry when it changed.  (The
     * low word always changes -- it counts nanoseconds -- so it cannot be
     * used as the stability check.) */
    uint32_t lo = 0, hi = 0;
    for (int attempt = 0; attempt < 3; attempt++)
    {
        const uint32_t hi_before = rtc_read32(GOLDFISH_RTC_TIME_HIGH);

        lo = rtc_read32(GOLDFISH_RTC_TIME_LOW);
        hi = rtc_read32(GOLDFISH_RTC_TIME_HIGH);
        if (hi == hi_before)
            break;
        if (attempt == 2)
            return -1;
    }

    const uint64_t ns = ((uint64_t)hi << 32) | lo;

    return (int64_t)(ns / 1000000000ULL);
}

uint64_t arch_time_counter(void)
{
    uint64_t t;

    __asm__ volatile("rdtime %0" : "=r"(t) : : "memory");
    return t;
}

uint64_t arch_time_counter_hz(void)
{
    return timer_frequency();
}
