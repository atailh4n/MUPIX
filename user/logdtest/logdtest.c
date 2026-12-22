// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/logdtest/logdtest.c - guest test for the logd service (plan 00 L3).
 *
 * Covers the L3 exit criteria against the real service through liblog:
 *   - write/query round trip with the peer-cred pid/generation,
 *   - severity, component, pid, event and source filters,
 *   - LOG_QUERY pagination with index/next_index,
 *   - the severity reserve: ERROR/FATAL are stored at the lower-severity
 *     cap and survive later INFO pressure,
 *   - kernel handoff: the console marker is stored exactly once,
 *   - query authority: own records work, another pid and a kernel-only
 *     source are EACCES without CAP_SYSLOG,
 *   - SIGKILL logd: a queued request and the stored records survive the
 *     restart, and the kernel handoff cursor is not replayed.
 *
 * The test adapts to the caller's authority instead of assuming it: with
 * CAP_SYSLOG it checks the privileged view, without it the same checks
 * assert the denial contract.  The boot image grants CAP_SYSLOG through
 * /etc/mupix/services.policy, never through uid 0.
 *
 * Every check prints FAIL on error; the final line is "logdtest: PASS" or
 * "logdtest: FAIL (n)".
 */
#include <cred.h>
#include <errno.h>
#include <ipc.h>
#include <log.h>
#include <log_client.h>
#include <log_proto.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <svc_ipc.h>
#include <unistd.h>

/* The errno-translating raw syscall entry (libc/src/errno.c). */
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);

#define SYS_PRINT 1

static log_client_t g_log;
static int g_failures;
static uint32_t g_my_pid;
static int g_svc_fd = -1;
static int g_have_syslog;

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("logdtest: FAIL: %s\n", what);
        g_failures++;
    }
}

/* check() for a count, so a failure says how many records were seen. */
static void check_count(int expected, int got, const char *what)
{
    if (got != expected)
    {
        printf("logdtest: FAIL: %s (expected %d, got %d)\n", what, expected,
               got);
        g_failures++;
    }
}

/* Like check() but reports the errno of the failed call. */
static void check_rc(int rc, const char *what)
{
    if (rc != 0)
    {
        printf("logdtest: FAIL: %s (errno %d)\n", what, errno);
        g_failures++;
    }
}

/* ------------------------------------------------------------------ */
/* Small string helpers (libc has no sprintf)                          */
/* ------------------------------------------------------------------ */

static size_t put_str(char *dst, size_t cap, size_t at, const char *s)
{
    while (s && *s && at + 1 < cap)
        dst[at++] = *s++;
    if (cap)
        dst[at < cap ? at : cap - 1] = '\0';
    return at;
}

static size_t put_u32(char *dst, size_t cap, size_t at, uint32_t v)
{
    char rev[12];
    size_t n = 0;

    do
    {
        rev[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && n < sizeof(rev));
    while (n && at + 1 < cap)
        dst[at++] = rev[--n];
    if (cap)
        dst[at < cap ? at : cap - 1] = '\0';
    return at;
}

/*
 * Names carry the writer's pid, so a second run in the same boot (or a
 * later boot against a preserved ring) never counts the earlier records.
 */
static void make_name(char *dst, size_t cap, const char *base)
{
    const size_t at = put_str(dst, cap, 0, base);
    put_u32(dst, cap, at, g_my_pid);
}

static void make_marker(char *dst, size_t cap, const char *prefix)
{
    const size_t at = put_str(dst, cap, 0, prefix);
    put_u32(dst, cap, at, g_my_pid);
}

/* LOG_WRITE is a one-way non-blocking send: retry while the server is busy. */
static int write_try(uint8_t severity, uint16_t event_id, int32_t error,
                     const char *component, const char *message, int tries)
{
    for (int i = 0; i < tries; i++)
    {
        if (log_write(&g_log, severity, event_id, error, component,
                      message) == 0)
            return 0;
        if (errno != EAGAIN)
            return -1;
        sleep(1);
    }
    errno = EAGAIN;
    return -1;
}

static int write_retry(uint8_t severity, uint16_t event_id, int32_t error,
                       const char *component, const char *message)
{
    return write_try(severity, event_id, error, component, message, 200);
}

/* ------------------------------------------------------------------ */
/* Record scan helpers                                                */
/* ------------------------------------------------------------------ */

typedef int (*record_cb_t)(const log_hdr_t *hdr, void *ctx);

/* Walk a LOG_QUERY reply buffer; returns 1 if cb stopped the walk. */
static int record_walk(const void *buf, size_t used, record_cb_t cb, void *ctx)
{
    size_t off = 0;

    while (off + sizeof(log_hdr_t) <= used)
    {
        const log_hdr_t *hdr = (const log_hdr_t *)((const uint8_t *)buf + off);
        if (!log_record_valid(hdr, used - off))
            return -1;
        if (cb && cb(hdr, ctx))
            return 1;
        off += log_record_size(hdr->msg_len);
    }
    return 0;
}

typedef struct
{
    const char *needle;
    int count;
    log_hdr_t first;
    int have_first;
} marker_count_t;

static int count_cb(const log_hdr_t *hdr, void *ctx)
{
    marker_count_t *m = (marker_count_t *)ctx;
    const size_t n = strlen(m->needle);

    if (hdr->msg_len == n && memcmp(log_record_msg(hdr), m->needle, n) == 0)
    {
        m->count++;
        if (!m->have_first)
        {
            m->first = *hdr;
            m->have_first = 1;
        }
    }
    return 0;
}

typedef struct
{
    int bad;
    int count;
    uint32_t pid;
} hdr_check_t;

static int pid_nonzero_cb(const log_hdr_t *hdr, void *ctx)
{
    hdr_check_t *c = (hdr_check_t *)ctx;
    c->count++;
    if (hdr->pid == 0)
        c->bad++;
    return 0;
}

static int pid_zero_cb(const log_hdr_t *hdr, void *ctx)
{
    hdr_check_t *c = (hdr_check_t *)ctx;
    c->count++;
    if (hdr->pid != 0)
        c->bad++;
    return 0;
}

static int pid_match_cb(const log_hdr_t *hdr, void *ctx)
{
    hdr_check_t *c = (hdr_check_t *)ctx;
    c->count++;
    if (hdr->pid != c->pid)
        c->bad++;
    return 0;
}

/* Ring accounting from a full scan (CAP_SYSLOG only). */
typedef struct
{
    uint64_t total;
    uint64_t reserved; /* ERROR/FATAL bytes */
    uint64_t records;
} ring_scan_t;

static int ring_scan_cb(const log_hdr_t *hdr, void *ctx)
{
    ring_scan_t *r = (ring_scan_t *)ctx;
    const uint64_t bytes = (uint64_t)log_record_size(hdr->msg_len);

    r->total += bytes;
    if (hdr->severity >= LOG_SEV_ERROR)
        r->reserved += bytes;
    r->records++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Service helpers                                                    */
/* ------------------------------------------------------------------ */

static int svc_status(const char *name, uint32_t *state, int *pid)
{
    mupix_ipc_msg_t m;

    if (g_svc_fd < 0)
        g_svc_fd = service_open(SVC_SERVICE_NAME, ACCESS_IPC_CALL);
    if (g_svc_fd < 0)
        return -1;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = SVC_OP_STATUS;
    svc_ipc_pack_name(m.words, name);
    m.deadline_ns = 2000000000ull;
    if (ipc_call_v2(g_svc_fd, &m) < 0)
        return -1;
    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
        return status;
    *state = (uint32_t)m.words[1];
    *pid = (int)(uint32_t)(m.words[1] >> 32);
    return 0;
}

/* Wait until the log service is READY at a pid other than old_pid. */
static int wait_log_ready(int old_pid)
{
    for (int i = 0; i < 800; i++)
    {
        uint32_t state = 0;
        int pid = -1;
        if (svc_status("logd", &state, &pid) == 0 &&
            state == SVC_STATE_READY && pid > 0 && pid != old_pid)
            return pid;
        sleep(1);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Query helpers                                                      */
/* ------------------------------------------------------------------ */

static uint8_t g_page[64 * 1024];

static int query(const log_filter_t *filter, uint32_t index,
                 uint32_t max_records, log_query_resp_t *resp)
{
    return log_query(&g_log, filter, index, max_records, g_page,
                     sizeof(g_page), resp);
}

static void filter_component(log_filter_t *filter, const char *component)
{
    log_filter_init(filter);
    filter->component_len = log_component_copy(filter->component, component);
}

/* Count exact-message markers in every page of a filter's result set. */
static int count_marker(const log_filter_t *filter, const char *needle,
                        int kernel_source)
{
    marker_count_t m;
    uint32_t index = 0;

    memset(&m, 0, sizeof(m));
    m.needle = needle;
    for (int round = 0; round < 64; round++)
    {
        log_query_resp_t resp;
        if (query(filter, index, 512, &resp) < 0)
            return -1;
        if (record_walk(g_page, resp.used_bytes, count_cb, &m) < 0)
            return -1;
        if (kernel_source)
        {
            hdr_check_t c = { 0, 0, 0 };
            if (record_walk(g_page, resp.used_bytes, pid_zero_cb, &c) < 0)
                return -1;
        }
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }
    return m.count;
}

/* Poll until at least @want markers are stored (or the query is denied). */
static int wait_marker(const log_filter_t *filter, const char *needle,
                       int want, int rounds)
{
    int n = -1;

    for (int i = 0; i < rounds; i++)
    {
        n = count_marker(filter, needle, 0);
        if (n < 0 || n >= want)
            break;
        sleep(1);
    }
    return n;
}

/* One full pass over the ring; -1 when the query fails. */
static int scan_ring(ring_scan_t *out)
{
    log_filter_t f;
    uint32_t index = 0;

    memset(out, 0, sizeof(*out));
    log_filter_init(&f);
    for (int round = 0; round < 64; round++)
    {
        log_query_resp_t resp;
        if (query(&f, index, 512, &resp) < 0)
            return -1;
        if (record_walk(g_page, resp.used_bytes, ring_scan_cb, out) < 0)
            return -1;
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static int open_log(void)
{
    for (int i = 0; i < 200; i++)
    {
        if (log_client_init(&g_log) == 0)
            return 0;
        sleep(5);
    }
    return -1;
}

static void test_basic(void)
{
    char marker[64];
    char comp[32];

    make_marker(marker, sizeof(marker), "LT-BASIC-");
    make_name(comp, sizeof(comp), "ltbasic");

    check(write_retry(LOG_SEV_INFO, LOG_EVENT_BOOT_STAGE, 0, comp, marker) == 0,
          "basic LOG_WRITE accepted");

    log_filter_t f;
    filter_component(&f, comp);
    check_count(1, wait_marker(&f, marker, 1, 10),
                "basic marker stored exactly once");

    marker_count_t m;
    memset(&m, 0, sizeof(m));
    m.needle = marker;
    log_query_resp_t resp;
    if (query(&f, 0, 16, &resp) == 0)
        (void)record_walk(g_page, resp.used_bytes, count_cb, &m);
    check(m.have_first, "basic reply carries the marker");
    if (m.have_first)
    {
        check(m.first.pid == g_my_pid, "record pid comes from peer cred");
        check(m.first.generation == 0, "record generation is the caller's");
        check(m.first.severity == LOG_SEV_INFO, "record severity");
        check(m.first.event_id == LOG_EVENT_BOOT_STAGE, "record event id");
    }

    /* Source filters: with CAP_SYSLOG both views are visible. */
    log_filter_t fk;
    log_query_resp_t src_resp;
    if (g_have_syslog)
    {
        log_filter_init(&fk);
        fk.source = LOG_SRC_KERNEL;
        check(query(&fk, 0, 256, &src_resp) == 0, "kernel-source query");
        hdr_check_t kc = { 0, 0, 0 };
        check(record_walk(g_page, src_resp.used_bytes, pid_zero_cb, &kc) >= 0,
              "kernel-source records valid");
        check(kc.count > 0 && kc.bad == 0, "kernel-source records have pid 0");

        log_filter_init(&fk);
        fk.source = LOG_SRC_USER;
        check(query(&fk, 0, 256, &src_resp) == 0, "user-source query");
        hdr_check_t uc = { 0, 0, 0 };
        check(record_walk(g_page, src_resp.used_bytes, pid_nonzero_cb, &uc) >=
                  0,
              "user-source records valid");
        check(uc.count > 0 && uc.bad == 0, "user-source records have a pid");
    }
    else
    {
        log_filter_init(&fk);
        fk.source = LOG_SRC_KERNEL;
        check(query(&fk, 0, 16, &src_resp) < 0 && errno == EACCES,
              "kernel-source query is EACCES without CAP_SYSLOG");
    }
}

static void test_pagination(void)
{
    char comp[16];

    make_name(comp, sizeof(comp), "lpage");
    log_filter_t f;
    filter_component(&f, comp);

    for (int i = 0; i < 5; i++)
    {
        char msg[32];
        size_t at = put_str(msg, sizeof(msg), 0, "PAGE-");
        put_u32(msg, sizeof(msg), at, (uint32_t)i);
        check(write_retry(LOG_SEV_INFO, 0, 0, comp, msg) == 0,
              "pagination write");
    }

    /* Poll the total: the five one-way writes are drained in order. */
    log_query_resp_t first;
    memset(&first, 0, sizeof(first));
    for (int i = 0; i < 10; i++)
    {
        if (query(&f, 0, 2, &first) == 0 && first.total == 5)
            break;
        sleep(1);
    }
    check(first.total == 5, "pagination total");
    check(first.count == 2, "page 1 count");
    check(first.next_index == 2, "page 1 next_index");

    marker_count_t m0, m1;
    memset(&m0, 0, sizeof(m0));
    memset(&m1, 0, sizeof(m1));
    m0.needle = "PAGE-0";
    m1.needle = "PAGE-1";
    (void)record_walk(g_page, first.used_bytes, count_cb, &m0);
    (void)record_walk(g_page, first.used_bytes, count_cb, &m1);
    check(m0.count == 1 && m1.count == 1, "page 1 carries records 0 and 1");
    check(m0.have_first && m1.have_first && m0.first.seq < m1.first.seq,
          "records are in sequence order");

    log_query_resp_t second;
    check(query(&f, first.next_index, 2, &second) == 0, "page 2 query");
    check(second.count == 2 && second.next_index == 4, "page 2 continues");

    log_query_resp_t last;
    check(query(&f, 4, 2, &last) == 0, "last page query");
    check(last.count == 1 && last.next_index == 5, "last page has one record");

    log_query_resp_t beyond;
    check(query(&f, 5, 2, &beyond) == 0, "beyond-the-end query");
    check(beyond.total == 5 && beyond.count == 0 && beyond.next_index == 5,
          "beyond the end is empty and stable");
}

static int fill_child(int id, int records)
{
    log_client_t c;
    char msg[400];
    char comp[8] = "lfill";

    if (log_client_init(&c) < 0)
        return 2;

    memset(msg, 'a' + (id % 26), sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';
    size_t at = put_str(msg, sizeof(msg), 0, "FILL-");
    at = put_u32(msg, sizeof(msg), at, (uint32_t)id);
    /* put_* terminate; refill the tail so the record is large enough to
     * create real ring pressure. */
    memset(msg + at, 'a' + (id % 26), sizeof(msg) - 1 - at);
    msg[sizeof(msg) - 1] = '\0';

    for (int i = 0; i < records; i++)
    {
        int stored = 0;
        for (int tries = 0; tries < 20; tries++)
        {
            if (log_write(&c, LOG_SEV_INFO, 0, 0, comp, msg) == 0)
            {
                stored = 1;
                break;
            }
            if (errno != EAGAIN)
                break;
            sleep(1);
        }
        /* The ring is full and refuses more INFO: pressure is reached. */
        if (!stored)
            break;
    }
    log_client_destroy(&c);
    return 0;
}

static void test_pressure(void)
{
    enum { CHILDREN = 6 };
    int pids[CHILDREN];

    for (int i = 0; i < CHILDREN; i++)
    {
        pids[i] = fork();
        if (pids[i] == 0)
            exit(fill_child(i, 150));
    }
    for (int i = 0; i < CHILDREN; i++)
    {
        int status = 0;
        if (pids[i] > 0)
            waitpid(pids[i], &status, 0);
    }
    sleep(2);

    log_stats_t st;
    check_rc(log_stats(&g_log, &st), "LOG_STATS after pressure");
    check(st.dropped > 0, "pressure produced drops");
    check(st.records > 0, "ring still holds records");
    check(st.capacity_bytes >= 64u * 1024u && st.capacity_records > 0,
          "reported ring capacity");

    if (g_have_syslog)
    {
        ring_scan_t scan;
        check_rc(scan_ring(&scan), "ring scan after pressure");
        const uint64_t lower =
            scan.total > scan.reserved ? scan.total - scan.reserved : 0;
        printf("logdtest: pressure bytes=%u records=%u dropped=%u "
               "lower=%u reserved=%u\n",
               (unsigned)st.bytes, (unsigned)st.records,
               (unsigned)st.dropped, (unsigned)lower,
               (unsigned)scan.reserved);
        check(lower <= (uint64_t)(st.capacity_bytes / 4u * 3u),
              "lower severities never use the ERROR/FATAL reserve");
    }
}

static void test_filters(void)
{
    char comp[16];

    make_name(comp, sizeof(comp), "lfilt");
    /* No ERROR record here: pinning one this early would let it block the
     * lower-severity ring long before the reserve test runs. */
    check(write_retry(LOG_SEV_DEBUG, 0, 0, comp, "FILT-DEBUG") == 0,
          "filter debug write");
    check(write_retry(LOG_SEV_WARN, 0, 0, comp, "FILT-WARN") == 0,
          "filter warn write");
    check(write_retry(LOG_SEV_WARN, LOG_EVENT_BLOCK_IO_ERROR, -5, comp,
                     "FILT-EVENT") == 0,
          "filter event write");

    /* All three must be stored before the filters mean anything. */
    log_filter_t f;
    filter_component(&f, comp);
    log_query_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    for (int i = 0; i < 10; i++)
    {
        if (query(&f, 0, 16, &resp) == 0 && resp.total >= 3)
            break;
        sleep(1);
    }
    check(resp.total >= 3, "all three filter records stored");

    f.min_severity = LOG_SEV_WARN;
    check_count(0, count_marker(&f, "FILT-DEBUG", 0),
                "min_severity drops DEBUG");
    check_count(1, count_marker(&f, "FILT-WARN", 0), "min_severity keeps WARN");
    check_count(1, count_marker(&f, "FILT-EVENT", 0),
                "min_severity keeps the event record");

    filter_component(&f, comp);
    f.event_id = LOG_EVENT_BLOCK_IO_ERROR;
    check_count(1, count_marker(&f, "FILT-EVENT", 0), "event filter matches");
    check_count(0, count_marker(&f, "FILT-WARN", 0), "event filter excludes");

    log_filter_init(&f);
    f.pid = g_my_pid;
    check(query(&f, 0, 256, &resp) == 0, "pid query");
    hdr_check_t pc = { 0, 0, g_my_pid };
    check(record_walk(g_page, resp.used_bytes, pid_match_cb, &pc) >= 0,
          "pid records valid");
    check(pc.count > 0 && pc.bad == 0, "pid filter is exact");
}

static void test_unauthorized(void)
{
    int result[2];
    int pid;

    if (pipe2(result, 0) < 0)
    {
        check(0, "unauthorized pipe");
        return;
    }

    const uint32_t parent_pid = g_my_pid;
    pid = fork();
    if (pid == 0)
    {
        close(result[0]);
        char verdict = 'S';
        log_client_t c;

        /* Capabilities, not the uid, are the authority under Auth-A.  The
         * uid change is best effort: a service token need not carry
         * CAP_SETUID, and dropping CAP_SYSLOG is what matters. */
        (void)setuid(1000);
        if (cap_drop(CAP_SYSLOG, CAP_SYSLOG, 0) < 0)
        {
            write(result[1], &verdict, 1);
            exit(1);
        }
        cred_info_t ci;
        if (getcred(&ci) == 0 && (ci.cap_effective & CAP_SYSLOG))
        {
            write(result[1], &verdict, 1);
            exit(1);
        }

        /*
         * The registry refuses non-root callers, so the child borrows the
         * endpoint handle it inherited instead of opening the service by
         * name.  logd itself is the authority for the query.
         */
        if (log_client_init_ep(&c, g_log.ep) < 0)
        {
            verdict = 'O';
            write(result[1], &verdict, 1);
            exit(2);
        }

        /* Own records stay readable without the capability. */
        log_filter_t own;
        log_filter_init(&own);
        own.pid = 0; /* the caller itself */
        log_query_resp_t resp;
        static uint8_t page[4096];
        const int own_rc =
            log_query(&c, &own, 0, 8, page, sizeof(page), &resp);

        /* Another process's records are not. */
        log_filter_t other;
        log_filter_init(&other);
        other.pid = parent_pid;
        const int other_rc =
            log_query(&c, &other, 0, 8, page, sizeof(page), &resp);
        const int other_err = errno;

        /* Neither are kernel records. */
        log_filter_t kern;
        log_filter_init(&kern);
        kern.source = LOG_SRC_KERNEL;
        const int kern_rc =
            log_query(&c, &kern, 0, 8, page, sizeof(page), &resp);
        const int kern_err = errno;

        verdict = (own_rc == 0 && other_rc < 0 && other_err == EACCES &&
                   kern_rc < 0 && kern_err == EACCES)
                      ? 'D'
                      : 'A';
        write(result[1], &verdict, 1);
        exit(0);
    }

    close(result[1]);
    char verdict = 0;
    if (pid > 0)
    {
        (void)read(result[0], &verdict, 1);
        int status = 0;
        waitpid(pid, &status, 0);
    }
    close(result[0]);
    check(verdict == 'D',
          "without CAP_SYSLOG: own query ok, other pid and kernel EACCES");
}

static void test_handoff_restart(void)
{
    /* A unique kernel-origin marker, then let logd drain it. */
    char kernel_marker[48];
    char line[64];
    size_t at = put_str(kernel_marker, sizeof(kernel_marker), 0, "LOGDTEST-K-");
    put_u32(kernel_marker, sizeof(kernel_marker), at, g_my_pid);
    at = put_str(line, sizeof(line), 0, kernel_marker);
    put_str(line, sizeof(line), at, "\n");
    (void)syscall(SYS_PRINT, (uintptr_t)line, 0, 0);

    log_filter_t kf;
    log_filter_init(&kf);
    kf.source = LOG_SRC_KERNEL;
    if (g_have_syslog)
    {
        int n = -1;
        for (int i = 0; i < 30; i++)
        {
            n = count_marker(&kf, kernel_marker, 1);
            if (n >= 1)
                break;
            sleep(1);
        }
        check_count(1, n, "kernel handoff stored the marker exactly once");
    }
    else
    {
        log_query_resp_t denied;
        check(query(&kf, 0, 16, &denied) < 0 && errno == EACCES,
              "kernel-source query is EACCES without CAP_SYSLOG");
    }

    /* A user marker that must survive the logd restart. */
    char comp[16];
    char user_marker[48];
    make_name(comp, sizeof(comp), "lpreserve");
    make_marker(user_marker, sizeof(user_marker), "LT-PRESERVE-");
    check(write_retry(LOG_SEV_INFO, 0, 0, comp, user_marker) == 0,
          "preserve marker write");
    log_filter_t uf;
    filter_component(&uf, comp);
    check_count(1, wait_marker(&uf, user_marker, 1, 10),
                "preserve marker stored exactly once");

    uint32_t state = 0;
    int logd_pid = -1;
    check(svc_status("logd", &state, &logd_pid) == 0 && logd_pid > 0,
          "logd pid is known");

    /* The child opens the endpoint now, issues its query only while logd is
     * dead, and must be served by the restarted instance. */
    int go[2], result[2];
    if (pipe2(go, 0) < 0 || pipe2(result, 0) < 0)
    {
        check(0, "restart test pipes");
        return;
    }
    const int need_visible = g_have_syslog;
    const int child = fork();
    if (child == 0)
    {
        close(go[1]);
        close(result[0]);
        char r = 'S';
        log_client_t c;

        if (log_client_init(&c) < 0)
        {
            write(result[1], &r, 1);
            exit(2);
        }
        r = 'R';
        write(result[1], &r, 1);

        char token;
        if (read(go[0], &token, 1) != 1)
            exit(3);

        log_filter_t f;
        filter_component(&f, comp);
        log_query_resp_t resp;
        static uint8_t page[4096];
        const int rc = log_query(&c, &f, 0, 8, page, sizeof(page), &resp);
        r = (rc == 0 && (!need_visible || resp.count >= 1)) ? 'Q' : 'X';
        write(result[1], &r, 1);
        exit(0);
    }

    close(go[0]);
    close(result[1]);
    char opened = 0;
    (void)read(result[0], &opened, 1);
    check(opened == 'R', "queue child opened the endpoint");

    check(kill(logd_pid, SIGKILL) == 0, "logd SIGKILL");
    sleep(5); /* the process is certainly gone before the child calls */

    const char token = 'K';
    (void)write(go[1], &token, 1);

    const int new_pid = wait_log_ready(logd_pid);
    check(new_pid > 0, "logd restarted");

    char served = 0;
    (void)read(result[0], &served, 1);
    check(served == 'Q', "queued query was served after the restart");
    close(go[1]);
    close(result[0]);
    int status = 0;
    waitpid(child, &status, 0);

    /* Stored records and the handoff cursor survived. */
    check_count(1, count_marker(&uf, user_marker, 0),
                "record survived the restart exactly once");
    if (g_have_syslog)
        check_count(1, count_marker(&kf, kernel_marker, 1),
                    "kernel handoff did not replay after the restart");
    else
    {
        log_query_resp_t denied;
        check(query(&kf, 0, 16, &denied) < 0 && errno == EACCES,
              "kernel-source query stays EACCES after the restart");
    }
}

static void test_reserve(void)
{
    char comp[16];
    char error_marker[512];
    char fatal_marker[48];

    make_name(comp, sizeof(comp), "lreserve");
    /* A long ERROR message makes the record large enough that storing it
     * above the 75% cap is unambiguous. */
    make_marker(error_marker, sizeof(error_marker), "LT-ERROR-");
    const size_t used = strlen(error_marker);
    memset(error_marker + used, 'e', sizeof(error_marker) - 1 - used);
    error_marker[sizeof(error_marker) - 1] = '\0';
    make_marker(fatal_marker, sizeof(fatal_marker), "LT-FATAL-");

    /* Fill the lower-severity area up to its cap first. */
    log_stats_t st;
    memset(&st, 0, sizeof(st));
    for (int i = 0; i < 200; i++)
    {
        if (log_stats(&g_log, &st) < 0)
            break;
        if (st.bytes + 80 > (uint64_t)(st.capacity_bytes / 4u * 3u))
            break;
        if (write_try(LOG_SEV_INFO, 0, 0, comp, "RESERVE-FILL", 3) < 0)
            break;
    }
    check(st.capacity_bytes > 0 &&
              st.bytes + 80 > (uint64_t)(st.capacity_bytes / 4u * 3u),
          "lower-severity area is at its cap");

    check(write_retry(LOG_SEV_ERROR, 0, -5, comp, error_marker) == 0,
          "ERROR write at the cap");
    log_filter_t f;
    filter_component(&f, comp);
    check_count(1, wait_marker(&f, error_marker, 1, 10),
                "ERROR stored in the reserve");
    check(log_stats(&g_log, &st) == 0 && st.bytes >
              (uint64_t)(st.capacity_bytes / 4u * 3u),
          "ERROR/FATAL may use the reserve");

    check(write_retry(LOG_SEV_FATAL, 0, 0, comp, fatal_marker) == 0,
          "FATAL write at the cap");
    check_count(1, wait_marker(&f, fatal_marker, 1, 10),
                "FATAL stored in the reserve");

    /* More INFO pressure must not push ERROR/FATAL out. */
    const int pid = fork();
    if (pid == 0)
        exit(fill_child(20, 40));
    int status = 0;
    if (pid > 0)
        waitpid(pid, &status, 0);
    sleep(2);

    check_count(1, count_marker(&f, error_marker, 0),
                "ERROR survived INFO pressure");
    check_count(1, count_marker(&f, fatal_marker, 0),
                "FATAL survived INFO pressure");
}

/* Run every L3 check against the live service; 0 when all pass. */
int main(void)
{
    g_my_pid = (uint32_t)getpid();

    cred_info_t ci;
    g_have_syslog = getcred(&ci) == 0 && (ci.cap_effective & CAP_SYSLOG);
    printf("logdtest: running %s CAP_SYSLOG\n",
           g_have_syslog ? "with" : "without");

    if (open_log() < 0)
    {
        printf("logdtest: FAIL: log service unavailable\n");
        return 1;
    }

    test_basic();
    test_pagination();
    test_filters();
    test_unauthorized();
    test_handoff_restart();
    test_pressure();
    test_reserve();

    if (g_failures)
    {
        printf("logdtest: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("logdtest: PASS\n");
    return 0;
}
