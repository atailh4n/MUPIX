// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/dmesgtest/dmesgtest.c - guest test for SYS_DMESG and the kernel ring
 * (plan 00 L1).
 *
 * Pins two invariants:
 *   1. Userspace console output never enters the kernel ring.  It is logd's
 *      protocol data, and re-ingesting it is the dmesg feedback loop.
 *   2. Kernel-origin output is logged, the cursor never repeats a record,
 *      and every cursor read advances past what it examined.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char buf[64 * 1024];

static int failures;

/* libc has no strstr(); a bounded memcmp scan is enough here. */
static int contains(const char *s, const char *needle)
{
    const size_t n = strlen(needle);
    const size_t len = strlen(s);

    if (n > len)
        return 0;
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(s + i, needle, n) == 0)
            return 1;
    return 0;
}

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("dmesgtest: check failed: %s\n", what);
        failures++;
    }
}

/* The errno-translating raw syscall entry (libc/src/errno.c). */
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);

int main(void)
{
    uint64_t cursor = 0;
    uint64_t drained;
    int n;

    /* Drain the ring once; the cursor now points at its newest record. */
    n = dmesg(buf, sizeof(buf), &cursor);
    check(n >= 0, "initial drain");
    drained = cursor;

    /*
     * Userspace console output goes through consrv to the console object.
     * It must NOT be re-ingested into the kernel ring.
     */
    printf("DMESGTEST-A\n");
    sleep(2);
    n = dmesg(buf, sizeof(buf), &cursor);
    check(n >= 0, "first round");
    check(!contains(buf, "DMESGTEST-A"),
          "userspace marker A is not in the kernel ring");

    /*
     * Kernel-origin output: SYS_PRINT is printed with console_puts, so it is
     * captured as a kernel record and must appear after the cursor.
     */
    (void)syscall(1, (uintptr_t)"DMESGTEST-B\n", 0, 0);
    sleep(2);
    n = dmesg(buf, sizeof(buf), &cursor);
    check(n >= 0, "second round");
    check(contains(buf, "DMESGTEST-B"), "second round sees kernel marker B");
    check(!contains(buf, "DMESGTEST-A"),
          "second round does not repeat userspace marker A");
    check(cursor > drained, "cursor advances past new records");
    if (n < 0 || !contains(buf, "DMESGTEST-B") || contains(buf, "DMESGTEST-A"))
        printf("dmesgtest: round2 n=%d cursor=%u\n", n, (unsigned)cursor);

    /* A third round must not repeat B either. */
    n = dmesg(buf, sizeof(buf), &cursor);
    check(n >= 0, "third round");
    check(!contains(buf, "DMESGTEST-B"), "third round does not repeat marker B");

    if (failures)
    {
        printf("dmesgtest: FAIL (%d)\n", failures);
        return 1;
    }
    printf("dmesgtest: PASS\n");
    return 0;
}
