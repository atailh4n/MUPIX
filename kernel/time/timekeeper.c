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
static int realtime_from_rtc;

/* Counter value captured at the last tick by time_note_tick_counter(). */
static volatile uint64_t tick_counter_base;

/*
 * Anchor the sub-tick fraction.  Called by the arch timer handler on every
 * tick, right where the tick count advances.
 */
void time_note_tick_counter(void)
{
    tick_counter_base = arch_time_counter();
}

/* Sub-tick nanoseconds within the current tick, or 0 without a counter. */
static uint64_t sub_tick_ns(void)
{
    const uint64_t hz = arch_time_counter_hz();

    if (!hz)
        return 0;

    /* Counter units in one 100 Hz tick. */
    const uint64_t period = hz / MUPIX_TICK_HZ;
    if (!period)
        return 0;

    /*
     * Anchor read BEFORE the counter: a tick in between then yields a
     * fraction clamped below one period while the tick count is still the
     * old one - behind, never ahead, so the next call cannot go backwards.
     */
    const uint64_t base = tick_counter_base;
    uint64_t count = arch_time_counter() - base;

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
    const uint64_t ticks = sched_get_ticks();
    const uint64_t fine = sub_tick_ns();

    return ticks * (uint64_t)MUPIX_TICK_NS + fine;
}

int64_t time_realtime_ns(void)
{
    const uint64_t mono = time_monotonic_ns();
    const int64_t delta = (int64_t)(mono - monotonic_anchor_ns);

    return realtime_anchor_ns + delta;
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

void time_init(void)
{
    const int64_t rtc = arch_time_rtc_epoch();

    monotonic_anchor_ns = time_monotonic_ns();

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
