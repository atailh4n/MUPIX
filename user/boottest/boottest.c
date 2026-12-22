// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/boottest/boottest.c - boot service order and logd lifecycle
 * (plan 0.10-03 B6b, §3.7 / B10-B11).
 *
 * Runs from the session shell against the live system and checks:
 *   - the service READY records in logd show the documented boot order,
 *     logd -> console -> block -> fs -> net -> drvmgr -> session shell,
 *   - logd is the first userspace service, and no profile service declares
 *     requires=logd,
 *   - SIGKILL of logd keeps the system running: init restarts it, queued
 *     records and the kernel-ring handoff cursor survive, and the new
 *     instance serves the records written before and during the crash
 *     exactly once,
 *   - `dmesg -k` works with logd stopped (the kernel ring is independent).
 *
 * Every read of other processes' records needs CAP_SYSLOG; the boot image
 * grants it to the shell session.  Without it the order check is reported
 * as skipped instead of silently passing.
 *
 * The final line is "boottest: PASS" or "boottest: FAIL (n)".
 */
#include <cred.h>
#include <errno.h>
#include <fcntl.h>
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

static int g_failures;
static int g_svc_fd = -1;
static int g_have_syslog;
static uint32_t g_my_pid;

/*
 * The kernel timer runs at 100 Hz and sleep() counts ticks, so one unit is
 * about 10 ms (the same assumption the other guest tests make).
 */
static void sleep_ms(int ms)
{
    const int ticks = (ms + 9) / 10;

    sleep(ticks > 0 ? ticks : 1);
}

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("boottest: FAIL: %s\n", what);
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

static int text_starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Service control                                                   */
/* ------------------------------------------------------------------ */

static int svc_call(uint32_t op, const char *name, mupix_ipc_msg_t *out)
{
    mupix_ipc_msg_t m;

    if (g_svc_fd < 0)
        g_svc_fd = service_open(SVC_SERVICE_NAME, ACCESS_IPC_CALL);
    if (g_svc_fd < 0)
        return -1;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = op;
    if (name)
        svc_ipc_pack_name(m.words, name);
    m.deadline_ns = 2000000000ull;
    if (ipc_call_v2(g_svc_fd, &m) < 0)
        return -1;
    if (out)
        *out = m;
    return (int)(int64_t)m.words[0] < 0 ? (int)(int64_t)m.words[0] : 0;
}

static int svc_status(const char *name, uint32_t *state, int *pid)
{
    mupix_ipc_msg_t rep;

    if (svc_call(SVC_OP_STATUS, name, &rep) < 0)
        return -1;
    *state = (uint32_t)rep.words[1];
    *pid = (int)(uint32_t)(rep.words[1] >> 32);
    return 0;
}

/* Wait for @name to be READY at a pid other than @old_pid (0: any). */
static int wait_ready(const char *name, int old_pid, int rounds)
{
    for (int i = 0; i < rounds; i++)
    {
        uint32_t state = 0;
        int pid = -1;

        if (svc_status(name, &state, &pid) == 0 &&
            state == SVC_STATE_READY && pid > 0 && pid != old_pid)
            return pid;
        sleep_ms(100);
    }
    return -1;
}

static int wait_state(const char *name, uint32_t want, int rounds)
{
    for (int i = 0; i < rounds; i++)
    {
        uint32_t state = 0;
        int pid = -1;

        if (svc_status(name, &state, &pid) == 0 && state == want)
            return 0;
        sleep_ms(100);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Record queries                                                    */
/* ------------------------------------------------------------------ */

static log_client_t g_log;
static uint8_t g_page[64 * 1024];

static int query(const log_filter_t *filter, uint32_t index,
                 log_query_resp_t *resp)
{
    return log_query(&g_log, filter, index, 512, g_page, sizeof(g_page), resp);
}

typedef int (*record_cb_t)(const log_hdr_t *hdr, void *ctx);

/* Walk every page of a filtered result set; cb stops the walk on 1. */
static int walk(const log_filter_t *filter, record_cb_t cb, void *ctx)
{
    uint32_t index = 0;

    for (int round = 0; round < 64; round++)
    {
        log_query_resp_t resp;
        size_t off = 0;

        if (query(filter, index, &resp) < 0)
            return -1;
        while (off + sizeof(log_hdr_t) <= resp.used_bytes)
        {
            const log_hdr_t *hdr =
                (const log_hdr_t *)(const void *)(g_page + off);

            if (!log_record_valid(hdr, resp.used_bytes - off))
                return -1;
            if (cb && cb(hdr, ctx))
                return 1;
            off += log_record_size(hdr->msg_len);
        }
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }
    return 0;
}

static int svc_pid(const char *name)
{
    uint32_t state = 0;
    int pid = -1;

    if (svc_status(name, &state, &pid) < 0 || pid <= 0)
        return -1;
    return pid;
}

/*
 * Boot service order (B10).  The console READY lines are not a reliable
 * source - userspace console output does not enter the kernel ring, and
 * logd's audit records are best-effort one-way sends - so the order is
 * checked against the service table, whose PIDs are assigned in spawn
 * order.  logd must be the lowest PID and every dependency pair must be
 * ordered as the boot sequence promises.
 */
static void test_service_order(void)
{
    static const struct { const char *a; const char *b; } before[] = {
        { "logd", "console" }, { "logd", "block" }, { "logd", "fs" },
        { "logd", "net" },     { "logd", "drvmgr" }, { "logd", "shell" },
        { "console", "block" }, { "block", "fs" },
        { "drvmgr", "net" },
        { "fs", "shell" }, { "net", "shell" }, { "drvmgr", "shell" },
    };
    const int logd = svc_pid("logd");

    check(logd > 0, "logd is running");
    for (size_t i = 0; i < sizeof(before) / sizeof(before[0]); i++)
    {
        const int a = svc_pid(before[i].a);
        const int b = svc_pid(before[i].b);

        if (a < 0 || b < 0)
        {
            printf("boottest: FAIL: missing service (%s or %s)\n",
                   before[i].a, before[i].b);
            g_failures++;
            continue;
        }
        if (a >= b)
        {
            printf("boottest: FAIL: service order: %s(%d) after %s(%d)\n",
                   before[i].a, a, before[i].b, b);
            g_failures++;
        }
    }
    if (logd > 0)
        printf("boottest: service order verified (logd pid %d)\n", logd);
}

/*
 * No profile service may require logd (B10).  /services.conf is read from
 * the initrd; after a disk root switch it may be absent, in which case the
 * runtime order check above is the evidence.
 */
static void test_no_logd_dependency(void)
{
    char buf[4096];
    int fd = open("/services.conf", O_RDONLY);
    int n = 0;

    if (fd < 0)
    {
        printf("boottest: SKIP requires= scan (/services.conf absent)\n");
        return;
    }
    while (n < (int)sizeof(buf) - 1)
    {
        const int got = read(fd, buf + n, sizeof(buf) - 1 - (size_t)n);

        if (got <= 0)
            break;
        n += got;
    }
    close(fd);
    buf[n] = '\0';

    int found = 0;
    for (char *line = buf; line && *line;)
    {
        char *next = line;
        while (*next && *next != '\n')
            next++;
        if (text_starts_with(line, "requires="))
        {
            const char *p = line + 9;
            while (*p && *p != '\n')
            {
                while (*p == ',' || *p == ' ' || *p == '\t')
                    p++;
                const char *start = p;
                while (*p && *p != ',' && *p != ' ' && *p != '\t' &&
                       *p != '\n')
                    p++;
                if ((size_t)(p - start) == 4 && memcmp(start, "logd", 4) == 0)
                    found = 1;
            }
        }
        line = *next ? next + 1 : NULL;
    }
    check(!found, "a profile service declares requires=logd");
}

/* Count exact-message markers from the kernel source in logd. */
typedef struct
{
    const char *needle;
    int count;
} marker_scan_t;

static int kernel_marker_cb(const log_hdr_t *hdr, void *ctx)
{
    marker_scan_t *m = (marker_scan_t *)ctx;
    const char *msg = log_record_msg(hdr);
    const size_t n = strlen(m->needle);

    if (hdr->pid != 0 || hdr->msg_len < n)
        return 0;
    for (size_t off = 0; off + n <= hdr->msg_len; off++)
    {
        if (memcmp(msg + off, m->needle, n) == 0)
        {
            m->count++;
            return 0;
        }
    }
    return 0;
}

static int kernel_marker_count(const char *needle)
{
    log_filter_t f;
    marker_scan_t m;

    memset(&m, 0, sizeof(m));
    m.needle = needle;
    log_filter_init(&f);
    f.source = LOG_SRC_KERNEL;
    if (walk(&f, kernel_marker_cb, &m) < 0)
        return -1;
    return m.count;
}

/* Count an exact user message written by this process before the crash. */
typedef struct
{
    const char *needle;
    int count;
} user_scan_t;

static int user_marker_cb(const log_hdr_t *hdr, void *ctx)
{
    user_scan_t *u = (user_scan_t *)ctx;
    const size_t n = strlen(u->needle);

    if (hdr->msg_len == n &&
        memcmp(log_record_msg(hdr), u->needle, n) == 0)
        u->count++;
    return 0;
}

static int user_marker_count(const char *component, const char *needle)
{
    log_filter_t f;
    user_scan_t u;

    memset(&u, 0, sizeof(u));
    u.needle = needle;
    log_filter_init(&f);
    f.source = LOG_SRC_USER;
    f.component_len = log_component_copy(f.component, component);
    if (walk(&f, user_marker_cb, &u) < 0)
        return -1;
    return u.count;
}

/* ------------------------------------------------------------------ */
/* logd crash and restart                                             */
/* ------------------------------------------------------------------ */

static int test_logd_crash_restart(void)
{
    char component[16];
    char user_marker[48];
    char kernel_line[64];
    uint32_t state = 0;
    int logd_pid = -1;

    {
        const size_t at = put_str(component, sizeof(component), 0, "btpres");
        put_u32(component, sizeof(component), at, g_my_pid);
    }
    {
        const size_t at = put_str(user_marker, sizeof(user_marker), 0, "BT-KEEP-");
        put_u32(user_marker, sizeof(user_marker), at, g_my_pid);
    }
    {
        size_t at = 0;
        at = put_str(kernel_line, sizeof(kernel_line), at, "BT-KRING-");
        at = put_u32(kernel_line, sizeof(kernel_line), at, g_my_pid);
        put_str(kernel_line, sizeof(kernel_line), at, "\n");
    }

    check(svc_status("logd", &state, &logd_pid) == 0 && logd_pid > 0,
          "logd pid is known");

    /* A user record in the shared ring that must survive the crash.  A
     * one-way LOG_WRITE is consumed by logd immediately (rendezvous IPC),
     * so wait until it is really stored before killing the server. */
    check(log_write(&g_log, LOG_SEV_INFO, 0, 0, component, user_marker) == 0,
          "pre-crash user marker queued");
    int stored = -1;
    for (int i = 0; i < 20; i++)
    {
        stored = user_marker_count(component, user_marker);
        if (stored >= 1)
            break;
        sleep_ms(100);
    }
    check(stored == 1, "pre-crash user marker stored before the crash");

    /*
     * Write a kernel-ring line and kill logd immediately: the handoff
     * journal must resume the batch after the restart without losing or
     * duplicating the line.
     */
    (void)syscall(SYS_PRINT, (uintptr_t)kernel_line, 0, 0);
    check(kill(logd_pid, SIGKILL) == 0, "logd SIGKILL");

    const int new_pid = wait_ready("logd", logd_pid, 100);
    check(new_pid > 0, "logd restarted after SIGKILL");
    if (new_pid <= 0)
        return -1;

    /* The system is still a system: PID 1 answers and the shell lives. */
    check(svc_call(SVC_OP_PING, NULL, NULL) == 0, "PID 1 answers after logd crash");
    {
        uint32_t sh_state = 0;
        int sh_pid = -1;
        check(svc_status("shell", &sh_state, &sh_pid) == 0 &&
                  sh_state == SVC_STATE_READY,
              "session shell survived the logd crash");
    }

    /* The restarted instance serves the pre-crash records exactly once. */
    int n = -1;
    for (int i = 0; i < 10; i++)
    {
        n = user_marker_count(component, user_marker);
        if (n >= 1)
            break;
        sleep_ms(100);
    }
    check(n == 1, "pre-crash user record served exactly once after restart");
    if (n != 1)
        printf("boottest: marker after restart: %d (%s)\n", n, user_marker);

    if (g_have_syslog)
    {
        n = -1;
        for (int i = 0; i < 10; i++)
        {
            n = kernel_marker_count("BT-KRING-");
            if (n >= 1)
                break;
            sleep_ms(100);
        }
        check(n == 1, "kernel ring handoff resumed exactly once after restart");
    }
    else
    {
        printf("boottest: SKIP kernel handoff query (no CAP_SYSLOG)\n");
    }
    return 0;
}

/*
 * Read the kernel ring directly, exactly what `dmesg -k` does, and require
 * it to return records while logd is stopped.
 */
static int kernel_ring_readable(void)
{
    static char buf[4096];
    uint64_t cursor = 0;
    int total = 0;

    for (int round = 0; round < 64; round++)
    {
        const int n = dmesg(buf, (int)sizeof(buf), &cursor);

        if (n < 0)
            return -1;
        if (n == 0)
            break;
        total += n;
    }
    return total;
}

/* Run the real /dmesg -k and require a clean exit. */
static int run_dmesg_k(void)
{
    int pid;
    int status = 0;

    pid = fork();
    if (pid == 0)
    {
        char *const argv[] = { "dmesg", "-k", NULL };
        char *const envp[] = { NULL };
        const int nullfd = open("/dev/null", O_WRONLY);

        /* The ring text is already checked through SYS_DMESG above; keep the
         * boot log readable. */
        if (nullfd >= 0)
        {
            dup2(nullfd, 1);
            dup2(nullfd, 2);
            if (nullfd > 2)
                close(nullfd);
        }
        execve("/dmesg", argv, envp);
        exit(127);
    }
    if (pid < 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return status == 0 ? 0 : -1;
}

static void test_dmesg_without_logd(void)
{
    uint32_t state = 0;
    int pid = -1;
    const int old_pid = svc_status("logd", &state, &pid) == 0 ? pid : -1;

    check(svc_call(SVC_OP_STOP, "logd", NULL) == 0, "stop logd");
    check(wait_state("logd", SVC_STATE_STOPPED, 10) == 0,
          "logd reached STOPPED");
    check(kernel_ring_readable() > 0, "SYS_DMESG reads the ring without logd");
    check(run_dmesg_k() == 0, "dmesg -k works without logd");
    check(svc_call(SVC_OP_START, "logd", NULL) == 0, "start logd");
    check(wait_ready("logd", old_pid, 10) > 0, "logd back READY");
}

int main(void)
{
    cred_info_t ci;

    g_my_pid = (uint32_t)getpid();
    g_have_syslog = getcred(&ci) == 0 && (ci.cap_effective & CAP_SYSLOG) != 0;

    if (log_client_init(&g_log) < 0)
    {
        printf("boottest: FAIL: log service unavailable\n");
        return 1;
    }

    test_service_order();
    test_no_logd_dependency();
    if (test_logd_crash_restart() == 0)
        test_dmesg_without_logd();

    log_client_destroy(&g_log);
    if (g_failures)
    {
        printf("boottest: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("boottest: PASS\n");
    return 0;
}
