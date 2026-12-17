// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side boot memory-map merge tests
 *
 * Compiles the real kernel/mm/memmap.c: the range merge that normalizes
 * the usable and reserved lists before they are logged and handed to the
 * PMM.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <kernel/memmap.h>

static int tests_passed;
static int tests_failed;

#define TEST_ASSERT(cond, msg)                        \
    do {                                              \
        if (cond) {                                   \
            printf("  PASS: %s\n", msg);               \
            tests_passed++;                           \
        } else {                                      \
            printf("  FAIL: %s\n", msg);               \
            tests_failed++;                           \
        }                                             \
    } while (0)

static bool ranges_equal(const memmap_range_t *a, const memmap_range_t *b,
                         size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (a[i].start != b[i].start || a[i].end != b[i].end)
            return false;
    }
    return true;
}

/* Merge @input and compare the first @want_count entries with @want. */
static void check(const char *name, const memmap_range_t *input, size_t count,
                  const memmap_range_t *want, size_t want_count)
{
    memmap_range_t buf[16];

    if (count > 16) {
        printf("  FAIL: %s (test buffer too small)\n", name);
        tests_failed++;
        return;
    }
    for (size_t i = 0; i < count; i++)
        buf[i] = input[i];

    const size_t got = memmap_range_merge(buf, count);

    const bool ok = got == want_count && ranges_equal(buf, want, want_count);
    if (ok) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        printf("  FAIL: %s (%zu range(s), expected %zu)\n", name, got,
               want_count);
        for (size_t i = 0; i < got; i++)
            printf("    got  [0x%llx, 0x%llx)\n",
                   (unsigned long long)buf[i].start,
                   (unsigned long long)buf[i].end);
        for (size_t i = 0; i < want_count; i++)
            printf("    want [0x%llx, 0x%llx)\n",
                   (unsigned long long)want[i].start,
                   (unsigned long long)want[i].end);
        tests_failed++;
    }
}

int main(void)
{
    printf("memmap merge tests\n");

    /* Empty input: nothing to merge, count stays zero. */
    {
        memmap_range_t buf[1] = { { 0, 0 } };
        TEST_ASSERT(memmap_range_merge(buf, 0) == 0, "empty input");
        TEST_ASSERT(memmap_range_merge(NULL, 0) == 0, "NULL input");
    }

    /* A single range is already minimal. */
    check("single range",
          (memmap_range_t[]){ { 0x1000, 0x2000 } }, 1,
          (memmap_range_t[]){ { 0x1000, 0x2000 } }, 1);

    /* Adjacent ranges coalesce: [a,b) + [b,c) = [a,c). */
    check("adjacent ranges",
          (memmap_range_t[]){ { 0x1000, 0x2000 }, { 0x2000, 0x3000 } }, 2,
          (memmap_range_t[]){ { 0x1000, 0x3000 } }, 1);

    /* Overlapping ranges take the union. */
    check("overlapping ranges",
          (memmap_range_t[]){ { 0x1000, 0x5000 }, { 0x3000, 0x8000 } }, 2,
          (memmap_range_t[]){ { 0x1000, 0x8000 } }, 1);

    /* Containment: the inner range disappears. */
    check("containment",
          (memmap_range_t[]){ { 0x1000, 0x9000 }, { 0x3000, 0x4000 } }, 2,
          (memmap_range_t[]){ { 0x1000, 0x9000 } }, 1);

    /* Unsorted input is sorted first; separate groups stay separate. */
    check("unsorted input",
          (memmap_range_t[]){ { 0x9000, 0xA000 }, { 0x1000, 0x2000 },
                              { 0x5000, 0x6000 }, { 0x1800, 0x2800 } }, 4,
          (memmap_range_t[]){ { 0x1000, 0x2800 }, { 0x5000, 0x6000 },
                              { 0x9000, 0xA000 } }, 3);

    /* Empty and inverted ranges are dropped. */
    check("empty ranges dropped",
          (memmap_range_t[]){ { 0x1000, 0x1000 }, { 0x2000, 0x1FFF },
                              { 0x3000, 0x4000 } }, 3,
          (memmap_range_t[]){ { 0x3000, 0x4000 } }, 1);

    /* The real riscv64 boot shape: OpenSBI entries and the conservative
     * span below the kernel image overlap into one range. */
    check("riscv64 reserved overlap",
          (memmap_range_t[]){ { 0x80000000, 0x80040000 },
                              { 0x80040000, 0x80060000 },
                              { 0x80000000, 0x80205000 } }, 3,
          (memmap_range_t[]){ { 0x80000000, 0x80205000 } }, 1);

    /* Touching and interleaved duplicates all collapse. */
    check("many duplicates",
          (memmap_range_t[]){ { 0x3000, 0x4000 }, { 0x1000, 0x3000 },
                              { 0x2000, 0x2500 }, { 0x1000, 0x2000 } }, 4,
          (memmap_range_t[]){ { 0x1000, 0x4000 } }, 1);

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
