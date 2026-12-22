// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <kernel/sched.h>
#include <kernel/time.h>

/*
 * Kernel clock state.
 *
 * The monotonic clock is the 100 Hz scheduler tick plus, when the
 * platform provides a free-running counter (rdtime on riscv64), the
 * fraction of a tick since the LAST tick.  The fraction MUST be measured
 * from the counter value captured inside the tick handler
 * (time_note_tick_counter): an unanchored counter % period is free
 * running, so a tick landing between the tick-count read and the counter
 * read could make the value step backwards by almost a whole tick (seen
 * as ping RTTs of ~2^32 ns).  With the anchor and the order
 * ticks -> anchor -> counter, the value never decreases.
 *
 * The realtime clock is anchored ONCE at boot: the RTC is read, and
 * realtime = rtc + (monotonic - monotonic_at_anchor).  It therefore
 * advances with monotonic and does not follow later RTC drift or NTP
 * (there is no clock_settime).
 */

#define NSEC_PER_SEC 1000000000ULL
/*
 * Largest RTC epoch (in seconds) whose nanosecond value still fits in
 * int64_t: 9223372036 s is 2262-04-11.  A garbage CMOS read outside this
 * range is treated as "no RTC" rather than overflowing the anchor.
 */
#define RTC_MAX_EPOCH 9223372036LL

static uint64_t monotonic_anchor_ns;
static int64_t realtime_anchor_ns;
static uint64_t boot_realtime_ns;
static int realtime_from_rtc;
static int monotonic_ready;

/*
 * Seqlock-protected tick/counter pair plus a monotonic high-water mark so
 * CLOCK_MONOTONIC never observes a torn update or steps backwards across
 * CPUs.
 */
static volatile uint32_t time_seq;
static volatile uint64_t time_ticks;
static volatile uint64_t tick_counter_base;
static volatile uint64_t last_mono_ns;

/*
 * Publish the new global tick count and counter anchor atomically.  Called
 * ONLY by CPU 0 inside sched_tick() when the global tick advances.
 */
void time_tick_advance(uint64_t new_ticks)
{
    const uint32_t s = __atomic_load_n(&time_seq, __ATOMIC_RELAXED);

    __atomic_store_n(&time_seq, s + 1u, __ATOMIC_RELEASE); /* odd = writing */
    __atomic_store_n(&time_ticks, new_ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&tick_counter_base, arch_time_counter(), __ATOMIC_RELAXED);
    __atomic_store_n(&time_seq, s + 2u, __ATOMIC_RELEASE); /* even = ready */
}

/* Sub-tick nanoseconds within the current tick, or 0 without a counter. */
static uint64_t sub_tick_ns_from(uint64_t now_cnt, uint64_t base)
{
    const uint64_t hz = arch_time_counter_hz();

    if (!hz)
        return 0;

    /* Counter units in one 100 Hz tick. */
    const uint64_t period = hz / MUPIX_TICK_HZ;
    if (!period)
        return 0;

    /* Guard against minor cross-CPU counter skew (never underflow). */
    uint64_t count = (now_cnt >= base) ? (now_cnt - base) : 0;

    if (count >= period)
        count = period - 1;

    /*
     * count < hz/100, so count * 1e9 < hz * 1e7: no overflow for any
     * plausible timebase (hz up to ~1.8 GHz).
     */
    return (count * NSEC_PER_SEC) / hz;
}

uint64_t time_monotonic_ns(void)
{
    uint64_t ticks, base, now_cnt;
    uint32_t s1, s2;

    do
    {
        s1 = __atomic_load_n(&time_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u)
            continue;
        ticks = __atomic_load_n(&time_ticks, __ATOMIC_RELAXED);
        base = __atomic_load_n(&tick_counter_base, __ATOMIC_RELAXED);
        now_cnt = arch_time_counter();
        s2 = __atomic_load_n(&time_seq, __ATOMIC_ACQUIRE);
    } while (s1 != s2);

    const uint64_t fine = sub_tick_ns_from(now_cnt, base);
    const uint64_t ns = ticks * (uint64_t)MUPIX_TICK_NS + fine;

    /* Enforce strict non-decreasing monotonicity across all CPUs. */
    for (;;)
    {
        uint64_t prev = __atomic_load_n(&last_mono_ns, __ATOMIC_RELAXED);
        if (ns <= prev)
            return prev;
        if (__atomic_compare_exchange_n(&last_mono_ns, &prev, ns, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return ns;
    }
}

int64_t time_realtime_ns(void)
{
    const uint64_t mono = time_monotonic_ns();
    const int64_t delta = (int64_t)(mono - monotonic_anchor_ns);

    return realtime_anchor_ns + delta;
}

uint64_t time_boot_realtime_ns(void)
{
    return boot_realtime_ns;
}

int64_t time_clock_ns(int clockid)
{
    if (time_clock_class(clockid) == TIME_CLOCK_REALTIME)
        return time_realtime_ns();
    return (int64_t)time_monotonic_ns();
}

uint64_t time_clock_resolution_ns(void)
{
    const uint64_t hz = arch_time_counter_hz();

    if (!hz)
        return (uint64_t)MUPIX_TICK_NS;

    const uint64_t res = (NSEC_PER_SEC + hz - 1) / hz;
    return res ? res : 1;
}

int time_realtime_is_wall_clock(void)
{
    return realtime_from_rtc;
}

int time_monotonic_ready(void)
{
    return monotonic_ready;
}

void time_init(void)
{
    const int64_t rtc = arch_time_rtc_epoch();

    time_tick_advance(sched_get_ticks());
    monotonic_anchor_ns = time_monotonic_ns();
    monotonic_ready = 1;

    if (rtc > 0 && rtc <= RTC_MAX_EPOCH)
    {
        realtime_anchor_ns = rtc * (int64_t)NSEC_PER_SEC;
        realtime_from_rtc = 1;
    }
    else
    {
        /* No usable RTC: document the epoch and stay consistent. */
        realtime_anchor_ns = 0;
        realtime_from_rtc = 0;
    }
    /* Realtime at monotonic zero: the wall clock captured at boot. */
    boot_realtime_ns =
        realtime_anchor_ns > (int64_t)monotonic_anchor_ns
            ? (uint64_t)(realtime_anchor_ns - (int64_t)monotonic_anchor_ns)
            : 0;

    console_puts("[time] monotonic 100 Hz");
    if (arch_time_counter_hz())
    {
        console_puts(" + ");
        console_putdec((uint32_t)time_clock_resolution_ns());
        console_puts(" ns sub-tick");
    }
    else
    {
        console_puts(" (10 ms resolution)");
    }
    console_puts(", realtime ");
    if (realtime_from_rtc)
    {
        console_puts("from RTC: ");
        console_putdec((uint32_t)(realtime_anchor_ns / (int64_t)NSEC_PER_SEC));
        console_puts(" s");
    }
    else
    {
        console_puts("epoch 0 + monotonic (no RTC)");
    }
    console_putc('\n');
}
