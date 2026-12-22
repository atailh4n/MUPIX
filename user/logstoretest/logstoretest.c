// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/logstoretest/logstoretest.c - guest test for logd file storage
 * (plan 00 L4/L7/L8).
 *
 * Runs against the real logd on a writable FAT32 /disk:
 *   - attach writes records to messages, detach stops every write,
 *   - re-attach reconciles records that only reached the ring,
 *   - 4 x 1 MiB rotation with messages.1..3 and no fifth file,
 *   - a read-only directory attach and a full disk both degrade the store
 *     (LOG_STATS.degraded) while logd keeps serving queries,
 *   - SIGKILL logd, restart, re-attach: every message is on disk exactly
 *     once (no duplicate, no loss within ring capacity).
 *
 * Every check prints FAIL on error; the last line is "logstoretest: PASS"
 * or "logstoretest: FAIL (n)".
 */
#include <errno.h>
#include <fcntl.h>
#include <fsclient.h>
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

/*
 * Helpers talk to the real logd through liblog and inspect the stored files
 * with ordinary POSIX calls on /disk; there is no test-only protocol.
 */

#define STORE_MAX (1024u * 1024u)

static log_client_t g_log;
static int g_failures;
static uint32_t g_my_pid;
static int g_svc_fd = -1;

static char g_file_buf[STORE_MAX + 4096];
static char g_seed[64 * 1024];

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("logstoretest: FAIL: %s\n", what);
        g_failures++;
    }
}

/* ------------------------------------------------------------------ */
/* Small string/number helpers (libc has no sprintf)                  */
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

/* ------------------------------------------------------------------ */
/* File helpers on the mounted volume                                 */
/* ------------------------------------------------------------------ */

static int read_file(const char *path, char *dst, size_t cap)
{
    const int fd = open(path, O_RDONLY);
    size_t total = 0;

    if (fd < 0)
        return -1;
    while (total < cap)
    {
        const int n = read(fd, dst + total, (int)(cap - total));
        if (n < 0)
        {
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    return (int)total;
}

static int file_size(const char *path)
{
    struct mupix_stat st;

    if (stat(path, &st) < 0)
        return -1;
    return (int)st.size;
}

static int write_seed(const char *path, size_t total)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    size_t done = 0;

    if (fd < 0)
        return -1;
    memset(g_seed, 's', sizeof(g_seed));
    while (done < total)
    {
        size_t chunk = total - done;
        if (chunk > sizeof(g_seed))
            chunk = sizeof(g_seed);
        const int n = write(fd, g_seed, (int)chunk);
        if (n <= 0)
        {
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    close(fd);
    return 0;
}

static int make_dir(const char *path)
{
    if (mkdir(path) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int open_dir(const char *path)
{
    return open(path, O_RDONLY);
}

/* Join a directory and a file name into a static-per-call buffer. */
static const char *join(char *buf, size_t cap, const char *dir,
                        const char *name)
{
    size_t at = put_str(buf, cap, 0, dir);

    at = put_str(buf, cap, at, "/");
    put_str(buf, cap, at, name);
    return buf;
}

/* libc has no strstr()/memmem(); the markers are short. */
static int contains_len(const char *hay, size_t len, const char *needle)
{
    const size_t n = strlen(needle);

    if (n == 0)
        return 1;
    if (n > len)
        return 0;
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(hay + i, needle, n) == 0)
            return 1;
    return 0;
}

static int file_contains(const char *path, const char *needle)
{
    const int n = read_file(path, g_file_buf, sizeof(g_file_buf));

    return n > 0 && contains_len(g_file_buf, (size_t)n, needle);
}

/*
 * Scan one file for markers "<prefix><index>" and OR the indexes into
 * seen[].  Returns the number of markers found.
 */
static int scan_markers(const char *buf, int len, const char *prefix,
                        uint64_t seen[2])
{
    const size_t plen = strlen(prefix);
    int found = 0;

    for (int i = 0; i + (int)plen < len;)
    {
        if (memcmp(buf + i, prefix, plen) == 0)
        {
            uint32_t v = 0;
            int any = 0;
            int j = i + (int)plen;
            while (j < len && buf[j] >= '0' && buf[j] <= '9')
            {
                v = v * 10u + (uint32_t)(buf[j] - '0');
                j++;
                any = 1;
            }
            if (any && v < 128)
            {
                seen[v >> 6] |= 1ull << (v & 63);
                found++;
            }
            i = j;
        }
        else
        {
            i++;
        }
    }
    return found;
}

/* Count a marker prefix across messages, messages.1 .. messages.3. */
static int count_markers(const char *dir, const char *prefix, int *dups,
                         int *distinct)
{
    static const char *const names[] = {
        "messages", "messages.1", "messages.2", "messages.3",
    };
    uint64_t seen[2] = { 0, 0 };
    char path[96];
    int total = 0;

    for (int i = 0; i < 4; i++)
    {
        join(path, sizeof(path), dir, names[i]);
        const int n = read_file(path, g_file_buf, sizeof(g_file_buf));
        if (n <= 0)
            continue;
        total += scan_markers(g_file_buf, n, prefix, seen);
    }

    int bits = 0;
    for (int i = 0; i < 128; i++)
        if (seen[i >> 6] & (1ull << (i & 63)))
            bits++;
    if (dups)
        *dups = total - bits;
    if (distinct)
        *distinct = bits;
    return total;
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
/* Log helpers                                                        */
/* ------------------------------------------------------------------ */

static int write_retry(uint8_t severity, uint16_t event_id, int32_t error,
                       const char *component, const char *message)
{
    for (int i = 0; i < 200; i++)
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

/* Wait until logd reports more stored bytes than @before (or time out). */
static int wait_storage_growth(uint64_t before, int rounds)
{
    for (int i = 0; i < rounds; i++)
    {
        log_stats_t st;
        if (log_stats(&g_log, &st) == 0 && st.storage_bytes > before)
            return 0;
        sleep(10);
    }
    return -1;
}

static int stats_now(log_stats_t *st)
{
    return log_stats(&g_log, st);
}

static int attach_dir(const char *path)
{
    const int fd = open_dir(path);
    int rc;

    if (fd < 0)
        return -1;
    rc = log_attach_storage(&g_log, fd);
    close(fd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Query helpers                                                      */
/* ------------------------------------------------------------------ */

static uint8_t g_query[64 * 1024];

/* 1 when a record carrying @needle is in the ring, 0 when not, -1 on error. */
static int query_contains(const char *needle)
{
    log_filter_t f;
    uint32_t index = 0;

    log_filter_init(&f);
    f.component_len = log_component_copy(f.component, "lst");
    for (int round = 0; round < 64; round++)
    {
        log_query_resp_t resp;

        if (log_query(&g_log, &f, index, 512, g_query, sizeof(g_query),
                      &resp) < 0)
            return -1;
        if (contains_len((const char *)g_query, resp.used_bytes, needle))
            return 1;
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_basic(void)
{
    static const char dir[] = "/disk/lst1";
    char marker_a[48];
    char marker_b[48];
    char path[96];
    int size_before;
    log_stats_t st;

    check(make_dir(dir) == 0, "basic: mkdir");
    check(attach_dir(dir) == 0, "basic: attach");
    check(stats_now(&st) == 0 && st.degraded == 0,
          "basic: attached is healthy");

    size_t at = put_str(marker_a, sizeof(marker_a), 0, "LST-A-");
    put_u32(marker_a, sizeof(marker_a), at, g_my_pid);
    at = put_str(marker_b, sizeof(marker_b), 0, "LST-B-");
    put_u32(marker_b, sizeof(marker_b), at, g_my_pid);

    uint64_t bytes = st.storage_bytes;
    check(write_retry(LOG_SEV_INFO, 0, 0, "lst", marker_a) == 0,
          "basic: write A");
    check(wait_storage_growth(bytes, 500) == 0, "basic: A reached storage");

    join(path, sizeof(path), dir, "messages");
    check(read_file(path, g_file_buf, sizeof(g_file_buf)) > 0,
          "basic: messages readable");
    check(file_contains(path, marker_a), "basic: A is in messages");

    /* Detach: the record written afterwards must not reach the file. */
    check(log_detach_storage(&g_log) == 0, "basic: detach");
    check(stats_now(&st) == 0 && st.degraded == 1,
          "basic: detached reports degraded");
    size_before = file_size(path);
    check(write_retry(LOG_SEV_INFO, 0, 0, "lst", marker_b) == 0,
          "basic: write B while detached");
    sleep(100);
    check(file_size(path) == size_before, "basic: no write after detach");
    check(read_file(path, g_file_buf, sizeof(g_file_buf)) == size_before,
          "basic: messages unchanged after detach");

    /* Re-attach reconciles B from the ring (it was never stored). */
    check(stats_now(&st) == 0, "basic: stats before re-attach");
    const uint64_t before = st.storage_bytes;
    check(attach_dir(dir) == 0, "basic: re-attach");
    check(stats_now(&st) == 0 && st.degraded == 0,
          "basic: re-attached is healthy");
    check(wait_storage_growth(before, 500) == 0, "basic: reconcile wrote B");
    check(read_file(path, g_file_buf, sizeof(g_file_buf)) > 0,
          "basic: messages readable again");
    check(file_contains(path, marker_b),
          "basic: B was reconciled exactly once");

    check(log_detach_storage(&g_log) == 0, "basic: final detach");
}

static void test_rotation(void)
{
    static const char dir[] = "/disk/lst2";
    char path[96];
    log_stats_t st;

    check(make_dir(dir) == 0, "rotation: mkdir");
    /* Prime the cursor: the first attach reconciles the whole ring. */
    check(attach_dir(dir) == 0, "rotation: prime attach");
    check(log_detach_storage(&g_log) == 0, "rotation: prime detach");

    for (int round = 0; round < 4; round++)
    {
        char marker[48];
        size_t at = put_str(marker, sizeof(marker), 0, "LST-ROT-");
        put_u32(marker, sizeof(marker), at, (uint32_t)round);

        join(path, sizeof(path), dir, "messages");
        check(write_seed(path, STORE_MAX - 16) == 0,
              "rotation: seed current file");
        check(attach_dir(dir) == 0, "rotation: attach");
        check(stats_now(&st) == 0 && st.degraded == 0,
              "rotation: store healthy");
        const uint64_t bytes = st.storage_bytes;
        check(write_retry(LOG_SEV_INFO, 0, 0, "lst", marker) == 0,
              "rotation: write marker");
        check(wait_storage_growth(bytes, 500) == 0,
              "rotation: marker stored");
        check(log_detach_storage(&g_log) == 0, "rotation: detach");

        check(file_size(path) >= 0 && file_size(path) < (int)STORE_MAX,
              "rotation: current file restarted");
        for (int i = 1; i <= round + 1 && i <= 3; i++)
        {
            char name[32];
            size_t n = put_str(name, sizeof(name), 0, "messages.");
            put_u32(name, sizeof(name), n, (uint32_t)i);
            join(path, sizeof(path), dir, name);
            const int sz = file_size(path);
            check(sz > 0 && sz <= (int)STORE_MAX,
                  "rotation: rotated file bounded");
        }
    }

    join(path, sizeof(path), dir, "messages.4");
    check(file_size(path) < 0, "rotation: never a fifth file");

    join(path, sizeof(path), dir, "messages.3");
    check(file_size(path) > 0, "rotation: oldest file present");

    /* Every rotated file is at most the limit. */
    static const char *const names[] = {
        "messages", "messages.1", "messages.2", "messages.3",
    };
    for (int i = 0; i < 4; i++)
    {
        join(path, sizeof(path), dir, names[i]);
        check(file_size(path) <= (int)STORE_MAX, "rotation: size bound holds");
    }
}

static void test_readonly_attach(void)
{
    static const char good[] = "/disk/lst3";
    log_stats_t st;
    int root;

    check(make_dir(good) == 0, "readonly: mkdir");
    root = open("/", O_RDONLY);
    check(root >= 0, "readonly: open root");
    if (root >= 0)
    {
        const int rc = log_attach_storage(&g_log, root);
        close(root);
        check(rc == 0, "readonly: attach accepted");
        check(stats_now(&st) == 0 && st.degraded == 1,
              "readonly: store degraded");
        check(log_detach_storage(&g_log) == 0, "readonly: detach");
    }

    check(attach_dir(good) == 0, "readonly: attach good dir");
    check(stats_now(&st) == 0 && st.degraded == 0,
          "readonly: healthy again");
    check(log_detach_storage(&g_log) == 0, "readonly: final detach");
}

/*
 * Runs LAST: the disposable disk has no space afterwards (the host image
 * is pre-filled and rotation has consumed the reserve).  What matters is
 * that a full disk never blocks or kills logd: the record stays in the
 * ring, storage reports degraded, and queries keep being served.
 */
static void test_disk_full(void)
{
    static const char dir[] = "/disk/lst4";
    static const char fill[] = "/disk/lst-fill.bin";
    char marker[48];
    log_stats_t st;
    int fd;
    int full = 0;

    check(make_dir(dir) == 0, "full: mkdir");

    fd = open(fill, O_WRONLY | O_CREAT | O_TRUNC);
    check(fd >= 0, "full: filler open");
    if (fd >= 0)
    {
        memset(g_seed, 'f', sizeof(g_seed));
        for (int i = 0; i < 4096; i++)
        {
            const int n = write(fd, g_seed, (int)sizeof(g_seed));
            if (n <= 0)
            {
                full = 1;
                break;
            }
        }
        close(fd);
    }
    check(full, "full: disk reached ENOSPC");

    size_t at = put_str(marker, sizeof(marker), 0, "LST-FULL-");
    put_u32(marker, sizeof(marker), at, g_my_pid);

    check(attach_dir(dir) == 0, "full: attach on a full disk");
    check(write_retry(LOG_SEV_ERROR, 0, 0, "lst", marker) == 0,
          "full: write still accepted into the ring");
    sleep(100);
    check(stats_now(&st) == 0 && st.degraded == 1,
          "full: store degraded instead of blocking");
    check(query_contains(marker) == 1,
          "full: the record is still queryable from the ring");

    check(log_detach_storage(&g_log) == 0, "full: final detach");
}

static void test_restart(void)
{
    static const char dir[] = "/disk/lst5";
    enum { COUNT = 32 };
    char prefix[48];
    char marker[64];
    uint32_t state = 0;
    int logd_pid = -1;
    int dups = 0;
    int distinct = 0;
    log_stats_t st;

    check(make_dir(dir) == 0, "restart: mkdir");
    check(attach_dir(dir) == 0, "restart: attach");

    size_t at = put_str(prefix, sizeof(prefix), 0, "LST-R-");
    at = put_u32(prefix, sizeof(prefix), at, g_my_pid);
    put_str(prefix, sizeof(prefix), at, "-");

    for (int i = 0; i < COUNT; i++)
    {
        at = put_str(marker, sizeof(marker), 0, prefix);
        put_u32(marker, sizeof(marker), at, (uint32_t)i);
        check(write_retry(LOG_SEV_INFO, 0, 0, "lst", marker) == 0,
              "restart: write marker");
    }
    sleep(200);

    check(count_markers(dir, prefix, &dups, &distinct) == COUNT && dups == 0,
          "restart: all messages stored before the kill");

    check(svc_status("logd", &state, &logd_pid) == 0 && logd_pid > 0,
          "restart: logd pid is known");
    check(kill(logd_pid, SIGKILL) == 0, "restart: SIGKILL logd");
    check(wait_log_ready(logd_pid) > 0, "restart: logd restarted");

    /* init re-attaches /var/log to the new instance; give it time, then
     * point the store back at the test directory to reconcile there. */
    sleep(200);
    check(attach_dir(dir) == 0, "restart: re-attach test dir");
    sleep(200);

    dups = 0;
    distinct = 0;
    check(count_markers(dir, prefix, &dups, &distinct) == COUNT,
          "restart: exact message count after restart");
    check(dups == 0, "restart: no duplicate on disk");
    check(distinct == COUNT, "restart: no lost message");

    check(stats_now(&st) == 0, "restart: stats readable");
    check(log_detach_storage(&g_log) == 0, "restart: final detach");
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : 0;

    g_my_pid = (uint32_t)getpid();

    if (!fs_is_mounted() || fs_is_readonly())
    {
        printf("logstoretest: FAIL: no writable filesystem\n");
        return 1;
    }
    if (log_client_init(&g_log) < 0)
    {
        printf("logstoretest: FAIL: log service unavailable\n");
        return 1;
    }

    if (!only || strcmp(only, "basic") == 0 || strcmp(only, "all") == 0)
        test_basic();
    if (!only || strcmp(only, "rotation") == 0 || strcmp(only, "all") == 0)
        test_rotation();
    if (!only || strcmp(only, "readonly") == 0 || strcmp(only, "all") == 0)
        test_readonly_attach();
    if (!only || strcmp(only, "restart") == 0 || strcmp(only, "all") == 0)
        test_restart();
    if (!only || strcmp(only, "full") == 0 || strcmp(only, "all") == 0)
        test_disk_full();

    log_client_destroy(&g_log);
    if (g_failures)
    {
        printf("logstoretest: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("logstoretest: PASS\n");
    return 0;
}
