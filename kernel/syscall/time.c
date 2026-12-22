// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>

#include <kernel/errno.h>
#include <kernel/sched.h>
#include <kernel/time.h>

#include "internal.h"

/** sys_sleep - Sleep for n ticks (a0 = ticks) */
intptr_t sys_sleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (a0 > 0x7FFFFFFFu)
        return -EINVAL;
    sched_sleep((uint32_t)a0);
    return 0;
}

/*
 * POSIX time (kernel/time/timekeeper.c).
 *
 * The argument structs are two int64 fields (16 bytes) on both arches,
 * the same layout as the futex timeout.  Every pointer is validated
 * before use: NULL or unmapped is -EFAULT; an unknown clock id or a
 * malformed timespec is -EINVAL.  Sleeps are not interruptible yet, so
 * a completed nanosleep always reports a zero remainder.
 */
static intptr_t sleep_relative(int64_t sec, int64_t nsec, uintptr_t rem)
{
    uint64_t ticks;

    if (time_timespec_to_ticks(sec, nsec, &ticks) != 0)
        return -EINVAL;

    /* Validate the remainder buffer BEFORE sleeping: a bad pointer must
     * not cost the caller its sleep. */
    if (rem != 0 &&
        !paging_user_range_ok(rem, sizeof(mupix_timespec_t), true))
        return -EFAULT;

    if (ticks > 0)
        sched_sleep((uint32_t)ticks);

    if (rem != 0)
    {
        const mupix_timespec_t zero = {0, 0};

        if (copy_to_user((void *)rem, &zero, sizeof(zero)) < 0)
            return -EFAULT;
    }

    return 0;
}

/* 65 clock_gettime(clockid, tp) */
intptr_t sys_clock_gettime(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t ts;
    int clockid;

    if (arg_to_i32(a0, &clockid) < 0 ||
        time_clock_class(clockid) == TIME_CLOCK_NONE)
        return -EINVAL;
    if (a1 == 0 || !paging_user_range_ok(a1, sizeof(ts), true))
        return -EFAULT;

    const int64_t ns = time_clock_ns(clockid);

    if (ns < 0)
        return -EINVAL;

    time_ns_to_timespec((uint64_t)ns, &ts);

    if (copy_to_user((void *)a1, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

/* 66 clock_getres(clockid, tp): tp may be NULL (POSIX). */
intptr_t sys_clock_getres(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t ts;
    int clockid;

    if (arg_to_i32(a0, &clockid) < 0 ||
        time_clock_class(clockid) == TIME_CLOCK_NONE)
        return -EINVAL;
    if (a1 == 0)
        return 0;
    if (!paging_user_range_ok(a1, sizeof(ts), true))
        return -EFAULT;

    time_ns_to_timespec(time_clock_resolution_ns(), &ts);

    if (copy_to_user((void *)a1, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

/* 67 gettimeofday(tv, tz): tz is obsolete, only NULL is accepted. */
intptr_t sys_gettimeofday(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timeval_t tv;
    int64_t ns;

    if (a1 != 0)
        return -EINVAL;
    if (a0 == 0 || !paging_user_range_ok(a0, sizeof(tv), true))
        return -EFAULT;

    ns = time_realtime_ns();
    if (ns < 0)
        ns = 0;

    tv.sec = ns / 1000000000LL;
    tv.usec = (ns % 1000000000LL) / 1000LL;

    if (copy_to_user((void *)a0, &tv, sizeof(tv)) < 0)
        return -EFAULT;
    return 0;
}

/* 68 nanosleep(req, rem) */
intptr_t sys_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t req;

    if (a0 == 0 || !paging_user_range_ok(a0, sizeof(req), false))
        return -EFAULT;
    if (copy_from_user(&req, (const void *)a0, sizeof(req)) < 0)
        return -EFAULT;

    return sleep_relative(req.sec, req.nsec, a1);
}

/* 69 clock_nanosleep(clockid, flags, req, rem) */
intptr_t sys_clock_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;

    int clockid, flags;
    mupix_timespec_t req;

    if (arg_to_i32(a0, &clockid) < 0 || arg_to_i32(a1, &flags) < 0)
        return -EINVAL;

    /* POSIX requires at least these two; the sub-tick clocks are not
     * part of this call's contract. */
    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC)
        return -EINVAL;
    if (flags & ~TIMER_ABSTIME)
        return -EINVAL;

    if (a2 == 0 || !paging_user_range_ok(a2, sizeof(req), false))
        return -EFAULT;
    if (copy_from_user(&req, (const void *)a2, sizeof(req)) < 0)
        return -EFAULT;

    if (!(flags & TIMER_ABSTIME))
        return sleep_relative(req.sec, req.nsec, a3);

    /* Absolute: rem is unused (POSIX).  A deadline in the past returns
     * immediately. */
    uint64_t target_ns;

    if (time_timespec_to_ns(req.sec, req.nsec, &target_ns) != 0)
        return -EINVAL;

    int64_t now_ns = time_clock_ns(clockid);

    if (now_ns < 0)
        now_ns = 0;
    if (target_ns <= (uint64_t)now_ns)
        return 0;

    const uint64_t delta = target_ns - (uint64_t)now_ns;
    const uint64_t max_delta = (uint64_t)0x7FFFFFFFu * (uint64_t)MUPIX_TICK_NS;
    if (delta > max_delta)
        return -EINVAL;

    const uint64_t ticks = (delta + (uint64_t)MUPIX_TICK_NS - 1) /
                           (uint64_t)MUPIX_TICK_NS;

    if (ticks > (uint64_t)0x7FFFFFFF)
        return -EINVAL;

    sched_sleep((uint32_t)ticks);
    return 0;
}
