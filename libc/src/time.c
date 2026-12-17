// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/*
 * POSIX time wrappers (MUPIX syscalls 65..69).
 *
 * The kernel takes the ABI structs of <time.h> directly (two int64
 * fields, 16 bytes on both arches), so no translation is needed; only
 * clock_nanosleep has four arguments, which goes through the five-word
 * syscall form with a padding word.
 *
 * Like every libc wrapper, a failure returns -1 with errno set.
 */

extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b,
                          uintptr_t c, uintptr_t d, uintptr_t e);

int clock_gettime(clockid_t clockid, struct timespec *tp)
{
    return (int)syscall(65, (uintptr_t)clockid, (uintptr_t)tp, 0);
}

int clock_getres(clockid_t clockid, struct timespec *tp)
{
    return (int)syscall(66, (uintptr_t)clockid, (uintptr_t)tp, 0);
}

int gettimeofday(struct timeval *tv, void *tz)
{
    return (int)syscall(67, (uintptr_t)tv, (uintptr_t)tz, 0);
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return (int)syscall(68, (uintptr_t)req, (uintptr_t)rem, 0);
}

int clock_nanosleep(clockid_t clockid, int flags, const struct timespec *req,
                    struct timespec *rem)
{
    return (int)syscall5(69, (uintptr_t)clockid, (uintptr_t)flags,
                         (uintptr_t)req, (uintptr_t)rem, 0);
}
