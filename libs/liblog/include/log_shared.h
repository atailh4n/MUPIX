// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/include/log_shared.h
#ifndef _MUPIX_LOG_SHARED_H
#define _MUPIX_LOG_SHARED_H

#include <log.h>
#include <stdint.h>

/*
 * logd shared state (plan 00 L3/L5/L7).
 *
 * init owns one shared-memory object for the whole life of PID 1 and passes
 * it to every logd instance:
 *
 *   - the in-memory record ring lives here, so records survive a logd crash
 *     and restart (L7),
 *   - the SYS_DMESG handoff cursor lives here, so a restarted logd resumes
 *     exactly where the previous one stopped instead of replaying records,
 *   - the pending handoff batch lives here with a small journal, so a crash
 *     in the middle of ingesting kernel records neither loses nor duplicates
 *     a record.
 *
 * The object is NOT a lock: init starts at most one logd instance at a time
 * (svcmgr waits for the old child to be reaped before a restart), so the
 * running instance is the only writer.  Fields that a crash can leave torn
 * are recovered by logd_ring_recover() on attach.
 */

#define LOGD_SHARED_MAGIC   0x4c4f4744u /* "LOGD" */
#define LOGD_SHARED_VERSION 1u

/* Ring capacity (L6): 256 KiB and at most 8192 records. */
#define LOGD_RING_CAPACITY   (256u * 1024u)
#define LOGD_RING_MAX_RECORDS 8192u

/* 25% of the ring is reserved for ERROR/FATAL records only. */
#define LOGD_RING_RESERVE   (LOGD_RING_CAPACITY / 4u)

/*
 * One SYS_DMESG batch.  The kernel ring is 64 KiB of records; formatted as
 * text the worst case (tiny records with the longest header) expands by
 * less than 2x, so 256 KiB drains it without the kernel ever skipping a
 * record (a skipped record still advances the cursor and would be lost).
 */
#define LOGD_BATCH_MAX (256u * 1024u)

/* Per-sender policy (L6). */
#define LOGD_QUOTA_BYTES (64u * 1024u)
#define LOGD_QUOTA_RATE  1000u /* records per second */
#define LOGD_QUOTA_SLOTS 8u

/*
 * Handoff progress word: the top bit marks one record commit in flight,
 * the low bits count consumed text bytes (LOGD_BATCH_MAX < 2^31).  One
 * 32-bit store moves it, so a crash leaves either the old or the new value,
 * never a mix, and the store is lock-free on all three architectures.
 */
#define LOGD_HANDOFF_INFLIGHT  0x80000000u
#define LOGD_HANDOFF_DONE_MASK 0x7FFFFFFFu

typedef struct logd_handoff
{
    uint64_t cursor;   /* committed: all kernel records <= cursor ingested */
    uint64_t target;   /* cursor after the pending batch (inactive: unused) */
    uint32_t progress; /* LOGD_HANDOFF_INFLIGHT | consumed bytes */
    /* Ring state before the in-flight record commit, for crash rollback. */
    uint64_t pre_next_seq;
    uint64_t pre_head;
    uint64_t pre_tail;
    uint64_t pre_used;
    uint64_t pre_records;
    uint32_t length;      /* bytes of text in the pending batch */
    uint32_t active;      /* 1 = text[0..length) is a batch to finish */
    uint32_t evicted_len; /* raw bytes saved from the in-flight append */
    uint32_t reserved;
    uint8_t  evicted[2048]; /* evicted records, for the rollback above */
    char     text[LOGD_BATCH_MAX];
} logd_handoff_t;

typedef struct logd_shared
{
    uint32_t magic;    /* LOGD_SHARED_MAGIC once initialized */
    uint32_t version;  /* LOGD_SHARED_VERSION */
    uint32_t ready;    /* init completed; magic/version are written last */
    uint32_t reserved;
    uint64_t boot_id;  /* unique per boot; storage cursors are tagged with it */

    /* Record ring bookkeeping (validated by logd_ring_recover). */
    uint64_t next_seq; /* sequence assigned to the next record */
    uint64_t head;     /* byte offset of the next write */
    uint64_t tail;     /* byte offset of the oldest record */
    uint64_t used;     /* bytes of complete records stored */
    uint64_t records;  /* number of complete records stored */
    uint64_t dropped;  /* records dropped by policy or quota */
    uint64_t writes;   /* LOG_WRITE records accepted */
    uint64_t queries;  /* LOG_QUERY calls served */

    logd_handoff_t handoff;
    uint8_t ring[LOGD_RING_CAPACITY];
} logd_shared_t;

#endif /* _MUPIX_LOG_SHARED_H */
