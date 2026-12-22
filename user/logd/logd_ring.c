// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// user/logd/logd_ring.c
#include "logd_ring.h"

#include <errno.h>
#include <string.h>

/*
 * The ring lives in init-owned shared memory (log_shared.h): records and the
 * handoff cursor survive a logd crash.  Only one logd instance runs at a
 * time, so the writer needs no lock; a restarted instance calls
 * logd_ring_recover() to rebuild the bookkeeping from what was really
 * stored and to finish or roll back an interrupted handoff commit.
 */

#define RING_CAP LOGD_RING_CAPACITY

static void ring_copy_in(logd_shared_t *s, uint64_t off, const void *src,
                         size_t n)
{
    const uint8_t *p = (const uint8_t *)src;
    const size_t first = RING_CAP - off < n ? RING_CAP - off : n;

    if (n == 0)
        return;
    memcpy(s->ring + off, p, first);
    if (n > first)
        memcpy(s->ring, p + first, n - first);
}

/* Copy one stored record (or any byte range) out of the ring. */
void logd_ring_read(const logd_ring_t *ring, uint64_t off, void *dst, size_t n)
{
    const logd_shared_t *s = ring->shared;
    uint8_t *d = (uint8_t *)dst;

    if (off >= RING_CAP)
        off %= RING_CAP;
    const size_t first = RING_CAP - off < n ? RING_CAP - off : n;
    memcpy(d, s->ring + off, first);
    if (n > first)
        memcpy(d + first, s->ring, n - first);
}

/* A stored header is plausible: bounded lengths, known severity, nonzero
 * sequence.  Combined with the contiguous-sequence check this makes a walk
 * stop at free space instead of resurrecting stale bytes. */
static int hdr_sane(const log_hdr_t *hdr)
{
    return hdr->seq != 0 && hdr->msg_len <= LOG_MSG_MAX &&
           hdr->component_len <= LOG_COMP_MAX &&
           hdr->severity <= LOG_SEV_MAX;
}

/* Read and validate the oldest record.  0 when the ring is empty/corrupt. */
static int ring_oldest(logd_shared_t *s, log_hdr_t *hdr, size_t *total)
{
    if (s->used < sizeof(*hdr))
        return 0;
    logd_ring_t ring = { .shared = s };
    logd_ring_read(&ring, s->tail, hdr, sizeof(*hdr));
    if (!hdr_sane(hdr))
        return 0;
    *total = log_record_size(hdr->msg_len);
    return *total <= s->used;
}

/* Save one evicted record for rollback (the in-flight append). */
static void journal_save(logd_handoff_t *j, const logd_shared_t *s,
                         uint64_t off, size_t total)
{
    if (!j || !(j->progress & LOGD_HANDOFF_INFLIGHT) ||
        j->evicted_len + total > sizeof(j->evicted))
        return;
    logd_ring_t ring = { .shared = (logd_shared_t *)s };
    logd_ring_read(&ring, off, j->evicted + j->evicted_len, total);
    j->evicted_len += (uint32_t)total;
}

/* Remove the oldest whole record.  Returns 0 when nothing may be removed. */
static int ring_evict_one(logd_ring_t *ring, uint8_t incoming_severity)
{
    logd_shared_t *s = ring->shared;
    log_hdr_t hdr;
    size_t total = 0;

    if (!ring_oldest(s, &hdr, &total))
    {
        /* Corrupt bookkeeping: keep the ring usable from an empty state. */
        s->tail = s->head;
        s->used = 0;
        s->records = 0;
        return 1;
    }

    /* A lower-severity record never pushes out an ERROR/FATAL record. */
    if (incoming_severity < LOG_SEV_ERROR && hdr.severity >= LOG_SEV_ERROR)
        return 0;

    journal_save(ring->journal, s, s->tail, total);
    s->tail = (s->tail + total) % RING_CAP;
    s->used -= total;
    if (s->records)
        s->records--;
    s->dropped++;
    if (ring->evict)
        ring->evict(ring->evict_ctx, &hdr, total);
    return 1;
}

/* Append one record under the severity reserve policy (see the header). */
int logd_ring_append(logd_ring_t *ring, log_hdr_t *hdr, const char *msg)
{
    logd_shared_t *s = ring->shared;

    if (!hdr || hdr->msg_len > LOG_MSG_MAX ||
        hdr->component_len > LOG_COMP_MAX || !log_severity_valid(hdr->severity))
        return -EINVAL;

    const size_t total = log_record_size(hdr->msg_len);
    const size_t limit = hdr->severity >= LOG_SEV_ERROR
                             ? RING_CAP
                             : RING_CAP - LOGD_RING_RESERVE;

    if (total > limit)
    {
        s->dropped++;
        return -ENOSPC;
    }
    while (s->used + total > limit || s->records >= LOGD_RING_MAX_RECORDS)
    {
        if (!ring_evict_one(ring, hdr->severity))
        {
            s->dropped++;
            return -ENOSPC;
        }
    }

    hdr->seq = s->next_seq++;
    ring_copy_in(s, s->head, hdr, sizeof(*hdr));
    ring_copy_in(s, (s->head + sizeof(*hdr)) % RING_CAP, msg, hdr->msg_len);
    for (size_t i = hdr->msg_len; i < total - sizeof(*hdr); i++)
        s->ring[(s->head + sizeof(*hdr) + i) % RING_CAP] = 0;

    s->head = (s->head + total) % RING_CAP;
    s->used += total;
    s->records++;
    return 0;
}

/* Start a scan at the oldest stored record. */
void logd_ring_iter_init(const logd_ring_t *ring, logd_ring_iter_t *it)
{
    it->off = ring->shared->tail;
    it->left = ring->shared->used;
}

/* Return the next whole record, or 0 at the end of the stored set. */
int logd_ring_iter_next(const logd_ring_t *ring, logd_ring_iter_t *it,
                        log_hdr_t *hdr, char *msg, size_t cap)
{
    if (it->left < sizeof(*hdr))
        return 0;
    logd_ring_read(ring, it->off, hdr, sizeof(*hdr));
    if (!hdr_sane(hdr))
        return 0;
    const size_t total = log_record_size(hdr->msg_len);
    if (total > it->left)
        return 0;

    size_t n = hdr->msg_len;
    if (n > cap)
        n = cap;
    logd_ring_read(ring, (it->off + sizeof(*hdr)) % RING_CAP, msg, n);

    it->off = (it->off + total) % RING_CAP;
    it->left -= total;
    return 1;
}

/* Rebuild the ring bookkeeping after a crash and settle the handoff journal. */
void logd_ring_recover(logd_ring_t *ring)
{
    logd_shared_t *s = ring->shared;

    if (s->tail >= RING_CAP)
        s->tail = 0;
    if (s->used > RING_CAP)
        s->used = RING_CAP;

    /*
     * Finish an interrupted handoff commit.  The progress store is the
     * commit point: a crash before it rolls the record (and its evictions)
     * back, a crash after it keeps everything.
     */
    logd_handoff_t *j = &s->handoff;
    if (j->progress & LOGD_HANDOFF_INFLIGHT)
    {
        s->next_seq = j->pre_next_seq;
        s->head = j->pre_head;
        s->tail = j->pre_tail;
        s->used = j->pre_used;
        s->records = j->pre_records;
        for (uint32_t i = 0; i < j->evicted_len; i++)
            s->ring[(j->pre_tail + i) % RING_CAP] = j->evicted[i];
        j->evicted_len = 0;
        j->progress &= LOGD_HANDOFF_DONE_MASK;
    }

    uint64_t off = s->tail;
    uint64_t left = s->used;
    uint64_t walked = 0;
    uint64_t count = 0;
    uint64_t prev_seq = 0;
    int have_prev = 0;

    while (left >= sizeof(log_hdr_t))
    {
        log_hdr_t hdr;
        logd_ring_read(ring, off, &hdr, sizeof(hdr));
        if (!hdr_sane(&hdr))
            break;
        const size_t total = log_record_size(hdr.msg_len);
        if (total > left)
            break;
        if (have_prev && hdr.seq != prev_seq + 1)
            break;
        prev_seq = hdr.seq;
        have_prev = 1;
        off = (off + total) % RING_CAP;
        left -= total;
        walked += total;
        count++;
    }

    s->used = walked;
    s->records = count;
    s->head = (s->tail + walked) % RING_CAP;
    if (have_prev && s->next_seq <= prev_seq)
        s->next_seq = prev_seq + 1;
    if (s->next_seq == 0)
        s->next_seq = 1;
}

/* Bind the mapped shared state; the journal is the handoff commit record. */
void logd_ring_attach(logd_ring_t *ring, logd_shared_t *shared,
                      logd_evict_fn evict, void *ctx)
{
    ring->shared = shared;
    ring->evict = evict;
    ring->evict_ctx = ctx;
    ring->journal = &shared->handoff;
}
