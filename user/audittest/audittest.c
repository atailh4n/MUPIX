// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/audittest/audittest.c - guest test for the audit sources (plan 00 L5).
 *
 * Pins the L12 contract end to end:
 *   1. an authorization denial produces one audit record, both from a
 *      userland service helper and from a kernel security check;
 *   2. the audit rate limiter keeps a burst of one sender+event to a
 *      single record per second and counts the suppressed rest;
 *   3. a record never carries secret material or non-zero hidden fields.
 */
#include <errno.h>
#include <log.h>
#include <log_client.h>
#include <log_proto.h>
#include <log_service.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static log_client_t g_log;
static log_service_t g_audit;
static uint8_t g_records[LOG_QUERY_MAX_BYTES];

static int failures;

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("audittest: check failed: %s\n", what);
        failures++;
    }
}

/* Milliseconds on the monotonic clock, without 64-bit division (i386
 * userland has no __udivdi3). */
static uint32_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)ts.tv_nsec / 1000000u;
}

/* Queue one SERVICE_CRASH audit record, retrying only while the queue is
 * full.  ERROR severity can always evict, so ring pressure cannot hide it. */
static int send_crash(int id)
{
    for (int tries = 0; tries < 400; tries++)
    {
        if (log_service_event(&g_audit, LOG_EVENT_SERVICE_CRASH, 0,
                              "burst claim %d", id) == 0)
            return 0;
        if (errno != EAGAIN)
            return -1;
        sleep(1);
    }
    return -1;
}

/* libc has no strstr(); a bounded scan is enough here. */
static int contains(const char *s, size_t len, const char *needle)
{
    const size_t n = strlen(needle);

    if (n == 0 || n > len)
        return 0;
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(s + i, needle, n) == 0)
            return 1;
    return 0;
}

typedef struct query_result
{
    uint32_t count;
    int      bad_record;
    int      bad_hidden;
    int      leaked;
    uint8_t  first_severity;
} query_result_t;

/*
 * Fetch every record of one event for this process and inspect it: whole
 * records only, zero reserved bytes and component padding, and no canary
 * anywhere in the header or message.
 */
static int query_event(uint16_t event, const char *canary,
                       query_result_t *out)
{
    log_filter_t f;
    log_query_resp_t rep;

    memset(out, 0, sizeof(*out));
    log_filter_init(&f);
    f.pid = (uint32_t)getpid();
    f.event_id = event;

    if (log_query(&g_log, &f, 0, LOG_QUERY_MAX_RECORDS, g_records,
                  sizeof(g_records), &rep) < 0)
        return -1;

    uint32_t off = 0;
    while (off + sizeof(log_hdr_t) <= rep.used_bytes)
    {
        const log_hdr_t *h = (const log_hdr_t *)(g_records + off);
        if (!log_record_valid(h, rep.used_bytes - off))
        {
            out->bad_record = 1;
            break;
        }
        const size_t rec = log_record_size(h->msg_len);
        const char *raw = (const char *)(g_records + off);

        if (h->reserved != 0 || h->pid != (uint32_t)getpid())
            out->bad_hidden = 1;
        for (uint32_t i = h->component_len; i < LOG_COMP_MAX; i++)
            if (h->component[i] != '\0')
                out->bad_hidden = 1;
        if (canary && contains(raw, rec, canary))
            out->leaked = 1;

        if (out->count == 0)
            out->first_severity = h->severity;
        out->count++;
        off += (uint32_t)rec;
    }
    return 0;
}

/* A kernel authz denial: an unprivileged child signals PID 1 and the
 * scheduler refuses with -EPERM.  The record is read from the kernel ring
 * with the SYS_DMESG cursor, never from logd. */
static void test_kernel_denial(void)
{
    static char text[256 * 1024];
    uint64_t cursor = 0;
    int n = dmesg(text, sizeof(text), &cursor);

    check(n >= 0, "kernel ring drain before the denial");

    const int child = fork();
    if (child == 0)
    {
        if (setuid(1000) != 0)
            exit(2);
        (void)kill(1, 0); /* denied: not the owner, no CAP_KILL */
        exit(0);
    }
    check(child > 0, "fork the unprivileged child");
    if (child > 0)
    {
        int status = 0;
        check(waitpid(child, &status, 0) == child, "reap the child");
    }

    sleep(1); /* one tick: the child's record is already committed */
    n = dmesg(text, sizeof(text), &cursor);
    check(n >= 0, "kernel ring drain after the denial");
    if (n > 0)
    {
        check(contains(text, (size_t)n, "event=257"),
              "kernel auth denial carries LOG_EVENT_AUTH_DENIED");
        check(contains(text, (size_t)n, "err=-1"),
              "kernel auth denial carries -EPERM");
        check(contains(text, (size_t)n, "sched"),
              "kernel auth denial names the scheduler");
    }
}

int main(void)
{
    static const char canary[] = "audit-canary-123";
    query_result_t q;
    log_stats_t before;
    log_stats_t after;

    if (log_client_init(&g_log) < 0)
    {
        printf("audittest: cannot reach logd: %d\n", errno);
        return 1;
    }
    if (log_service_open(&g_audit, "audittest") < 0)
    {
        printf("audittest: cannot open the audit client: %d\n", errno);
        log_client_destroy(&g_log);
        return 1;
    }

    /* 1. A userland authz denial: redacted, one record, WARN. */
    (void)log_service_event(&g_audit, LOG_EVENT_AUTH_DENIED, -EACCES,
                            "open denied password=hunter2 token=%s", canary); /* no-secret-log: test canary, redacted by the helper */
    check(query_event(LOG_EVENT_AUTH_DENIED, canary, &q) == 0,
          "query the auth denial");
    check(q.count == 1, "one auth denial record");
    check(!q.leaked, "auth denial record carries no secret");
    check(!q.bad_record, "auth denial record is well formed");
    check(!q.bad_hidden, "no hidden non-zero field");
    check(q.first_severity == LOG_SEV_WARN, "auth denial is WARN");

    /* 2. The kernel path: a real EPERM in the scheduler. */
    test_kernel_denial();

    /* 3. Rate limit: a burst of one sender+event stays near one per second. */
    check(log_stats(&g_log, &before) == 0, "read stats before the burst");
    const uint32_t burst_start = now_ms();
    int sent = 0;
    for (int i = 0; i < 20; i++)
        if (send_crash(i) == 0)
            sent++;
    const uint32_t burst_end = now_ms();
    check(log_stats(&g_log, &after) == 0, "read stats after the burst");

    check(sent == 20, "the whole burst was queued");
    check(query_event(LOG_EVENT_SERVICE_CRASH, 0, &q) == 0,
          "query the crash burst");
    check(q.count >= 1, "the first audit record is kept");
    const uint32_t span_s =
        burst_end > burst_start ? (burst_end - burst_start) / 1000u : 0;
    check(q.count <= span_s + 2, "the burst is rate limited");
    check(after.dropped >= before.dropped + (uint64_t)(sent - (int)q.count),
          "suppressed audit records are counted as dropped");
    if (q.count > span_s + 2 ||
        after.dropped < before.dropped + (uint64_t)(sent - (int)q.count))
        printf("audittest: burst sent=%d kept=%u dropped=%llu span_ms=%u\n",
               sent, (unsigned)q.count,
               (unsigned long long)(after.dropped - before.dropped),
               (unsigned)(burst_end - burst_start));

    /* A new window admits exactly one more record. */
    sleep(200); /* 2 s at the 100 Hz tick */
    check(send_crash(100) == 0, "queue one more after the window");
    query_result_t q2;
    check(query_event(LOG_EVENT_SERVICE_CRASH, 0, &q2) == 0,
          "query after the window");
    check(q2.count == q.count + 1, "the next window admits one more");

    log_service_close(&g_audit);
    log_client_destroy(&g_log);

    if (failures)
    {
        printf("audittest: FAIL (%d)\n", failures);
        return 1;
    }
    printf("audittest: PASS\n");
    return 0;
}
