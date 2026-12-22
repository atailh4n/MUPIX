// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// user/logd/logd_ring.h
#ifndef _MUPIX_LOGD_RING_H
#define _MUPIX_LOGD_RING_H

#include <log.h>
#include <log_shared.h>
#include <stddef.h>
#include <stdint.h>

/*
 * logd record ring over the init-owned shared state (plan 00 L3/L6/L7).
 *
 * One writer at a time (init supervises at most one logd instance), readers
 * run inside the same process, so no locking is needed.  Records are stored
 * exactly like the kernel ring: log_hdr_t + message, padded to 8 bytes, in a
 * circular byte buffer; eviction always removes one whole oldest record.
 */

/* Called for every evicted record so the caller can release quota. */
typedef void (*logd_evict_fn)(void *ctx, const log_hdr_t *hdr, size_t bytes);

typedef struct logd_ring
{
    logd_shared_t *shared;
    logd_evict_fn  evict;
    void          *evict_ctx;
    /* When set, an append journals its rollback state into the handoff. */
    logd_handoff_t *journal;
} logd_ring_t;

/* Bind a mapped shared state and recover it after a possible crash. */
void logd_ring_attach(logd_ring_t *ring, logd_shared_t *shared,
                      logd_evict_fn evict, void *ctx);

/*
 * Validate the shared ring after a crash: walk the stored records, stop at
 * the first inconsistent one and rebuild head/records/next_seq from what is
 * really there.  Also finishes or rolls back an interrupted handoff commit.
 */
void logd_ring_recover(logd_ring_t *ring);

/*
 * Append one record.  hdr->seq is assigned from the shared counter and
 * hdr->msg_len must already be set; msg carries msg_len bytes.  Applies the
 * severity policy:
 *   - ERROR/FATAL may use the whole ring,
 *   - lower severities use at most 75%, and never evict an ERROR/FATAL,
 *   - when the policy refuses, the record is counted as dropped.
 * Returns 0 or a negative errno (-ENOSPC when the policy dropped it).
 */
int logd_ring_append(logd_ring_t *ring, log_hdr_t *hdr, const char *msg);

/* Copy n bytes out of the ring at byte offset off (handles wrap-around). */
void logd_ring_read(const logd_ring_t *ring, uint64_t off, void *dst,
                    size_t n);

/* Sequential scan of the stored records, oldest first. */
typedef struct logd_ring_iter
{
    uint64_t off;
    uint64_t left;
} logd_ring_iter_t;

void logd_ring_iter_init(const logd_ring_t *ring, logd_ring_iter_t *it);

/*
 * Advance to the next whole record.  Fills hdr and copies at most cap
 * message bytes into msg.  Returns 1 on a record, 0 at the end.
 */
int logd_ring_iter_next(const logd_ring_t *ring, logd_ring_iter_t *it,
                        log_hdr_t *hdr, char *msg, size_t cap);

#endif /* _MUPIX_LOGD_RING_H */
