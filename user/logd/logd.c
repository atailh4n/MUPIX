// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/logd/logd.c - the central logging service (plan 00 L3).
 *
 * logd is the first userspace service.  init owns the /services/log
 * endpoint object and the shared ring state for the whole life of PID 1;
 * every logd instance receives a RECV handle plus the shared object, so
 * killing logd loses neither queued messages nor stored records (L7).
 *
 *   LOG_WRITE   one-way records from any client, pid/generation from the
 *               kernel peer cred (L3),
 *   LOG_QUERY   filtered, paginated records from the shared ring (L10),
 *   LOG_STATS   ring and drop counters,
 *   LOG_ATTACH_STORAGE / LOG_DETACH_STORAGE  the filesystem-backed log file
 *               (rotation, durable cursor, degraded mode),
 *   kernel      SYS_DMESG is drained from a persistent cursor and parsed
 *               back into records, with a crash-safe handoff journal.
 *
 * USAGE: logd <ep-fd> <ctl-fd> <svc-id> <svc-gen> <shared-fd>
 */
#include <errno.h>
#include <ipc.h>
#include <log.h>
#include <log_proto.h>
#include <log_shared.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <svc_ipc.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "logd_ring.h"
#include "logd_store.h"

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

static int g_ep = -1;
static int g_ctl_ep = -1;
static uint32_t g_svc_id;
static uint32_t g_svc_gen;

static logd_shared_t *g_shared;
static logd_ring_t g_ring;
static logd_store_t g_store;

typedef struct quota_entry
{
    uint32_t pid;
    uint32_t generation;
    uint64_t bytes;      /* retained ring bytes for this sender */
    uint64_t window_ns;  /* start of the current rate window */
    uint32_t window_count;
    uint8_t  used;
} quota_entry_t;

static quota_entry_t g_quota[LOGD_QUOTA_SLOTS];

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static int parse_int(const char *s)
{
    int sign = 1;
    int val = 0;

    if (!s)
        return -1;
    if (*s == '-')
    {
        sign = -1;
        s++;
    }
    if (*s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        val = val * 10 + (*s - '0');
        s++;
    }
    return val * sign;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Map a received capability at a fresh, page-aligned free address. */
static void *map_cap(int fd, int writable)
{
    const int size = shm_size(fd);

    if (fd < 0 || size <= 0)
        return 0;
    const size_t len = (size_t)size;
    void *hint = mmap(0, len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, len) < 0)
        return 0;
    if (shm_map(fd, hint, writable ? SHM_WRITABLE : 0) < 0)
        return 0;
    return hint;
}

static void unmap_cap(void *page)
{
    if (page)
        shm_unmap(page);
}

/* ------------------------------------------------------------------ */
/* Per-sender quota and rate limit (L6)                                */
/* ------------------------------------------------------------------ */

static quota_entry_t *quota_find(uint32_t pid, uint32_t generation,
                                 uint64_t now_ns)
{
    quota_entry_t *free_slot = 0;
    quota_entry_t *recycle = 0;

    for (size_t i = 0; i < LOGD_QUOTA_SLOTS; i++)
    {
        quota_entry_t *e = &g_quota[i];
        if (e->used && e->pid == pid && e->generation == generation)
            return e;
        if (!e->used && !free_slot)
            free_slot = e;
        if (e->used && e->bytes == 0 &&
            (!recycle || e->window_ns < recycle->window_ns))
            recycle = e;
    }

    quota_entry_t *e = free_slot ? free_slot : recycle;
    if (!e)
        return 0;
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->pid = pid;
    e->generation = generation;
    e->window_ns = now_ns;
    return e;
}

static int quota_admit(uint32_t pid, uint32_t generation, size_t bytes,
                       uint64_t now_ns)
{
    if (pid == 0)
        return 1; /* kernel-origin record, logd itself is the sender */
    quota_entry_t *e = quota_find(pid, generation, now_ns);
    if (!e)
        return 0;
    if (now_ns >= e->window_ns && now_ns - e->window_ns >= 1000000000ull)
    {
        e->window_ns = now_ns;
        e->window_count = 0;
    }
    if (e->bytes + bytes > LOGD_QUOTA_BYTES)
        return 0;
    if (e->window_count >= LOGD_QUOTA_RATE)
        return 0;
    e->bytes += bytes;
    e->window_count++;
    return 1;
}

static void quota_release(uint32_t pid, uint32_t generation, size_t bytes)
{
    if (pid == 0)
        return;
    for (size_t i = 0; i < LOGD_QUOTA_SLOTS; i++)
    {
        quota_entry_t *e = &g_quota[i];
        if (e->used && e->pid == pid && e->generation == generation)
        {
            e->bytes = e->bytes >= bytes ? e->bytes - bytes : 0;
            return;
        }
    }
}

static void quota_evict(void *ctx, const log_hdr_t *hdr, size_t bytes)
{
    (void)ctx;
    quota_release(hdr->pid, hdr->generation, bytes);
    /* The ring is the last copy: if it was never stored, storage lost it. */
    logd_store_note_evict(&g_store, hdr);
}

/* ------------------------------------------------------------------ */
/* Audit rate limit (L12)                                              */
/* ------------------------------------------------------------------ */

/*
 * Security-relevant records are limited to one per sender and event per
 * second.  The ring quota already bounds the total volume; this keeps a
 * hostile or buggy source from drowning the audit trail in repetitions of
 * one event.  Suppressed records are counted in LOG_STATS.dropped.
 */
typedef struct audit_entry
{
    uint32_t pid;
    uint32_t generation;
    uint16_t event_id;
    uint64_t window_ns;
    uint32_t suppressed;
    uint8_t  used;
} audit_entry_t;

#define LOGD_AUDIT_SLOTS 16
static audit_entry_t g_audit[LOGD_AUDIT_SLOTS];

static int audit_admit(uint32_t pid, uint32_t generation, uint16_t event_id,
                       uint64_t now_ns)
{
    audit_entry_t *free_slot = 0;
    audit_entry_t *recycle = 0;
    audit_entry_t *e = 0;

    if (pid == 0 || !log_event_is_audit(event_id))
        return 1;

    for (size_t i = 0; i < LOGD_AUDIT_SLOTS; i++)
    {
        audit_entry_t *slot = &g_audit[i];
        if (slot->used && slot->pid == pid &&
            slot->generation == generation && slot->event_id == event_id)
        {
            e = slot;
            break;
        }
        if (!slot->used && !free_slot)
            free_slot = slot;
        if (slot->used && (!recycle || slot->window_ns < recycle->window_ns))
            recycle = slot;
    }

    if (!e)
    {
        e = free_slot ? free_slot : recycle;
        if (!e)
            return 0;
        memset(e, 0, sizeof(*e));
        e->used = 1;
        e->pid = pid;
        e->generation = generation;
        e->event_id = event_id;
        e->window_ns = now_ns;
        return 1; /* first record of a new sender+event is always kept */
    }

    if (now_ns >= e->window_ns && now_ns - e->window_ns >= LOG_AUDIT_WINDOW_NS)
    {
        e->window_ns = now_ns;
        e->suppressed = 0;
        return 1;
    }

    e->suppressed++;
    g_shared->dropped++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Record ring                                                         */
/* ------------------------------------------------------------------ */

static int append_record(uint8_t severity, uint16_t event_id, int32_t error,
                         const char *component, uint8_t component_len,
                         const char *msg, uint16_t msg_len, uint16_t flags,
                         uint32_t pid, uint32_t generation, uint64_t mono_ns)
{
    log_hdr_t hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.mono_ns = mono_ns;
    hdr.pid = pid;
    hdr.generation = generation;
    hdr.error = error;
    hdr.event_id = event_id;
    hdr.severity = severity;
    hdr.component_len = component_len;
    hdr.msg_len = msg_len;
    hdr.flags = flags;
    if (component_len)
        memcpy(hdr.component, component, component_len);
    const int rc = logd_ring_append(&g_ring, &hdr, msg);
    if (rc == 0)
        (void)logd_store_record(&g_store, &hdr, msg);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Kernel handoff (L5)                                                 */
/* ------------------------------------------------------------------ */

static int severity_from_name(const char *s, size_t len)
{
    static const char *const names[] = {
        "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL",
    };

    for (int i = 0; i < 6; i++)
    {
        const size_t n = strlen(names[i]);
        if (n == len && memcmp(names[i], s, n) == 0)
            return i;
    }
    return -1;
}

/*
 * Parse the canonical SYS_DMESG line
 *   <mono_ns> <sev> <component>[<pid>.<gen>] event=<id> err=<err> <msg>\n
 * and store it as a kernel-source record (pid/generation stay 0).  A line
 * that does not parse is kept as an INFO record from "kernel" instead of
 * being thrown away: the message may itself contain a newline, in which
 * case the continuation lines land here.
 */
static void ingest_kernel_line(const char *line, uint32_t len)
{
    uint64_t mono = 0;
    uint64_t event = 0;
    int64_t error = 0;
    uint8_t component_len = 0;
    char component[LOG_COMP_MAX];
    int severity = LOG_SEV_INFO;
    int ok = 1;

    const char *p = line;
    const char *end = line + len;
    const char *msg = line;

    memset(component, 0, sizeof(component));

    /* monotonic timestamp */
    if (p >= end || *p < '0' || *p > '9')
        ok = 0;
    while (p < end && *p >= '0' && *p <= '9')
    {
        if (mono < (0xFFFFFFFFFFFFFFFFull - 9) / 10)
            mono = mono * 10 + (uint64_t)(*p - '0');
        p++;
    }
    if (!ok || p >= end || *p != ' ')
        ok = 0;
    else
        p++;

    /* severity */
    const char *sev = p;
    while (p < end && *p != ' ')
        p++;
    if (ok)
    {
        severity = severity_from_name(sev, (size_t)(p - sev));
        if (severity < 0)
            ok = 0;
    }
    if (ok)
        p++;

    /* component up to '[' */
    const char *comp = p;
    while (p < end && *p != '[')
        p++;
    if (ok && p < end)
    {
        size_t n = (size_t)(p - comp);
        if (n > LOG_COMP_MAX)
            n = LOG_COMP_MAX;
        memcpy(component, comp, n);
        component_len = (uint8_t)n;
        p++; /* '[' */
    }
    else
    {
        ok = 0;
    }

    /* pid.gen - kernel records always carry 0.0 */
    while (p < end && *p >= '0' && *p <= '9')
        p++;
    if (p < end && *p == '.')
        p++;
    while (p < end && *p >= '0' && *p <= '9')
        p++;
    if (p < end && *p == ']')
        p++;
    else
        ok = 0;

    /* event=<id> */
    if (ok && end - p > 7 && memcmp(p, " event=", 7) == 0)
    {
        p += 7;
        while (p < end && *p >= '0' && *p <= '9')
        {
            if (event < 0xFFFF)
                event = event * 10 + (uint64_t)(*p - '0');
            p++;
        }
    }
    else
    {
        ok = 0;
    }

    /* err=<int> */
    if (ok && end - p > 5 && memcmp(p, " err=", 5) == 0)
    {
        p += 5;
        int neg = 0;
        if (p < end && *p == '-')
        {
            neg = 1;
            p++;
        }
        while (p < end && *p >= '0' && *p <= '9')
        {
            if (error < 100000000)
                error = error * 10 + (*p - '0');
            p++;
        }
        if (neg)
            error = -error;
    }
    else
    {
        ok = 0;
    }

    if (ok)
    {
        if (p < end && *p == ' ')
            p++;
        msg = p;
    }

    size_t msg_len = (size_t)(end - msg);
    while (msg_len && (msg[msg_len - 1] == '\n' || msg[msg_len - 1] == '\r'))
        msg_len--;
    if (msg_len > LOG_MSG_MAX)
        msg_len = LOG_MSG_MAX;

    if (!ok)
    {
        severity = LOG_SEV_INFO;
        component_len = log_component_copy(component, "kernel");
        mono = monotonic_ns();
        event = 0;
        error = 0;
        msg = line;
        msg_len = len;
        while (msg_len && (msg[msg_len - 1] == '\n' ||
                           msg[msg_len - 1] == '\r'))
            msg_len--;
        if (msg_len > LOG_MSG_MAX)
            msg_len = LOG_MSG_MAX;
    }

    const uint16_t flags = msg_len < (size_t)(end - msg) ? LOG_F_TRUNCATED : 0;
    (void)append_record((uint8_t)severity, (uint16_t)event, (int32_t)error,
                        component, component_len, msg, (uint16_t)msg_len,
                        flags, 0, 0, mono);
}

/*
 * Drain the kernel ring from the persistent cursor.  The pending batch is
 * stored in shared memory and consumed one line at a time; each line commit
 * is journaled so a crash resumes without losing or duplicating a line.
 */
static int handoff_pump(void)
{
    logd_handoff_t *j = &g_shared->handoff;

    if (!j->active)
    {
        uint64_t cursor = j->cursor;
        const int n = dmesg(j->text, LOGD_BATCH_MAX, &cursor);
        if (n < 0)
            return -1;
        if (n == 0)
            return 0;
        j->length = (uint32_t)n;
        j->target = cursor;
        j->progress = 0;
        __atomic_store_n(&j->active, 1u, __ATOMIC_RELEASE);
    }

    for (;;)
    {
        const uint32_t word = __atomic_load_n(&j->progress, __ATOMIC_ACQUIRE);
        const uint32_t done = word & LOGD_HANDOFF_DONE_MASK;
        if (done >= j->length)
            break;

        uint32_t end = done;
        while (end < j->length && j->text[end] != '\n')
            end++;
        if (end < j->length)
            end++;

        /* Journal the rollback point, then commit the line. */
        j->pre_next_seq = g_shared->next_seq;
        j->pre_head = g_shared->head;
        j->pre_tail = g_shared->tail;
        j->pre_used = g_shared->used;
        j->pre_records = g_shared->records;
        j->evicted_len = 0;
        __atomic_store_n(&j->progress, LOGD_HANDOFF_INFLIGHT | done,
                         __ATOMIC_RELEASE);
        ingest_kernel_line(j->text + done, end - done);
        __atomic_store_n(&j->progress, end, __ATOMIC_RELEASE);
    }

    j->cursor = j->target;
    j->length = 0;
    __atomic_store_n(&j->active, 0u, __ATOMIC_RELEASE);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Protocol handlers                                                   */
/* ------------------------------------------------------------------ */

static int32_t do_write(const mupix_ipc_msg_t *req, int cap, uint64_t len,
                        uint32_t caller_pid, uint32_t caller_gen)
{
    if (cap < 0 || len < sizeof(log_write_req_t))
        return -EINVAL;
    const int size = shm_size(cap);
    if (size < 0 || (uint64_t)size < len)
        return -EINVAL;

    uint8_t *page = map_cap(cap, 0);
    if (!page)
        return -EACCES;

    const log_write_req_t *w = (const log_write_req_t *)page;
    int32_t rc = 0;
    if (w->size != sizeof(*w) || w->msg_len > LOG_MSG_MAX ||
        w->component_len > LOG_COMP_MAX || !log_severity_valid(w->severity) ||
        len < sizeof(*w) + w->msg_len)
    {
        rc = -EINVAL;
    }
    else
    {
        const size_t total = log_record_size((uint16_t)w->msg_len);
        const uint64_t now = monotonic_ns();

        if (!audit_admit(caller_pid, caller_gen, w->event_id, now))
            rc = -EAGAIN;
        else if (!quota_admit(caller_pid, caller_gen, total, now))
            rc = -EAGAIN;
        else
        {
            rc = append_record(w->severity, w->event_id, w->error, w->component,
                               w->component_len, w->msg, (uint16_t)w->msg_len,
                               w->flags, caller_pid, caller_gen, now);
            if (rc < 0)
                quota_release(caller_pid, caller_gen, total);
            else
                g_shared->writes++;
        }
    }

    unmap_cap(page);
    (void)req;
    return rc == -ENOSPC || rc == -EAGAIN ? -EAGAIN : rc;
}

static int32_t do_query(const mupix_ipc_msg_t *req, int cap, uint64_t len,
                        uint32_t caller_pid, uint32_t caller_gen,
                        const cred_t *caller, uint64_t *detail)
{
    if (cap < 0 || len < sizeof(log_query_req_t))
        return -EINVAL;
    const int size = shm_size(cap);
    if (size < 0 || (uint64_t)size < len)
        return -EINVAL;

    uint8_t *page = map_cap(cap, 1);
    if (!page)
        return -EACCES;

    const log_query_req_t *q = (const log_query_req_t *)page;
    int32_t rc = 0;

    if (q->size != sizeof(*q) || !log_filter_valid(&q->filter))
    {
        rc = -EINVAL;
        goto out;
    }

    /* The response header is written over the request: keep what we need. */
    const uint32_t req_index = q->index;
    uint32_t max_records = q->max_records;
    uint32_t max_bytes = q->max_bytes;

    /*
     * CAP_SYSLOG comes from the kernel-certified peer credential of the
     * message (Auth-A A9).  Without it a caller may only query its own
     * pid/generation (L9/L10).
     */
    const int has_cap_syslog = cred_has_cap(caller, CAP_SYSLOG);
    log_filter_t filter = q->filter;
    switch (log_filter_check(&filter, caller_pid, caller_gen, has_cap_syslog))
    {
    case LOG_FILTER_OK:
        break;
    case LOG_FILTER_INVALID:
        rc = -EINVAL;
        goto out;
    case LOG_FILTER_DENIED:
        rc = -EACCES;
        goto out;
    }

    if (!has_cap_syslog)
    {
        if (filter.pid == 0)
            filter.pid = caller_pid;
        if (filter.generation == 0)
            filter.generation = caller_gen;
    }

    if (max_records > LOG_QUERY_MAX_RECORDS)
        max_records = LOG_QUERY_MAX_RECORDS;
    if (max_bytes > LOG_QUERY_MAX_BYTES)
        max_bytes = LOG_QUERY_MAX_BYTES;
    const uint32_t room = (uint32_t)size - (uint32_t)sizeof(log_query_resp_t);
    if (max_bytes > room)
        max_bytes = room;

    log_query_resp_t *resp = (log_query_resp_t *)page;
    uint8_t *out = page + sizeof(*resp);
    uint32_t total = 0;
    uint32_t count = 0;
    uint32_t used = 0;

    logd_ring_iter_t it;
    log_hdr_t hdr;
    char msg[LOG_MSG_MAX];
    int cut = 0;
    logd_ring_iter_init(&g_ring, &it);
    while (logd_ring_iter_next(&g_ring, &it, &hdr, msg, sizeof(msg)))
    {
        if (!log_filter_match(&filter, &hdr))
            continue;
        const uint32_t ordinal = total++;
        if (ordinal < req_index || count >= max_records || cut)
            continue;

        const size_t rec = log_record_size(hdr.msg_len);
        if (used + rec > max_bytes)
        {
            /* Stop at the first record that does not fit: the reply stays a
             * contiguous prefix and next_index points straight at it. */
            cut = 1;
            continue;
        }
        memcpy(out + used, &hdr, sizeof(hdr));
        memcpy(out + used + sizeof(hdr), msg, hdr.msg_len);
        memset(out + used + sizeof(hdr) + hdr.msg_len, 0,
               rec - sizeof(hdr) - hdr.msg_len);
        used += (uint32_t)rec;
        count++;
    }

    resp->total = total;
    resp->count = count;
    resp->next_index = count ? req_index + count : req_index;
    resp->used_bytes = used;
    *detail = (uint64_t)(sizeof(*resp) + used);
    g_shared->queries++;

out:
    unmap_cap(page);
    (void)req;
    return rc;
}

static int32_t do_stats(int cap, uint64_t len)
{
    if (cap < 0 || len < sizeof(log_stats_t))
        return -EINVAL;
    const int size = shm_size(cap);
    if (size < 0 || (size_t)size < sizeof(log_stats_t))
        return -EINVAL;

    log_stats_t *st = map_cap(cap, 1);
    if (!st)
        return -EACCES;

    memset(st, 0, sizeof(*st));
    st->seq_last = g_shared->next_seq ? g_shared->next_seq - 1 : 0;
    st->records = g_shared->records;
    st->bytes = g_shared->used;
    st->dropped = g_shared->dropped;
    st->writes = g_shared->writes;
    st->queries = g_shared->queries;
    st->storage_bytes = g_store.bytes;
    st->storage_dropped = g_store.dropped;
    st->capacity_records = LOGD_RING_MAX_RECORDS;
    st->capacity_bytes = LOGD_RING_CAPACITY;
    st->degraded = logd_store_degraded(&g_store) ? 1u : 0u;
    st->reserved = 0;

    unmap_cap(st);
    return 0;
}

/*
 * Storage attach: the capability is a directory descriptor.  The store owns
 * it from here on (even when it is unusable), so the caller must not close
 * it again.  Existing ring records newer than the durable cursor are
 * reconciled once storage is usable.
 */
static int32_t do_attach(int cap, int *cap_taken)
{
    int rc;

    if (cap < 0)
        return -EINVAL;
    *cap_taken = 1;
    rc = logd_store_attach(&g_store, cap, g_shared->next_seq,
                           g_shared->boot_id);
    if (rc == 0 && !logd_store_degraded(&g_store))
        (void)logd_store_reconcile(&g_store, &g_ring);
    return rc;
}

static int32_t do_detach(void)
{
    logd_store_detach(&g_store);
    return 0;
}

static void handle_message(mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    const uint32_t caller_pid = ipc_peer_pid(req);
    /*
     * There is no process generation in the kernel yet.  Every record and
     * caller is generation 0, so the L9 generation check is a no-op.
     */
    const uint32_t caller_gen = 0;
    cred_info_t peer_info;
    cred_t peer;

    /*
     * The kernel-certified sender snapshot (Auth-A A9).  A message without
     * one is treated as an empty credential: every capability check below
     * fails and identity checks never match.
     */
    memset(&peer, 0, sizeof(peer));
    if (ipc_peer_cred(req, &peer_info) == 0)
        cred_info_to_cred(&peer_info, &peer);
    int cap = req->cap_fd;
    int cap_taken = 0;
    const uint64_t op = req->words[LOG_OP_WORD_OP] & 0xFFFFu;
    const uint64_t len = req->words[LOG_OP_WORD_LEN];

    int32_t status = -EINVAL;
    uint64_t detail = 0;

    if (caller_pid == 0)
    {
        /* No peer identity: never let a message impersonate a kernel record
         * or claim root authority (L3). */
        status = -EACCES;
    }
    else if (req->proto == LOG_IPC_PROTO)
    {
        switch (op)
        {
        case LOG_OP_WRITE:
            status = do_write(req, cap, len, caller_pid, caller_gen);
            break;
        case LOG_OP_QUERY:
            status = do_query(req, cap, len, caller_pid, caller_gen,
                              &peer, &detail);
            break;
        case LOG_OP_STATS:
            status = do_stats(cap, len);
            break;
        case LOG_OP_ATTACH_STORAGE:
        case LOG_OP_DETACH_STORAGE:
            /* Storage management is for the log server's own identity
             * (the init/service credential) or a CAP_SYSLOG holder. */
            if (peer.euid != geteuid() && !cred_has_cap(&peer, CAP_SYSLOG))
                status = -EACCES;
            else if (op == LOG_OP_ATTACH_STORAGE)
                status = do_attach(cap, &cap_taken);
            else
                status = do_detach();
            break;
        default:
            status = -ENOSYS;
            break;
        }
    }

    if (cap >= 0 && !cap_taken)
        close(cap);

    ipc_msg_init(&rep, LOG_IPC_PROTO);
    rep.words[LOG_REP_WORD_STATUS] = log_status_word(status);
    rep.words[LOG_REP_WORD_LEN] = detail;
    /* One-way LOG_WRITE owes no reply; the call fails harmlessly then. */
    (void)ipc_reply_v2(&rep);
}

/* ------------------------------------------------------------------ */
/* Setup                                                              */
/* ------------------------------------------------------------------ */

static int map_shared(int fd)
{
    const size_t size = sizeof(logd_shared_t);
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, size) < 0)
        return -1;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return -1;

    g_shared = hint;
    if (g_shared->magic != LOGD_SHARED_MAGIC ||
        g_shared->version != LOGD_SHARED_VERSION || !g_shared->ready)
    {
        memset(g_shared, 0, size);
        g_shared->version = LOGD_SHARED_VERSION;
        g_shared->next_seq = 1;
        g_shared->handoff.cursor = 0;
        g_shared->handoff.progress = 0;
        g_shared->handoff.active = 0;
        g_shared->boot_id = monotonic_ns();
        if (g_shared->boot_id == 0)
            g_shared->boot_id = 1;
        __atomic_store_n(&g_shared->magic, LOGD_SHARED_MAGIC, __ATOMIC_RELEASE);
        __atomic_store_n(&g_shared->ready, 1u, __ATOMIC_RELEASE);
    }
    return 0;
}

static int notify_ready(void)
{
    mupix_ipc_msg_t m;

    if (g_ctl_ep < 0)
        return -1;
    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_READY | ((uint64_t)g_svc_id << 32);
    m.words[1] = (uint64_t)g_svc_gen;
    m.words[2] = 1u; /* proto_version */
    m.deadline_ns = 3000ull * 1000000ull;
    if (ipc_call_v2(g_ctl_ep, &m) < 0)
        return -1;
    return (int)(int64_t)m.words[0];
}

/* Entry point: map the init-owned state, take over the kernel ring, then
 * serve LOG_* requests forever (restarts are init's business). */
int main(int argc, char **argv)
{
    if (argc < 6)
    {
        static const char usage[] =
            "logd: must be started by PID 1 (proto=ipc2)\n";
        write(2, usage, sizeof(usage) - 1);
        return 1;
    }

    g_ep = parse_int(argv[1]);
    g_ctl_ep = parse_int(argv[2]);
    const int svc_id = parse_int(argv[3]);
    const int svc_gen = parse_int(argv[4]);
    const int shared_fd = parse_int(argv[5]);
    g_svc_id = svc_id >= 0 ? (uint32_t)svc_id : 0;
    g_svc_gen = svc_gen >= 0 ? (uint32_t)svc_gen : 0;

    if (g_ep < 0 || g_ctl_ep < 0 || svc_id < 0 || svc_gen < 0 || shared_fd < 0)
        return 1;

    if (map_shared(shared_fd) < 0)
    {
        printf("logd: cannot map shared state\n");
        return 1;
    }
    close(shared_fd);

    logd_store_init(&g_store);
    logd_ring_attach(&g_ring, g_shared, quota_evict, 0);
    logd_ring_recover(&g_ring);

    /* L5: take over the kernel ring from the persistent cursor. */
    (void)handoff_pump();

    if (notify_ready() < 0)
    {
        printf("logd: SVC_OP_READY rejected by PID 1\n");
        return 1;
    }

    for (;;)
    {
        (void)handoff_pump();

        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.flags = IPC_FLAG_PEER;
        req.deadline_ns = 100ull * 1000000ull;
        if (ipc_recv_v2(g_ep, &req) == 0)
        {
            handle_message(&req);
            continue;
        }
        if (errno == EINTR || errno == ETIMEDOUT || errno == EAGAIN)
            continue;
        return 1;
    }
}
