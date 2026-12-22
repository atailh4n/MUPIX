// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/log.h
#ifndef _MUPIX_LOG_H
#define _MUPIX_LOG_H

#include <stddef.h>
#include <stdint.h>

/*
 * MUPIX central logging ABI (plan 00 §3.4, L1-L4).
 *
 * Two record paths share ONE record format:
 *
 *   - the kernel ring (kernel/utility/klog.c), read directly with
 *     SYS_DMESG under CAP_SYSLOG;
 *   - the logd service, reached over IPC v2 at /services/log
 *     (LOG_WRITE / LOG_QUERY / LOG_STATS / LOG_ATTACH_STORAGE /
 *     LOG_DETACH_STORAGE).
 *
 * This header is the single source of truth for the record header, the
 * severity/flag/event-ID spaces and the LOG_* payloads.  The kernel
 * includes it too (kernel/include/kernel/klog.h); it depends on nothing
 * but <stdint.h> and <stddef.h> so both worlds can use it.
 *
 * WIRE FORMAT
 *   Every structure below is fixed-width and architecture-independent:
 *   fields are explicit uintNN_t/intNN_t, ordered so no implicit padding
 *   appears, and each struct is pinned with _Static_assert on its size
 *   and on every field offset.  Multi-byte fields are host-endian inside
 *   one machine; the format is about layout, not cross-endian transfer.
 *
 * PRIVACY (L13)
 *   A record is diagnostic metadata, never a data dump.  Passwords,
 *   password hashes (PHC strings), tokens, key material and file content
 *   are NEVER placed in a record, in any field.  Callers redact before
 *   logging; libs/liblog provides log_redact() for the common
 *   "key=value" shapes.  An event may name WHAT failed, never the secret
 *   that was checked.
 */

/* ------------------------------------------------------------------ */
/* Limits and record header (L2, L13)                                  */
/* ------------------------------------------------------------------ */

#define LOG_MSG_MAX  512
#define LOG_COMP_MAX 16

/* Severity levels, ordered: a larger value is more important. */
#define LOG_SEV_TRACE 0
#define LOG_SEV_DEBUG 1
#define LOG_SEV_INFO  2
#define LOG_SEV_WARN  3
#define LOG_SEV_ERROR 4
#define LOG_SEV_FATAL 5
#define LOG_SEV_MAX   LOG_SEV_FATAL

/* Record flags.  Readers ignore unknown bits. */
#define LOG_F_TRUNCATED 0x0001u
#define LOG_F_KNOWN     0x0001u

/*
 * Record header.  Layout is ABI: 56 bytes, 8-byte aligned.  component_len
 * and msg_len are the single source of truth; component[] is NUL padded
 * but not NUL terminated, and the message needs no terminator either.
 * A stored record is this header followed by msg_len message bytes and
 * padded with zeroes to an 8-byte boundary.
 *
 * seq/mono_ns/pid/generation are filled by the writer that owns them:
 * the kernel ring or logd.  pid/generation come from the kernel peer cred of
 * the sending process (L3), never from the message itself.  A record with
 * pid == 0 is a kernel record (see log_record_source()).
 */
typedef struct log_hdr
{
    uint64_t seq;         /* kernel/logd monotonic record number */
    uint64_t mono_ns;     /* monotonic timestamp */
    uint32_t pid;         /* peer cred (0 for kernel records) */
    uint32_t generation;  /* process generation (0 for kernel records) */
    int32_t  error;       /* 0 or -errno */
    uint16_t event_id;    /* 0 = none; LOG_EVENT_* */
    uint8_t  severity;    /* LOG_SEV_* */
    uint8_t  component_len;
    uint16_t msg_len;
    uint16_t flags;       /* LOG_F_* */
    uint32_t reserved;    /* must be 0 */
    char     component[LOG_COMP_MAX]; /* component_len valid bytes */
    /* char msg[msg_len] follows immediately; the record is 8-byte padded */
} __attribute__((aligned(8))) log_hdr_t;

_Static_assert(sizeof(log_hdr_t) == 56, "log_hdr_t is a 56-byte ABI record");
_Static_assert(_Alignof(log_hdr_t) == 8, "log_hdr_t is 8-byte aligned");
_Static_assert(__builtin_offsetof(log_hdr_t, seq) == 0, "log_hdr_t seq ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, mono_ns) == 8,
               "log_hdr_t mono_ns ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, pid) == 16, "log_hdr_t pid ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, generation) == 20,
               "log_hdr_t generation ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, error) == 24,
               "log_hdr_t error ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, event_id) == 28,
               "log_hdr_t event_id ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, severity) == 30,
               "log_hdr_t severity ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, component_len) == 31,
               "log_hdr_t component_len ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, msg_len) == 32,
               "log_hdr_t msg_len ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, flags) == 34,
               "log_hdr_t flags ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, reserved) == 36,
               "log_hdr_t reserved ABI");
_Static_assert(__builtin_offsetof(log_hdr_t, component) == 40,
               "log_hdr_t component ABI");

/* Whole-record size: header + message, rounded up to 8 bytes. */
static inline size_t log_record_size(uint16_t msg_len)
{
    return (sizeof(log_hdr_t) + (size_t)msg_len + 7u) & ~(size_t)7u;
}

/* Largest record the format can carry (header + LOG_MSG_MAX).  A sizeof
 * expression, so it stays usable for array sizes and static asserts. */
#define LOG_RECORD_MAX ((sizeof(log_hdr_t) + LOG_MSG_MAX + 7u) & ~(size_t)7u)

static inline int log_severity_valid(uint8_t severity)
{
    return severity <= LOG_SEV_MAX;
}

/* Message bytes of a stored record (not NUL terminated). */
static inline const char *log_record_msg(const log_hdr_t *hdr)
{
    return (const char *)((const uint8_t *)hdr + sizeof(*hdr));
}

/*
 * Source of a record: kernel records have no owning process (pid 0),
 * everything logd accepted from a client carries the peer cred.
 */
#define LOG_SRC_KERNEL 0x01u
#define LOG_SRC_USER   0x02u
#define LOG_SRC_ALL    (LOG_SRC_KERNEL | LOG_SRC_USER)

static inline uint8_t log_record_source(const log_hdr_t *hdr)
{
    return hdr->pid ? LOG_SRC_USER : LOG_SRC_KERNEL;
}

/*
 * Bounds-check a record that a reader found in a buffer: the lengths must
 * fit their wire fields and the whole padded record must fit in avail.
 * Returns 1 when the record is sane, 0 otherwise.
 */
static inline int log_record_valid(const log_hdr_t *hdr, size_t avail)
{
    if (!hdr || avail < sizeof(*hdr))
        return 0;
    if (hdr->component_len > LOG_COMP_MAX)
        return 0;
    if (hdr->msg_len > LOG_MSG_MAX)
        return 0;
    if (hdr->severity > LOG_SEV_MAX)
        return 0;
    if (log_record_size(hdr->msg_len) > avail)
        return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Event ID space (L11)                                               */
/* ------------------------------------------------------------------ */

/*
 * Event IDs are 16 bit and grouped by subsystem in the high byte.  Every
 * task that adds an ID extends this table; the low byte is the event.
 * 0x0000 means "no event".
 */
#define LOG_EVENT_SPACE_MASK 0xFF00u
#define LOG_EVENT_ID_MASK    0x00FFu

#define LOG_EVENT_SPACE_KERNEL 0x0000u
#define LOG_EVENT_SPACE_AUTH   0x0100u
#define LOG_EVENT_SPACE_VFS    0x0200u
#define LOG_EVENT_SPACE_DEVICE 0x0300u
#define LOG_EVENT_SPACE_BOOT   0x0400u
#define LOG_EVENT_SPACE_NET    0x0500u
#define LOG_EVENT_SPACE_BLOCK  0x0600u

#define LOG_EVENT_NONE 0x0000u

/* 0x00xx - kernel. */
#define LOG_EVENT_KERNEL_PANIC   0x0001u
#define LOG_EVENT_KERNEL_FAULT   0x0002u
#define LOG_EVENT_KERNEL_BOOT    0x0003u
#define LOG_EVENT_KERNEL_CONSOLE 0x0004u
#define LOG_EVENT_KERNEL_DROPPED 0x0005u

/* 0x01xx - authentication (details are 05's). */
#define LOG_EVENT_AUTH_DENIED     0x0101u
#define LOG_EVENT_AUTH_LOGIN      0x0102u
#define LOG_EVENT_AUTH_LOGOUT     0x0103u
#define LOG_EVENT_AUTH_CRED_CHANGE 0x0104u

/* 0x02xx - VFS. */
#define LOG_EVENT_VFS_ACCESS_ERROR 0x0201u
#define LOG_EVENT_VFS_MOUNT        0x0202u
#define LOG_EVENT_VFS_UNMOUNT      0x0203u
#define LOG_EVENT_VFS_CORRUPT      0x0204u

/* 0x03xx - devices. */
#define LOG_EVENT_DEV_CLAIM      0x0301u
#define LOG_EVENT_DEV_RELEASE    0x0302u
#define LOG_EVENT_DEV_QUARANTINE 0x0303u
#define LOG_EVENT_DEV_FAULT      0x0304u

/* 0x04xx - boot, init and services. */
#define LOG_EVENT_BOOT_STAGE     0x0401u
#define LOG_EVENT_SERVICE_START  0x0402u
#define LOG_EVENT_SERVICE_EXIT   0x0403u
#define LOG_EVENT_SERVICE_CRASH  0x0404u
#define LOG_EVENT_SERVICE_RESTART 0x0405u

/*
 * Shutdown coordinator phases (plan 0.10-03 §3.8).  The plan numbers them
 * 0x0400..0x040C, but 0x0401..0x0405 were already taken by boot/service
 * events, so the coordinator owns the 0x0410..0x041F sub-range instead.
 * Every record carries the phase in its message; the event id says whether
 * it is a request, a completed phase or a denial.
 */
#define LOG_EVENT_SHUTDOWN_REQUEST 0x0410u
#define LOG_EVENT_SHUTDOWN_FREEZE  0x0411u
#define LOG_EVENT_SHUTDOWN_SESSION 0x0412u
#define LOG_EVENT_SHUTDOWN_SYNC    0x0413u
#define LOG_EVENT_SHUTDOWN_UNMOUNT 0x0414u
#define LOG_EVENT_SHUTDOWN_STOP_FS 0x0415u
#define LOG_EVENT_SHUTDOWN_FLUSH   0x0416u
#define LOG_EVENT_SHUTDOWN_STOP_BLOCK 0x0417u
#define LOG_EVENT_SHUTDOWN_UNBIND  0x0418u
#define LOG_EVENT_SHUTDOWN_DMA     0x0419u
#define LOG_EVENT_SHUTDOWN_FINAL   0x041Au
#define LOG_EVENT_SHUTDOWN_POWER   0x041Bu
#define LOG_EVENT_SHUTDOWN_DENIED  0x041Cu

/* 0x05xx - network. */
#define LOG_EVENT_NET_LINK   0x0501u
#define LOG_EVENT_NET_ERROR  0x0502u
#define LOG_EVENT_NET_PROTO  0x0503u

/* 0x06xx - block layer. */
#define LOG_EVENT_BLOCK_IO_ERROR 0x0601u
#define LOG_EVENT_BLOCK_MEDIA    0x0602u

static inline uint16_t log_event_space(uint16_t event_id)
{
    return (uint16_t)(event_id & LOG_EVENT_SPACE_MASK);
}

/*
 * Audit events (L12) are the security-relevant records whose volume a
 * hostile or buggy sender must not control: a rate limiter allows at most
 * one of them per sender and event per LOG_AUDIT_WINDOW_NS and counts the
 * suppressed rest.  The kernel ring and logd both apply the same policy.
 */
#define LOG_AUDIT_WINDOW_NS 1000000000ull

static inline int log_event_is_audit(uint16_t event_id)
{
    switch (event_id)
    {
    case LOG_EVENT_AUTH_DENIED:
    case LOG_EVENT_VFS_ACCESS_ERROR:
    case LOG_EVENT_DEV_CLAIM:
    case LOG_EVENT_DEV_RELEASE:
    case LOG_EVENT_DEV_QUARANTINE:
    case LOG_EVENT_SERVICE_CRASH:
    case LOG_EVENT_SERVICE_RESTART:
    case LOG_EVENT_SHUTDOWN_DENIED:
        return 1;
    default:
        return 0;
    }
}

/*
 * Default severity of an event (L12): denials and access errors warn,
 * device faults/quarantines and service crashes are errors, ordinary
 * lifecycle events are informational.  An event with no rule follows its
 * error code: an error is an ERROR record, otherwise INFO.
 *
 * ERROR/FATAL is the reserved, unevictable class in logd, so only genuine
 * faults use it.  A routine denial or a missing optional device stays WARN:
 * a stream of ERROR records would pin the reserve and starve every lower
 * severity, which is exactly what the reserve must not do.
 */
static inline uint8_t log_event_severity(uint16_t event_id, int32_t error)
{
    switch (event_id)
    {
    case LOG_EVENT_AUTH_DENIED:
    case LOG_EVENT_VFS_ACCESS_ERROR:
    case LOG_EVENT_SERVICE_RESTART:
    case LOG_EVENT_SHUTDOWN_DENIED:
        return LOG_SEV_WARN;
    case LOG_EVENT_DEV_FAULT:
    case LOG_EVENT_DEV_QUARANTINE:
    case LOG_EVENT_SERVICE_CRASH:
    case LOG_EVENT_NET_ERROR:
    case LOG_EVENT_BLOCK_IO_ERROR:
        return LOG_SEV_ERROR;
    case LOG_EVENT_KERNEL_PANIC:
        return LOG_SEV_FATAL;
    case LOG_EVENT_KERNEL_FAULT:
        return LOG_SEV_ERROR;
    case LOG_EVENT_DEV_CLAIM:
    case LOG_EVENT_DEV_RELEASE:
    case LOG_EVENT_SERVICE_START:
    case LOG_EVENT_SERVICE_EXIT:
    case LOG_EVENT_BOOT_STAGE:
    case LOG_EVENT_VFS_UNMOUNT:
        return error < 0 ? LOG_SEV_ERROR : LOG_SEV_INFO;
    case LOG_EVENT_VFS_MOUNT:
    case LOG_EVENT_NET_LINK:
    case LOG_EVENT_BLOCK_MEDIA:
        /* A service that keeps running degraded warns; it is not a fault. */
        return error < 0 ? LOG_SEV_WARN : LOG_SEV_INFO;
    default:
        break;
    }
    return error < 0 ? LOG_SEV_ERROR : LOG_SEV_INFO;
}

/* ------------------------------------------------------------------ */
/* IPC protocol (L6, L9, L10)                                         */
/* ------------------------------------------------------------------ */

/*
 * logd is discovered as /services/log with service_open(); the endpoint
 * grants ACCESS_IPC_SEND (LOG_WRITE) and ACCESS_IPC_CALL (the rest).
 * Messages are IPC v2 envelopes (mupix_ipc_msg_t, <ipc.h>):
 *
 *   proto  LOG_IPC_PROTO
 *   words[0]  LOG_OP_* in the low 16 bits (LOG_OP_WORD_OP)
 *   words[1]  payload/buffer length for the operation
 *   words[2..3] reserved, 0
 *   cap_fd    the operation's shared-memory or capability fd (-1 if none)
 *
 * The payloads travel in shared memory because a record is much larger
 * than the four envelope words.  Replies reuse the envelope in place:
 * words[0] is the status (0 or a negative errno) and words[1] a detail
 * (payload size).  Errors use the kernel's Linux errno numbers.
 *
 * LOG_WRITE (one-way send, IPC_FLAG_NONBLOCK; L6)
 *   words[0]  LOG_OP_WRITE
 *   words[1]  payload length = sizeof(log_write_req_t) + msg_len
 *   cap_fd    readable SHM holding the log_write_req_t + message
 *   No reply.  -EAGAIN means the queue is full; the severity policy is
 *   the server's (it drops TRACE/DEBUG/INFO first and reserves 25% of the
 *   ring for ERROR/FATAL).  pid/generation/mono_ns/seq are NOT in the
 *   payload: the server fills them from peer cred and its own clock.
 *
 * LOG_QUERY (call; L10)
 *   words[0]  LOG_OP_QUERY
 *   words[1]  SHM length the caller mapped
 *   cap_fd    writable SHM: log_query_req_t in, log_query_resp_t +
 *             records out
 *   The reply's words[1] is sizeof(log_query_resp_t) + used_bytes.
 *
 * LOG_STATS (call)
 *   words[0]  LOG_OP_STATS
 *   words[1]  sizeof(log_stats_t)
 *   cap_fd    writable SHM of at least sizeof(log_stats_t)
 *
 * LOG_ATTACH_STORAGE (call; L8)
 *   words[0]  LOG_OP_ATTACH_STORAGE
 *   cap_fd    directory fd, transferred with its rights
 *   Sent by init after the root is mounted and fssrv is ready.
 *
 * LOG_DETACH_STORAGE (call; L8)
 *   words[0]  LOG_OP_DETACH_STORAGE
 *   cap_fd    -1
 *   Sent before shutdown, before the filesystem is synced.
 */

#define LOG_SERVICE_NAME "log"
#define LOG_IPC_PROTO    0x4c4f4731u /* "LOG1" */

#define LOG_OP_WRITE          1u
#define LOG_OP_QUERY          2u
#define LOG_OP_STATS          3u
#define LOG_OP_ATTACH_STORAGE 4u
#define LOG_OP_DETACH_STORAGE 5u

#define LOG_OP_WORD_OP   0
#define LOG_OP_WORD_LEN  1
#define LOG_OP_WORD_AUX  2
#define LOG_OP_WORD_AUX2 3

#define LOG_REP_WORD_STATUS 0
#define LOG_REP_WORD_LEN    1

/* Signed status carried in a 64-bit envelope word. */
static inline int32_t log_status(uint64_t word)
{
    return (int32_t)(uint32_t)word;
}

static inline uint64_t log_status_word(int32_t status)
{
    return (uint64_t)(uint32_t)status;
}

/* Query limits (L10): one call returns at most 4096 records / 256 KiB. */
#define LOG_QUERY_MAX_RECORDS 4096u
#define LOG_QUERY_MAX_BYTES   (256u * 1024u)

/*
 * Query filter.  pid == 0 means the caller's own pid; generation == 0
 * means "any" for a CAP_SYSLOG caller and the caller's own generation
 * otherwise.  component is a PREFIX match and an empty component matches
 * every component.  since_ns/until_ns are inclusive bounds on mono_ns,
 * 0 meaning "no bound".  source is a LOG_SRC_* mask, 0 meaning all.
 */
typedef struct log_filter
{
    uint64_t since_ns;     /* 0 = no lower bound */
    uint64_t until_ns;     /* 0 = no upper bound */
    uint32_t pid;          /* 0 = caller's pid */
    uint32_t generation;   /* 0 = any (CAP_SYSLOG) / caller's */
    uint16_t event_id;     /* 0 = any */
    uint8_t  min_severity; /* LOG_SEV_* */
    uint8_t  source;       /* LOG_SRC_* mask */
    uint8_t  component_len;
    uint8_t  reserved[3];  /* must be 0 */
    char     component[LOG_COMP_MAX]; /* component_len valid bytes */
} log_filter_t;

_Static_assert(sizeof(log_filter_t) == 48, "log_filter_t is 48 bytes");
_Static_assert(__builtin_offsetof(log_filter_t, since_ns) == 0,
               "log_filter_t since_ns ABI");
_Static_assert(__builtin_offsetof(log_filter_t, until_ns) == 8,
               "log_filter_t until_ns ABI");
_Static_assert(__builtin_offsetof(log_filter_t, pid) == 16,
               "log_filter_t pid ABI");
_Static_assert(__builtin_offsetof(log_filter_t, generation) == 20,
               "log_filter_t generation ABI");
_Static_assert(__builtin_offsetof(log_filter_t, event_id) == 24,
               "log_filter_t event_id ABI");
_Static_assert(__builtin_offsetof(log_filter_t, min_severity) == 26,
               "log_filter_t min_severity ABI");
_Static_assert(__builtin_offsetof(log_filter_t, source) == 27,
               "log_filter_t source ABI");
_Static_assert(__builtin_offsetof(log_filter_t, component_len) == 28,
               "log_filter_t component_len ABI");
_Static_assert(__builtin_offsetof(log_filter_t, reserved) == 29,
               "log_filter_t reserved ABI");
_Static_assert(__builtin_offsetof(log_filter_t, component) == 32,
               "log_filter_t component ABI");

/*
 * LOG_QUERY request, written at offset 0 of the shared buffer:
 *   { index, max_records, max_bytes, filter }
 * index is a 0-based ordinal in the filtered result set; the server
 * re-scans from the start (calls are not atomic with each other) and
 * records carry seq so a reader can detect a gap.
 */
typedef struct log_query_req
{
    uint32_t size;        /* sizeof(log_query_req_t) */
    uint32_t index;       /* first matching record to return */
    uint32_t max_records; /* <= LOG_QUERY_MAX_RECORDS */
    uint32_t max_bytes;   /* record bytes after log_query_resp_t */
    log_filter_t filter;
} log_query_req_t;

_Static_assert(sizeof(log_query_req_t) == 64, "log_query_req_t is 64 bytes");
_Static_assert(__builtin_offsetof(log_query_req_t, size) == 0,
               "log_query_req_t size ABI");
_Static_assert(__builtin_offsetof(log_query_req_t, index) == 4,
               "log_query_req_t index ABI");
_Static_assert(__builtin_offsetof(log_query_req_t, max_records) == 8,
               "log_query_req_t max_records ABI");
_Static_assert(__builtin_offsetof(log_query_req_t, max_bytes) == 12,
               "log_query_req_t max_bytes ABI");
_Static_assert(__builtin_offsetof(log_query_req_t, filter) == 16,
               "log_query_req_t filter ABI");

/*
 * LOG_QUERY response, written at offset 0 of the shared buffer over the
 * request; records follow at sizeof(log_query_resp_t), each one padded to
 * 8 bytes like a ring record.  total is the size of the whole filtered
 * result set, count what this reply carries and next_index the index to
 * pass to the next call (index + count when the reply was not cut short
 * by max_bytes).  Nothing is atomic across calls.
 */
typedef struct log_query_resp
{
    uint32_t total;      /* matching records overall */
    uint32_t count;      /* records in this reply */
    uint32_t next_index; /* index for the next call */
    uint32_t used_bytes; /* record bytes after this header */
} log_query_resp_t;

_Static_assert(sizeof(log_query_resp_t) == 16, "log_query_resp_t is 16 bytes");
_Static_assert(__builtin_offsetof(log_query_resp_t, total) == 0,
               "log_query_resp_t total ABI");
_Static_assert(__builtin_offsetof(log_query_resp_t, count) == 4,
               "log_query_resp_t count ABI");
_Static_assert(__builtin_offsetof(log_query_resp_t, next_index) == 8,
               "log_query_resp_t next_index ABI");
_Static_assert(__builtin_offsetof(log_query_resp_t, used_bytes) == 12,
               "log_query_resp_t used_bytes ABI");

/* Full LOG_QUERY shared buffer: response header + the maximum records. */
#define LOG_QUERY_BUF_SIZE (sizeof(log_query_resp_t) + LOG_QUERY_MAX_BYTES)

/*
 * LOG_STATS payload (one fixed record, L6/L8).  Counters are monotonic
 * since logd started unless noted; the ring fields are snapshots.
 */
typedef struct log_stats
{
    uint64_t seq_last;         /* last record sequence assigned */
    uint64_t records;          /* records currently in the ring */
    uint64_t bytes;            /* bytes currently in the ring */
    uint64_t dropped;          /* records dropped by policy/quota */
    uint64_t writes;           /* LOG_WRITE records accepted */
    uint64_t queries;          /* LOG_QUERY calls served */
    uint64_t storage_bytes;    /* bytes appended to storage */
    uint64_t storage_dropped;  /* records lost by storage */
    uint32_t capacity_records; /* ring capacity in records */
    uint32_t capacity_bytes;   /* ring capacity in bytes */
    uint32_t degraded;         /* 1 = storage unavailable */
    uint32_t reserved;         /* must be 0 */
} log_stats_t;

_Static_assert(sizeof(log_stats_t) == 80, "log_stats_t is 80 bytes");
_Static_assert(__builtin_offsetof(log_stats_t, seq_last) == 0,
               "log_stats_t seq_last ABI");
_Static_assert(__builtin_offsetof(log_stats_t, records) == 8,
               "log_stats_t records ABI");
_Static_assert(__builtin_offsetof(log_stats_t, bytes) == 16,
               "log_stats_t bytes ABI");
_Static_assert(__builtin_offsetof(log_stats_t, dropped) == 24,
               "log_stats_t dropped ABI");
_Static_assert(__builtin_offsetof(log_stats_t, writes) == 32,
               "log_stats_t writes ABI");
_Static_assert(__builtin_offsetof(log_stats_t, queries) == 40,
               "log_stats_t queries ABI");
_Static_assert(__builtin_offsetof(log_stats_t, storage_bytes) == 48,
               "log_stats_t storage_bytes ABI");
_Static_assert(__builtin_offsetof(log_stats_t, storage_dropped) == 56,
               "log_stats_t storage_dropped ABI");
_Static_assert(__builtin_offsetof(log_stats_t, capacity_records) == 64,
               "log_stats_t capacity_records ABI");
_Static_assert(__builtin_offsetof(log_stats_t, capacity_bytes) == 68,
               "log_stats_t capacity_bytes ABI");
_Static_assert(__builtin_offsetof(log_stats_t, degraded) == 72,
               "log_stats_t degraded ABI");
_Static_assert(__builtin_offsetof(log_stats_t, reserved) == 76,
               "log_stats_t reserved ABI");

/*
 * LOG_WRITE payload, at offset 0 of the shared buffer:
 *   { severity, event_id, error, component[16], msg_len, flags, msg[] }
 * The sender fills only these fields; the server overwrites/derives
 * pid/generation/mono_ns/seq.  msg_len is capped at LOG_MSG_MAX and
 * LOG_F_TRUNCATED is set when the caller had to cut the message.
 */
typedef struct log_write_req
{
    uint32_t size;          /* sizeof(log_write_req_t) */
    uint32_t msg_len;       /* message bytes following the header */
    int32_t  error;         /* 0 or -errno */
    uint16_t event_id;      /* 0 = none */
    uint8_t  severity;      /* LOG_SEV_* */
    uint8_t  component_len;
    uint16_t flags;         /* LOG_F_* */
    uint16_t reserved;      /* must be 0 */
    uint32_t reserved2;     /* must be 0 */
    char     component[LOG_COMP_MAX]; /* component_len valid bytes */
    char     msg[];         /* msg_len bytes */
} log_write_req_t;

_Static_assert(sizeof(log_write_req_t) == 40, "log_write_req_t is 40 bytes");
_Static_assert(__builtin_offsetof(log_write_req_t, size) == 0,
               "log_write_req_t size ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, msg_len) == 4,
               "log_write_req_t msg_len ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, error) == 8,
               "log_write_req_t error ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, event_id) == 12,
               "log_write_req_t event_id ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, severity) == 14,
               "log_write_req_t severity ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, component_len) == 15,
               "log_write_req_t component_len ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, flags) == 16,
               "log_write_req_t flags ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, reserved) == 18,
               "log_write_req_t reserved ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, reserved2) == 20,
               "log_write_req_t reserved2 ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, component) == 24,
               "log_write_req_t component ABI");
_Static_assert(__builtin_offsetof(log_write_req_t, msg) == 40,
               "log_write_req_t msg ABI");

/* Full LOG_WRITE payload: header + the maximum message. */
#define LOG_WRITE_BUF_SIZE (sizeof(log_write_req_t) + LOG_MSG_MAX)

#endif /* _MUPIX_LOG_H */
