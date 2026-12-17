// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * clocktime.c - the time syscalls through musl.
 *
 * Prints the monotonic and realtime clocks, sleeps 100 ms, and measures
 * the elapsed monotonic delta.  A correct output proves that musl's
 * clock_gettime()/nanosleep() reach MUPIX syscalls 65 and 68 (they were
 * -ENOSYS stubs before the time syscalls existed).
 */
#include <stdio.h>
#include <time.h>

static long long ns_diff(const struct timespec *a, const struct timespec *b)
{
    return (long long)(b->tv_sec - a->tv_sec) * 1000000000LL +
           (long long)(b->tv_nsec - a->tv_nsec);
}

int main(void)
{
    struct timespec mono0, mono1, real, req = {0, 100000000}, rem = {0, 0};

    if (clock_gettime(CLOCK_MONOTONIC, &mono0) != 0 ||
        clock_gettime(CLOCK_REALTIME, &real) != 0)
    {
        perror("clock_gettime");
        return 1;
    }

    printf("clocktime: monotonic %lld.%09lld s\n",
           (long long)mono0.tv_sec, (long long)mono0.tv_nsec);
    printf("clocktime: realtime  %lld.%09lld s\n",
           (long long)real.tv_sec, (long long)real.tv_nsec);

    if (nanosleep(&req, &rem) != 0)
    {
        perror("nanosleep");
        return 1;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &mono1) != 0)
    {
        perror("clock_gettime");
        return 1;
    }

    const long long delta = ns_diff(&mono0, &mono1);

    printf("clocktime: slept 100 ms, monotonic delta %lld ms\n",
           delta / 1000000);

    if (delta < 90000000LL || delta > 500000000LL)
    {
        printf("clocktime: FAIL (delta out of range)\n");
        return 1;
    }
    printf("clocktime: PASS\n");
    return 0;
}
