// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: time conversion helpers (kernel/time/time_math.c).
 *
 * The pure arithmetic shared with the clock syscalls is compiled on the
 * host: timespec/timeval layout, clock id mapping, validation, rounding
 * UP to ticks, overflow rejection and the remainder computation.
 */
#include <kernel/time.h>

#include <stddef.h>
#include <stdio.h>

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                        \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                        \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define NS_PER_SEC 1000000000ULL
#define NS_PER_TICK 10000000ULL

int main(void)
{
    mupix_timespec_t ts;
    uint64_t v;

    printf("time helpers:\n");

    /* ---- ABI layout: two int64 fields, 16 bytes on both arches ---- */
    CHECK("sizeof(mupix_timespec_t) == 16", sizeof(mupix_timespec_t) == 16);
    CHECK("timespec sec at 0", offsetof(mupix_timespec_t, sec) == 0);
    CHECK("timespec nsec at 8", offsetof(mupix_timespec_t, nsec) == 8);
    CHECK("sizeof(mupix_timeval_t) == 16", sizeof(mupix_timeval_t) == 16);
    CHECK("timeval sec at 0", offsetof(mupix_timeval_t, sec) == 0);
    CHECK("timeval usec at 8", offsetof(mupix_timeval_t, usec) == 8);

    /* ---- clock id mapping ---- */
    CHECK("CLOCK_REALTIME maps to realtime",
          time_clock_class(CLOCK_REALTIME) == TIME_CLOCK_REALTIME);
    CHECK("CLOCK_MONOTONIC maps to monotonic",
          time_clock_class(CLOCK_MONOTONIC) == TIME_CLOCK_MONOTONIC);
    CHECK("CLOCK_MONOTONIC_RAW maps to monotonic",
          time_clock_class(CLOCK_MONOTONIC_RAW) == TIME_CLOCK_MONOTONIC);
    CHECK("CLOCK_BOOTTIME maps to monotonic",
          time_clock_class(CLOCK_BOOTTIME) == TIME_CLOCK_MONOTONIC);
    CHECK("CLOCK_PROCESS_CPUTIME_ID is unknown",
          time_clock_class(CLOCK_PROCESS_CPUTIME_ID) == TIME_CLOCK_NONE);
    CHECK("CLOCK_THREAD_CPUTIME_ID is unknown",
          time_clock_class(CLOCK_THREAD_CPUTIME_ID) == TIME_CLOCK_NONE);
    CHECK("CLOCK_REALTIME_COARSE is unknown",
          time_clock_class(CLOCK_REALTIME_COARSE) == TIME_CLOCK_NONE);
    CHECK("CLOCK_MONOTONIC_COARSE is unknown",
          time_clock_class(CLOCK_MONOTONIC_COARSE) == TIME_CLOCK_NONE);
    CHECK("clockid -1 is unknown", time_clock_class(-1) == TIME_CLOCK_NONE);
    CHECK("clockid 8 is unknown", time_clock_class(8) == TIME_CLOCK_NONE);
    CHECK("clockid 100 is unknown", time_clock_class(100) == TIME_CLOCK_NONE);

    /* ---- validation ---- */
    CHECK("(0, 0) is valid", time_timespec_valid(0, 0) == 1);
    CHECK("(0, 1) is valid", time_timespec_valid(0, 1) == 1);
    CHECK("(1, 0) is valid", time_timespec_valid(1, 0) == 1);
    CHECK("(0, 999999999) is valid",
          time_timespec_valid(0, NS_PER_SEC - 1) == 1);
    CHECK("(0, 1e9) is invalid",
          time_timespec_valid(0, NS_PER_SEC) == 0);
    CHECK("negative sec is invalid", time_timespec_valid(-1, 0) == 0);
    CHECK("negative nsec is invalid", time_timespec_valid(0, -1) == 0);

    /* ---- timespec -> nanoseconds ---- */
    CHECK("0 ns", time_timespec_to_ns(0, 0, &v) == 0 && v == 0);
    CHECK("1 ns", time_timespec_to_ns(0, 1, &v) == 0 && v == 1);
    CHECK("1 s", time_timespec_to_ns(1, 0, &v) == 0 && v == NS_PER_SEC);
    CHECK("1.999999999 s",
          time_timespec_to_ns(1, 999999999, &v) == 0 && v == 1999999999ULL);
    CHECK("negative sec rejected", time_timespec_to_ns(-1, 0, &v) == -1);
    CHECK("nsec == 1e9 rejected", time_timespec_to_ns(0, NS_PER_SEC, &v) == -1);
    CHECK("INT64_MAX sec overflows",
          time_timespec_to_ns(INT64_MAX, 0, &v) == -1);
    CHECK("largest exact uint64 ns",
          time_timespec_to_ns(18446744073LL, 709551615, &v) == 0 &&
              v == UINT64_MAX);
    CHECK("one ns past UINT64_MAX is rejected",
          time_timespec_to_ns(18446744073LL, 709551616, &v) == -1);

    /* ---- timespec -> ticks (round up) ---- */
    CHECK("0 s -> 0 ticks", time_timespec_to_ticks(0, 0, &v) == 0 && v == 0);
    CHECK("1 ns -> 1 tick", time_timespec_to_ticks(0, 1, &v) == 0 && v == 1);
    CHECK("1 tick - 1 ns -> 1 tick",
          time_timespec_to_ticks(0, NS_PER_TICK - 1, &v) == 0 && v == 1);
    CHECK("exactly one tick -> 1 tick",
          time_timespec_to_ticks(0, NS_PER_TICK, &v) == 0 && v == 1);
    CHECK("one tick + 1 ns -> 2 ticks",
          time_timespec_to_ticks(0, NS_PER_TICK + 1, &v) == 0 && v == 2);
    CHECK("1 s -> 100 ticks", time_timespec_to_ticks(1, 0, &v) == 0 && v == 100);
    CHECK("0.999999999 s -> 100 ticks",
          time_timespec_to_ticks(0, 999999999, &v) == 0 && v == 100);
    CHECK("100 ms -> 10 ticks",
          time_timespec_to_ticks(0, 100000000, &v) == 0 && v == 10);
    CHECK("negative sec rejected", time_timespec_to_ticks(-1, 0, &v) == -1);
    CHECK("negative nsec rejected", time_timespec_to_ticks(0, -1, &v) == -1);
    CHECK("nsec == 1e9 rejected",
          time_timespec_to_ticks(0, NS_PER_SEC, &v) == -1);
    CHECK("INT64_MAX sec overflows",
          time_timespec_to_ticks(INT64_MAX, 0, &v) == -1);
    CHECK("more than INT32_MAX ticks rejected",
          time_timespec_to_ticks(21474837, 0, &v) == -1);
    CHECK("INT32_MAX ticks accepted",
          time_timespec_to_ticks(21474836, 470000000, &v) == 0 &&
              v == (uint64_t)INT32_MAX);

    /* ---- nanoseconds -> timespec ---- */
    time_ns_to_timespec(0, &ts);
    CHECK("0 ns -> {0,0}", ts.sec == 0 && ts.nsec == 0);
    time_ns_to_timespec(1, &ts);
    CHECK("1 ns -> {0,1}", ts.sec == 0 && ts.nsec == 1);
    time_ns_to_timespec(NS_PER_SEC, &ts);
    CHECK("1e9 ns -> {1,0}", ts.sec == 1 && ts.nsec == 0);
    time_ns_to_timespec(NS_PER_SEC + 1, &ts);
    CHECK("1e9+1 ns -> {1,1}", ts.sec == 1 && ts.nsec == 1);
    time_ns_to_timespec(UINT64_MAX, &ts);
    CHECK("UINT64_MAX ns splits exactly",
          ts.sec == 18446744073LL && ts.nsec == 709551615);

    /* ---- ticks -> timespec ---- */
    time_ticks_to_timespec(0, &ts);
    CHECK("0 ticks -> {0,0}", ts.sec == 0 && ts.nsec == 0);
    time_ticks_to_timespec(1, &ts);
    CHECK("1 tick -> 10 ms", ts.sec == 0 && ts.nsec == 10000000);
    time_ticks_to_timespec(99, &ts);
    CHECK("99 ticks -> 990 ms", ts.sec == 0 && ts.nsec == 990000000);
    time_ticks_to_timespec(100, &ts);
    CHECK("100 ticks -> 1 s", ts.sec == 1 && ts.nsec == 0);
    time_ticks_to_timespec(UINT64_MAX, &ts);
    CHECK("UINT64_MAX ticks does not overflow",
          ts.sec == 184467440737095516LL && ts.nsec == 150000000);

    /* ---- remainder ---- */
    time_remainder(10, 4, &ts);
    CHECK("remainder(10, 4) -> 6 ticks",
          ts.sec == 0 && ts.nsec == 60000000);
    time_remainder(4, 10, &ts);
    CHECK("past deadline -> zero", ts.sec == 0 && ts.nsec == 0);
    time_remainder(10, 10, &ts);
    CHECK("exact deadline -> zero", ts.sec == 0 && ts.nsec == 0);
    time_remainder(UINT64_MAX, 0, &ts);
    CHECK("huge remainder does not overflow",
          ts.sec == 184467440737095516LL && ts.nsec == 150000000);

    printf("time helpers: %s (%d failure%s)\n",
           failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
