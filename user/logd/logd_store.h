// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// user/logd/logd_store.h
#ifndef _MUPIX_LOGD_STORE_H
#define _MUPIX_LOGD_STORE_H

#include <log.h>
#include <stdint.h>

#include "logd_ring.h"

/*
 * logd file storage (plan 00 L4/L7/L8).
 *
 * Records are appended as text lines to "messages" inside the attached
 * directory, with four 1 MiB files in total:
 *
 *   messages    current
 *   messages.1  previous
 *   messages.2
 *   messages.3  oldest
 *
 * Rotation happens before a record that would cross LOGD_STORE_MAX_BYTES:
 * messages.3 is unlinked and messages[.2/.1] are renamed up, so the set never
 * exceeds 4 MiB.  "messages.seq" is a side file holding the sequence number
 * of the last record durably stored; it lets a restarted logd skip records
 * already on disk and reconcile the ones that only made it into the ring.
 *
 * Write failures (disk full, read-only volume, dead server) never block the
 * ring: the store turns degraded, keeps the records in memory and LOG_STATS
 * reports it.  After LOG_DETACH_STORAGE nothing is written any more.
 */

#define LOGD_STORE_MAX_BYTES (1024u * 1024u)
#define LOGD_STORE_FILES     4

typedef struct logd_store
{
    int      dir_fd;    /* attached directory, -1 when detached */
    int      dir_hold;  /* second reference to the same server handle */
    int      file_fd;   /* current "messages", -1 when not open */
    int      seq_fd;    /* "messages.seq" cursor file */
    uint64_t boot_id;   /* shared boot tag the cursor belongs to */
    uint64_t last_seq;  /* last sequence durably stored */
    uint64_t next_seq;  /* ring sequence space at attach time */
    uint64_t file_size; /* bytes in the current "messages" */
    uint64_t bytes;     /* total bytes appended since logd started */
    uint64_t records;   /* total records appended since logd started */
    uint64_t dropped;   /* records lost by storage since logd started */
    uint32_t attached;  /* a directory is attached */
    uint32_t degraded;  /* storage unavailable; ring keeps serving */
} logd_store_t;

void logd_store_init(logd_store_t *st);

/*
 * Attach @dir_fd (a directory) as the storage root.  Takes ownership of the
 * descriptor in every case.  @next_seq is the ring's next sequence number
 * and @boot_id tags the cursor: a cursor written by an earlier boot is
 * ignored.  An already attached store is detached first.  Returns 0 when the
 * descriptor was accepted (the store may still be degraded, e.g. read-only)
 * or -EBADF for a negative descriptor.
 */
int logd_store_attach(logd_store_t *st, int dir_fd, uint64_t next_seq,
                      uint64_t boot_id);

/* fsync and close everything.  Idempotent; no write happens afterwards. */
void logd_store_detach(logd_store_t *st);

/* Append one record; returns 0, or -1 when it was not stored. */
int logd_store_record(logd_store_t *st, const log_hdr_t *hdr, const char *msg);

/*
 * Write every ring record newer than the stored cursor (restart safety):
 * records already on disk are skipped, records that only reached the ring
 * are appended once.  Returns the number written.
 */
int logd_store_reconcile(logd_store_t *st, logd_ring_t *ring);

/* A record left the ring: if it was never stored, storage lost it. */
void logd_store_note_evict(logd_store_t *st, const log_hdr_t *hdr);

/* 1 when storage is not usable right now. */
int logd_store_degraded(const logd_store_t *st);

#endif /* _MUPIX_LOGD_STORE_H */
