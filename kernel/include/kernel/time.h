// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_TIME_H
#define KERNEL_TIME_H

#include <stdint.h>

/**
 * Kernel timekeeping.
 *
 * The scheduler tick (100 Hz, sched_get_ticks()) is the time base:
 *
 *   monotonic = ticks * 10 ms + a sub-tick component when the platform
 *               has a cheap free-running counter (riscv64 rdtime).
 *               i386 has no calibrated counter here, so its resolution
 *               is exactly one tick (10 ms).
 *
 *   realtime  = rtc_epoch + (monotonic - monotonic_at_boot)
 *
 * The RTC is read ONCE at boot (i386 CMOS, riscv64 the goldfish RTC from
 * the device tree when present).  With no RTC the realtime clock starts
 * at the Unix epoch (0) plus monotonic time since boot; it is still
 * consistent (it advances with monotonic) but is not wall-clock time.
 *
 * The timespec/timeval argument structs are the LP64 Linux layout on
 * BOTH architectures: two int64 fields, 16 bytes.  This is the same
 * layout as struct futex_timespec (kernel/include/kernel/futex.h), so a
 * pointer can be shared between the futex and sleep paths.
 */

#define MUPIX_TICK_HZ 100
#define MUPIX_TICK_NS 10000000LL

typedef struct mupix_timespec
{
    int64_t sec;
    int64_t nsec;
} mupix_timespec_t;

typedef struct mupix_timeval
{
    int64_t sec;
    int64_t usec;
} mupix_timeval_t;

/* Clock ids (Linux numbers, shared with musl's time.h). */
#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7

/* clock_nanosleep flag: req is an absolute time on its clock. */
#define TIMER_ABSTIME 1

/* Clock classes: what the kernel actually serves. */
#define TIME_CLOCK_NONE     (-1)
#define TIME_CLOCK_REALTIME 0
#define TIME_CLOCK_MONOTONIC 1

/* ------------------------------------------------------------------ */
/* Pure conversion helpers (kernel/time/time_math.c, host-tested)      */
/* ------------------------------------------------------------------ */

/*
 * All helpers return 0 on success and -1 on failure; nothing is written
 * to the output on failure.
 */

/* Map a user clockid to TIME_CLOCK_REALTIME/MONOTONIC or TIME_CLOCK_NONE. */
int time_clock_class(int clockid);

/* sec >= 0, 0 <= nsec < 1e9. */
int time_timespec_valid(int64_t sec, int64_t nsec);

/*
 * Convert a timespec to nanoseconds.  Fails on an invalid timespec or
 * when sec*1e9+nsec does not fit in uint64_t.
 */
int time_timespec_to_ns(int64_t sec, int64_t nsec, uint64_t *ns);

/*
 * Convert a timespec to scheduler ticks, ROUNDING UP (a request shorter
 * than one tick sleeps one tick).  Fails on an invalid timespec, on
 * overflow, and when the result does not fit the signed 32-bit deadline
 * arithmetic of the scheduler (<= INT32_MAX ticks, ~248 days).
 */
int time_timespec_to_ticks(int64_t sec, int64_t nsec, uint64_t *ticks);

/* Split nanoseconds into a timespec (nsec in [0, 1e9)). */
void time_ns_to_timespec(uint64_t ns, mupix_timespec_t *ts);

/* Split ticks into a timespec (overflow-safe for any uint64_t). */
void time_ticks_to_timespec(uint64_t ticks, mupix_timespec_t *ts);

/*
 * Time left until @deadline_ticks, for the rem argument of a sleep that
 * was interrupted.  Zero when the deadline has passed.
 */
void time_remainder(uint64_t deadline_ticks, uint64_t now_ticks,
                    mupix_timespec_t *rem);

/* ------------------------------------------------------------------ */
/* Clock state (kernel/time/timekeeper.c)                              */
/* ------------------------------------------------------------------ */

/* Read the RTC once and anchor realtime to monotonic.  Call at boot. */
void time_init(void);

/* Nanoseconds since boot, including the platform sub-tick component. */
uint64_t time_monotonic_ns(void);

/*
 * True once time_init() has anchored the clocks.  Before that the precise
 * clock may not be readable yet (riscv64 probes rdtime first), so early
 * callers such as the kernel log use scheduler ticks instead.
 */
int time_monotonic_ready(void);

/* Unix-epoch nanoseconds (anchored at boot; see the file comment). */
int64_t time_realtime_ns(void);

/*
 * Wall-clock nanoseconds captured at boot (the RTC epoch), i.e. the
 * realtime value at monotonic time zero.  SYS_UPTIME reports it next to
 * the monotonic uptime so a reader can reconstruct "now".  Zero when the
 * platform had no usable RTC.
 */
uint64_t time_boot_realtime_ns(void);

/* Nanoseconds on @clockid (already validated by the caller). */
int64_t time_clock_ns(int clockid);

/* Resolution of the returned timestamps, in nanoseconds. */
uint64_t time_clock_resolution_ns(void);

/* True when the realtime clock came from an RTC. */
int time_realtime_is_wall_clock(void);

/* ------------------------------------------------------------------ */
/* Arch hooks (implemented per architecture)                           */
/* ------------------------------------------------------------------ */

/* Seconds since the Unix epoch from the boot RTC, or -1 if unavailable. */
int64_t arch_time_rtc_epoch(void);

/* Free-running counter for sub-tick interpolation, or a frequency of 0. */
uint64_t arch_time_counter(void);

/*
 * time_tick_advance - publish a new global tick count and counter anchor
 *
 * Called ONLY by CPU 0's timer handler inside sched_tick() when the global
 * tick count increments.  Updates (ticks, counter_base) atomically under a
 * seqlock so time_monotonic_ns() never observes a torn pair or steps back.
 */
void time_tick_advance(uint64_t new_ticks);
uint64_t arch_time_counter_hz(void);

#endif /* KERNEL_TIME_H */
