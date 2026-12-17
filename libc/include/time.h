/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _TIME_H
#define _TIME_H

#include <stdint.h>
#include <stddef.h>

/*
 * POSIX time (MUPIX syscalls 65..69).
 *
 * The argument structs are the LP64 Linux layout on BOTH architectures:
 * two int64 fields, 16 bytes.  On i386 that is deliberately NOT Linux's
 * 32-bit `long` form -- it matches the kernel's struct mupix_timespec,
 * which is shared with the futex timeout argument (see sdk/ABI.md).
 *
 * Clock ids: CLOCK_REALTIME (Unix epoch time), CLOCK_MONOTONIC
 * (seconds since boot), CLOCK_MONOTONIC_RAW and CLOCK_BOOTTIME (aliases
 * of CLOCK_MONOTONIC here).  The resolution is one 100 Hz tick (10 ms)
 * on i386 and the platform counter period on riscv64 (100 ns on QEMU).
 */

typedef int64_t time_t;
typedef int clockid_t;

struct timespec
{
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval
{
    int64_t tv_sec;
    int64_t tv_usec;
};

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7

/* clock_nanosleep: the request is an absolute time on its clock. */
#define TIMER_ABSTIME 1

int clock_gettime(clockid_t clockid, struct timespec *tp);
int clock_getres(clockid_t clockid, struct timespec *tp);
int gettimeofday(struct timeval *tv, void *tz);
int nanosleep(const struct timespec *req, struct timespec *rem);
int clock_nanosleep(clockid_t clockid, int flags, const struct timespec *req,
                    struct timespec *rem);

#endif /* _TIME_H */
