// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/time.h>

/*
 * Pure time conversions shared by the kernel and the host test
 * (tests/test_time.c).  No kernel state, no arch headers: everything here
 * is arithmetic on the ABI types.
 *
 * Overflow policy: a value that does not fit is rejected (-1), never
 * silently truncated.  The scheduler's wake_tick is a uint32 compared as a
 * signed 32-bit difference, so a duration above INT32_MAX ticks (~248
 * days) would wake at the wrong time; time_timespec_to_ticks() rejects it.
 */

#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_TICK ((uint64_t)MUPIX_TICK_NS)

int time_clock_class(int clockid)
{
    switch (clockid)
    {
    case CLOCK_REALTIME:
        return TIME_CLOCK_REALTIME;
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_BOOTTIME:
        return TIME_CLOCK_MONOTONIC;
    default:
        return TIME_CLOCK_NONE;
    }
}

int time_timespec_valid(int64_t sec, int64_t nsec)
{
    return sec >= 0 && nsec >= 0 && nsec < (int64_t)NSEC_PER_SEC;
}

int time_timespec_to_ns(int64_t sec, int64_t nsec, uint64_t *ns)
{
    if (!ns || !time_timespec_valid(sec, nsec))
        return -1;

    if ((uint64_t)sec > (~(uint64_t)0) / NSEC_PER_SEC)
        return -1;

    const uint64_t base = (uint64_t)sec * NSEC_PER_SEC;

    if ((uint64_t)nsec > ~(uint64_t)0 - base)
        return -1;

    *ns = base + (uint64_t)nsec;
    return 0;
}

int time_timespec_to_ticks(int64_t sec, int64_t nsec, uint64_t *ticks)
{
    if (!ticks || !time_timespec_valid(sec, nsec))
        return -1;

    /* Round the sub-tick part up: 1 ns already needs one whole tick. */
    const uint64_t sub = ((uint64_t)nsec + NSEC_PER_TICK - 1) / NSEC_PER_TICK;

    if ((uint64_t)sec > (~(uint64_t)0 - sub) / (uint64_t)MUPIX_TICK_HZ)
        return -1;

    const uint64_t t = (uint64_t)sec * (uint64_t)MUPIX_TICK_HZ + sub;

    /* Signed 32-bit deadline arithmetic (kernel/mm/sched.c). */
    if (t > (uint64_t)0x7FFFFFFF)
        return -1;

    *ticks = t;
    return 0;
}

void time_ns_to_timespec(uint64_t ns, mupix_timespec_t *ts)
{
    if (!ts)
        return;
    ts->sec = (int64_t)(ns / NSEC_PER_SEC);
    ts->nsec = (int64_t)(ns % NSEC_PER_SEC);
}

void time_ticks_to_timespec(uint64_t ticks, mupix_timespec_t *ts)
{
    if (!ts)
        return;
    ts->sec = (int64_t)(ticks / MUPIX_TICK_HZ);
    ts->nsec = (int64_t)((ticks % MUPIX_TICK_HZ) * NSEC_PER_TICK);
}

void time_remainder(uint64_t deadline_ticks, uint64_t now_ticks,
                    mupix_timespec_t *rem)
{
    if (!rem)
        return;
    if (deadline_ticks <= now_ticks)
    {
        rem->sec = 0;
        rem->nsec = 0;
        return;
    }
    time_ticks_to_timespec(deadline_ticks - now_ticks, rem);
}
