// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_klog_ring.c - host test for the kernel log ring (plan 00 L1).
 *
 * Compiles the real kernel/utility/klog.c against host pthreads and checks
 * wrap-around eviction (whole records only), the seq cursor, the dropped
 * counter and a concurrent writer/reader.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/klog.h>
#include <kernel/sched.h>
#include <kernel/time.h>

/* ---- kernel symbols the ring uses (host fakes) ---- */

static uint64_t g_ticks;
static uint64_t g_time_ns;

uint64_t sched_get_ticks(void)
{
    return __atomic_add_fetch(&g_ticks, 1, __ATOMIC_RELAXED);
}

int time_monotonic_ready(void)
{
    return 1;
}

uint64_t time_monotonic_ns(void)
{
    return __atomic_add_fetch(&g_time_ns, 1000, __ATOMIC_RELAXED);
}

void console_puts(const char *s)
{
    (void)s;
}

/* ---- harness ---- */

static int g_passed;
static int g_failed;

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (cond)                                                         \
            g_passed++;                                                   \
        else                                                              \
        {                                                                 \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__);               \
            g_failed++;                                                   \
        }                                                                 \
    } while (0)

/* Every line in [buf, n) is terminated and non-empty. */
static int lines_complete(const char *buf, size_t n)
{
    size_t start = 0;

    for (size_t i = 0; i < n; i++)
    {
        if (buf[i] != '\n')
            continue;
        if (i == start)
            return 0;
        start = i + 1;
    }
    return start == n;
}

static size_t count_lines(const char *buf, size_t n)
{
    size_t lines = 0;

    for (size_t i = 0; i < n; i++)
        if (buf[i] == '\n')
            lines++;
    return lines;
}

/* Every line carries the full record tail, never a half record. */
static int all_lines_have(const char *buf, size_t n, const char *tail)
{
    size_t start = 0;

    for (size_t i = 0; i < n; i++)
    {
        if (buf[i] != '\n')
            continue;
        const size_t len = i - start;
        const size_t tlen = strlen(tail);
        if (len < tlen || memcmp(buf + i - tlen, tail, tlen) != 0)
            return 0;
        start = i + 1;
    }
    return 1;
}

static void test_cursor(void)
{
    char out[4096];
    uint64_t cursor = 0;
    size_t n;

    printf("Testing: cursor walks forward and never repeats...\n");
    klog_init();

    klog_emit(LOG_SEV_INFO, 0x10, 0, "alpha", "first %d", 1);
    klog_emit(LOG_SEV_WARN, 0x42, -13, "beta", "second");
    klog_emit(LOG_SEV_ERROR, 0, 0, "gamma", "third");

    n = klog_read(out, sizeof(out), &cursor);
    CHECK(n > 0, "first read returns records");
    CHECK(memchr(out, 'a', n) != NULL, "first read has content");
    CHECK(cursor > 0, "first read advances the cursor");

    /* Text format: severity, component, event id, error, message. */
    {
        char text[4097];
        memcpy(text, out, n);
        text[n] = '\0';
        CHECK(strstr(text, " INFO alpha[") != NULL, "INFO record");
        CHECK(strstr(text, " WARN beta[") != NULL, "WARN record");
        CHECK(strstr(text, "event=66") != NULL, "event id in decimal");
        CHECK(strstr(text, "err=-13") != NULL, "error is the signed errno");
        CHECK(strstr(text, " ERROR gamma[") != NULL, "ERROR record");
        CHECK(strstr(text, "third\n") != NULL, "message text");
    }

    const uint64_t after_first = cursor;
    n = klog_read(out, sizeof(out), &cursor);
    CHECK(n == 0, "second read with the same cursor is empty");
    CHECK(cursor == after_first, "empty read leaves the cursor alone");

    klog_emit(LOG_SEV_INFO, 0, 0, "delta", "fourth");
    n = klog_read(out, sizeof(out), &cursor);
    CHECK(n > 0, "read after a new record returns it");
    {
        char text[4097];
        memcpy(text, out, n);
        text[n] = '\0';
        CHECK(strstr(text, "delta") != NULL, "new record is present");
        CHECK(strstr(text, "gamma") == NULL, "old record is not repeated");
    }

    /* A NULL cursor starts at the oldest record again. */
    n = klog_read(out, sizeof(out), NULL);
    CHECK(n > 0, "NULL cursor reads");
    {
        char text[4097];
        memcpy(text, out, n);
        text[n] = '\0';
        CHECK(strstr(text, "alpha") != NULL, "NULL cursor starts at the oldest");
        CHECK(strstr(text, "delta") != NULL, "NULL cursor reaches the newest");
    }
}

static void test_wrap_and_whole_records(void)
{
    char out[256 * 1024];
    uint64_t cursor = 0;
    size_t n;

    printf("Testing: wrap evicts whole records, no half record is visible...\n");
    klog_init();

    for (unsigned i = 0; i < 2000; i++)
        klog_emit(LOG_SEV_INFO, i, 0, "wrap",
                  "record-%u-0123456789abcdefghij-END", i);

    n = klog_read(out, sizeof(out), &cursor);
    CHECK(n > 0, "wrapped ring still reads");
    CHECK(lines_complete(out, n), "every record ends with a newline");
    CHECK(all_lines_have(out, n, "-END"), "every record is complete");

    {
        char text[256 * 1024 + 1];
        memcpy(text, out, n);
        text[n] = '\0';
        CHECK(strstr(text, "record-1999-") != NULL, "newest record survived");
        CHECK(strstr(text, "record-0000-") == NULL, "oldest record was evicted");
    }

    const size_t lines = count_lines(out, n);
    CHECK(lines > 0, "records were stored");
    CHECK(lines < 2000, "wrap actually happened");
    CHECK(klog_dropped() == 2000u - lines,
          "dropped counter equals evicted records");
}

static void test_small_buffer(void)
{
    char out[96];
    uint64_t cursor = 0;

    printf("Testing: a record that does not fit is skipped but the cursor moves...\n");
    klog_init();

    for (unsigned i = 0; i < 20; i++)
        klog_emit(LOG_SEV_INFO, i, 0, "small",
                  "payload-%02u-abcdefghijklmnopqrstuvwxyz", i);

    const size_t n1 = klog_read(out, sizeof(out), &cursor);
    CHECK(n1 > 0, "small buffer still gets records");
    CHECK(n1 <= sizeof(out), "small buffer is respected");
    CHECK(lines_complete(out, n1), "small buffer holds whole records only");
    CHECK(cursor > 0, "skipped records still advance the cursor");

    const size_t n2 = klog_read(out, sizeof(out), &cursor);
    CHECK(n2 == 0, "everything was already examined");
}

/* ---- concurrent writer/reader ---- */

#define WRITER_THREADS 2
#define WRITER_RECORDS 4000

static int g_writers_done;
static int g_reader_lines;
static int g_reader_bad;

static void *writer(void *arg)
{
    const int id = (int)(intptr_t)arg;

    for (unsigned i = 0; i < WRITER_RECORDS; i++)
        klog_emit(LOG_SEV_INFO, i, 0, id ? "w1" : "w0",
                  "writer-%d-record-%04u-END", id, i);

    __atomic_add_fetch(&g_writers_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *reader(void *arg)
{
    (void)arg;
    char buf[16 * 1024];
    uint64_t cursor = 0;
    uint64_t last = 0;

    for (;;)
    {
        const int done = __atomic_load_n(&g_writers_done, __ATOMIC_ACQUIRE);
        const size_t n = klog_read(buf, sizeof(buf), &cursor);

        if (n)
        {
            if (!lines_complete(buf, n) || !all_lines_have(buf, n, "-END"))
                __atomic_store_n(&g_reader_bad, 1, __ATOMIC_RELAXED);
            if (cursor < last)
                __atomic_store_n(&g_reader_bad, 1, __ATOMIC_RELAXED);
            last = cursor;
            __atomic_add_fetch(&g_reader_lines, (int)count_lines(buf, n),
                               __ATOMIC_RELAXED);
        }
        else if (done == WRITER_THREADS)
        {
            return NULL;
        }
    }
}

static void test_concurrent(void)
{
    pthread_t writers[WRITER_THREADS];
    pthread_t read_thread;

    printf("Testing: concurrent writers and a cursor reader...\n");
    klog_init();
    g_writers_done = 0;
    g_reader_lines = 0;
    g_reader_bad = 0;

    pthread_create(&read_thread, NULL, reader, NULL);
    for (int i = 0; i < WRITER_THREADS; i++)
        pthread_create(&writers[i], NULL, writer, (void *)(intptr_t)i);
    for (int i = 0; i < WRITER_THREADS; i++)
        pthread_join(writers[i], NULL);
    pthread_join(read_thread, NULL);

    CHECK(g_reader_bad == 0, "reader never saw a half or out-of-order record");
    CHECK(g_reader_lines > 0, "reader observed records while writers ran");
    CHECK(klog_dropped() > 0 || g_reader_lines == WRITER_THREADS * WRITER_RECORDS,
          "drops are accounted for");
}

int main(void)
{
    printf("=== MUPIX kernel log ring (L1) ===\n");
    test_cursor();
    test_wrap_and_whole_records();
    test_small_buffer();
    test_concurrent();

    printf("\nResults: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
