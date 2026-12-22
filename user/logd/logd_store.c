// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// user/logd/logd_store.c
#include "logd_store.h"

#include <errno.h>
#include <fcntl.h>
#include <log_proto.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * Four fixed names make up the whole log: the current file plus three
 * rotated copies.  messages.seq is the durable cursor, not part of the set.
 */
static const char *const g_names[LOGD_STORE_FILES] = {
    "messages", "messages.1", "messages.2", "messages.3",
};
#define SEQ_NAME "messages.seq"

/* The cursor file: 16 hex boot digits, a space, 20 decimal sequence digits,
 * a newline.  Fixed width so an in-place rewrite never leaves old digits. */
#define SEQ_TEXT_LEN 20
#define SEQ_FILE_LEN (16 + 1 + SEQ_TEXT_LEN + 1)

/* Zero the store: no directory, no file, degraded until attached. */
void logd_store_init(logd_store_t *st)
{
    memset(st, 0, sizeof(*st));
    st->dir_fd = -1;
    st->dir_hold = -1;
    st->file_fd = -1;
    st->seq_fd = -1;
    st->degraded = 1;
}

static void u64_to_hex(char *dst, uint64_t v)
{
    static const char digits[] = "0123456789abcdef";

    for (int i = 15; i >= 0; i--)
    {
        dst[i] = digits[v & 0xFu];
        v >>= 4;
    }
}

static uint64_t hex_to_u64(const char *s, size_t n)
{
    uint64_t v = 0;

    for (size_t i = 0; i < n; i++)
    {
        uint32_t d;
        if (s[i] >= '0' && s[i] <= '9')
            d = (uint32_t)(s[i] - '0');
        else if (s[i] >= 'a' && s[i] <= 'f')
            d = (uint32_t)(s[i] - 'a' + 10);
        else if (s[i] >= 'A' && s[i] <= 'F')
            d = (uint32_t)(s[i] - 'A' + 10);
        else
            break;
        v = (v << 4) | d;
    }
    return v;
}

/* Decimal without 64-bit division (i386 userland has no __udivdi3). */
static void u64_to_text(char *dst, uint64_t v)
{
    static const uint64_t pow10[] = {
        10000000000000000000ULL, 1000000000000000000ULL,
        100000000000000000ULL,  10000000000000000ULL,
        1000000000000000ULL,    100000000000000ULL,
        10000000000000ULL,      1000000000000ULL,
        100000000000ULL,        10000000000ULL,
        1000000000ULL,          100000000ULL,
        10000000ULL,            1000000ULL,
        100000ULL,              10000ULL,
        1000ULL,                100ULL,
        10ULL,                  1ULL,
    };

    for (size_t i = 0; i < sizeof(pow10) / sizeof(pow10[0]); i++)
    {
        unsigned digit = 0;
        while (v >= pow10[i])
        {
            v -= pow10[i];
            digit++;
        }
        *dst++ = (char)('0' + digit);
    }
}

static uint64_t text_to_u64(const char *s, size_t n)
{
    uint64_t v = 0;

    for (size_t i = 0; i < n; i++)
    {
        if (s[i] < '0' || s[i] > '9')
            break;
        v = v * 10u + (uint64_t)(s[i] - '0');
    }
    return v;
}

/* Write the whole buffer, tolerating short writes. */
static int write_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;

    while (done < len)
    {
        const int n = write(fd, buf + done, (int)(len - done));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int seq_store(logd_store_t *st, uint64_t seq)
{
    char text[SEQ_FILE_LEN];

    if (st->seq_fd < 0)
        return -1;
    u64_to_hex(text, st->boot_id);
    text[16] = ' ';
    u64_to_text(text + 17, seq);
    text[SEQ_FILE_LEN - 1] = '\n';
    if (lseek(st->seq_fd, 0, 0) < 0)
        return -1;
    return write_all(st->seq_fd, text, sizeof(text));
}

static uint64_t seq_load(logd_store_t *st)
{
    char text[SEQ_FILE_LEN];
    int n;

    if (st->seq_fd < 0)
        return 0;
    if (lseek(st->seq_fd, 0, 0) < 0)
        return 0;
    n = read(st->seq_fd, text, sizeof(text));
    if (n < SEQ_FILE_LEN || text[16] != ' ')
        return 0;
    /* A cursor from another boot says nothing about this ring's sequence. */
    if (hex_to_u64(text, 16) != st->boot_id)
        return 0;
    return text_to_u64(text + 17, SEQ_TEXT_LEN);
}

/* Storage failed: stop writing but keep the ring and the attach state. */
static void store_degrade(logd_store_t *st)
{
    st->degraded = 1;
    if (st->file_fd >= 0)
    {
        (void)close(st->file_fd);
        st->file_fd = -1;
    }
}

/*
 * Shift the set up by one and start a fresh current file:
 *   unlink messages.3; messages.2 -> .3; messages.1 -> .2; messages -> .1
 */
static int store_rotate(logd_store_t *st)
{
    if (st->file_fd >= 0)
    {
        (void)close(st->file_fd);
        st->file_fd = -1;
    }

    if (unlinkat(st->dir_fd, g_names[3], 0) < 0 && errno != ENOENT)
        return -1;
    for (int i = LOGD_STORE_FILES - 2; i >= 0; i--)
    {
        if (renameat(st->dir_fd, g_names[i], st->dir_fd, g_names[i + 1]) < 0 &&
            errno != ENOENT)
            return -1;
    }

    st->file_fd = openat(st->dir_fd, g_names[0], O_WRONLY | O_APPEND | O_CREAT,
                        0644);
    if (st->file_fd < 0)
        return -1;
    st->file_size = 0;
    return 0;
}

/* Bind a storage directory and reload its durable cursor. */
int logd_store_attach(logd_store_t *st, int dir_fd, uint64_t next_seq,
                      uint64_t boot_id)
{
    if (st->attached)
        logd_store_detach(st);

    st->attached = 1;
    st->degraded = 0;
    st->next_seq = next_seq;
    st->boot_id = boot_id;
    st->last_seq = 0;

    if (dir_fd < 0)
    {
        st->degraded = 1;
        return -EBADF;
    }

    st->dir_fd = dir_fd;

    /*
     * Both opens also validate the descriptor: a non-directory fails with
     * ENOTDIR (fssrv) or EBADF (kernel VFS), which degrades the store
     * without taking logd down.
     */
    st->seq_fd = openat(dir_fd, SEQ_NAME, O_RDWR | O_CREAT, 0644);
    const int seq_err = errno;
    st->file_fd = openat(dir_fd, g_names[0], O_WRONLY | O_APPEND | O_CREAT,
                         0644);
    const int file_err = errno;

    /*
     * The sender's close() releases the server-side directory handle even
     * though we still hold the transferred capability.  openat() above has
     * classified the descriptor, so a dup now takes a second server
     * reference when it is an MXFD token; the handle then lives until our
     * detach.
     */
    st->dir_hold = dup(dir_fd);
    if (st->seq_fd < 0 || st->file_fd < 0 || st->dir_hold < 0)
    {
        printf("logd: storage open failed (seq=%d file=%d)\n", seq_err,
               file_err);
        store_degrade(st);
        return 0;
    }

    st->last_seq = seq_load(st);

    const int end = lseek(st->file_fd, 0, 2 /* SEEK_END */);
    st->file_size = end > 0 ? (uint64_t)end : 0;

    return 0;
}

/* Flush the current file and the cursor, then release every descriptor. */
void logd_store_detach(logd_store_t *st)
{
    if (st->file_fd >= 0)
    {
        (void)fsync(st->file_fd);
        (void)close(st->file_fd);
        st->file_fd = -1;
    }
    if (st->seq_fd >= 0)
    {
        (void)fsync(st->seq_fd);
        (void)close(st->seq_fd);
        st->seq_fd = -1;
    }
    /*
     * Two capabilities hold the same server handle: the first close drops
     * it to zero, the second fails harmlessly and is ignored.
     */
    if (st->dir_hold >= 0)
    {
        (void)close(st->dir_hold);
        st->dir_hold = -1;
    }
    if (st->dir_fd >= 0)
    {
        (void)close(st->dir_fd);
        st->dir_fd = -1;
    }
    st->attached = 0;
    st->degraded = 1;
    st->file_size = 0;
}

/* Append one record and publish its sequence; -1 when it was not stored. */
int logd_store_record(logd_store_t *st, const log_hdr_t *hdr, const char *msg)
{
    char line[LOG_MSG_MAX + 160];
    size_t len;

    if (!st->attached || st->degraded || st->file_fd < 0 || !hdr)
        return -1;
    if (hdr->seq <= st->last_seq)
        return 0; /* already on disk */

    len = log_record_format(hdr, msg, line, sizeof(line));
    if (len >= sizeof(line))
        return -1;

    if (st->file_size + (uint64_t)len > LOGD_STORE_MAX_BYTES &&
        store_rotate(st) < 0)
    {
        store_degrade(st);
        return -1;
    }

    if (write_all(st->file_fd, line, len) < 0)
    {
        store_degrade(st);
        return -1;
    }

    /*
     * Publish the cursor after the record.  A crash in between can repeat
     * the newest record on the next reconcile, never lose an older one.
     */
    if (seq_store(st, hdr->seq) < 0 || fsync(st->seq_fd) < 0)
    {
        store_degrade(st);
        return -1;
    }

    st->last_seq = hdr->seq;
    st->file_size += (uint64_t)len;
    st->bytes += (uint64_t)len;
    st->records++;
    return 0;
}

/* One reconciliation burst: appends are grouped, the cursor moves once. */
typedef struct reconcile_batch
{
    char     buf[16 * 1024];
    size_t   len;
    uint64_t last_seq;
    int      records;
    int      written;
} reconcile_batch_t;

static int rb_flush(logd_store_t *st, reconcile_batch_t *rb)
{
    if (rb->len == 0)
        return 0;
    if (st->file_size + rb->len > LOGD_STORE_MAX_BYTES && store_rotate(st) < 0)
    {
        store_degrade(st);
        return -1;
    }
    if (write_all(st->file_fd, rb->buf, rb->len) < 0)
    {
        store_degrade(st);
        return -1;
    }
    st->file_size += rb->len;
    st->bytes += rb->len;
    if (rb->last_seq)
        st->last_seq = rb->last_seq;
    rb->written += rb->records;
    rb->len = 0;
    rb->records = 0;
    return 0;
}

/* Queue one text line; @seq 0 marks a synthetic line (not a record). */
static int rb_put(logd_store_t *st, reconcile_batch_t *rb, const char *line,
                  size_t len, uint64_t seq)
{
    if (rb->len + len > sizeof(rb->buf))
    {
        if (rb_flush(st, rb) < 0)
            return -1;
    }
    memcpy(rb->buf + rb->len, line, len);
    rb->len += len;
    if (seq)
    {
        rb->last_seq = seq;
        rb->records++;
    }
    return 0;
}

/* Write the ring records the durable cursor has not seen yet. */
int logd_store_reconcile(logd_store_t *st, logd_ring_t *ring)
{
    logd_ring_iter_t it;
    log_hdr_t hdr;
    log_hdr_t gap;
    char msg[LOG_MSG_MAX];
    char line[LOG_MSG_MAX + 160];
    static reconcile_batch_t rb;

    if (!st->attached || st->degraded)
        return 0;

    memset(&rb, 0, sizeof(rb));

    /*
     * Reconciliation is a recovery burst, not the live path: records are
     * grouped into large appends and the cursor is fsynced once at the
     * end.  A crash here can repeat the burst, never lose an older record.
     */
    logd_ring_iter_init(ring, &it);
    while (logd_ring_iter_next(ring, &it, &hdr, msg, sizeof(msg)))
    {
        if (hdr.seq <= st->last_seq)
            continue;

        /* A hole means the ring wrapped before these records were stored:
         * write one explicit marker so the file is self-describing. */
        if (st->last_seq != 0 && hdr.seq > st->last_seq + 1)
        {
            st->dropped += hdr.seq - st->last_seq - 1;

            memset(&gap, 0, sizeof(gap));
            gap.mono_ns = hdr.mono_ns;
            gap.severity = LOG_SEV_WARN;
            gap.component_len = 3;
            memcpy(gap.component, "log", 3);
            gap.event_id = LOG_EVENT_KERNEL_DROPPED;
            gap.msg_len = 15;
            const size_t glen = log_record_format(
                &gap, "records dropped", line, sizeof(line));
            if (glen < sizeof(line) &&
                rb_put(st, &rb, line, glen, 0) < 0)
                return rb.written;
        }

        const size_t len = log_record_format(&hdr, msg, line, sizeof(line));
        if (len >= sizeof(line))
            continue;
        if (rb_put(st, &rb, line, len, hdr.seq) < 0)
            return rb.written;
    }

    if (rb_flush(st, &rb) < 0)
        return rb.written;

    if (rb.written)
    {
        if (seq_store(st, st->last_seq) < 0 || fsync(st->seq_fd) < 0)
            store_degrade(st);
    }
    return rb.written;
}

/* A record left the ring before it reached storage. */
void logd_store_note_evict(logd_store_t *st, const log_hdr_t *hdr)
{
    if (hdr && hdr->seq > st->last_seq)
        st->dropped++;
}

/* 1 when storage is detached or has failed. */
int logd_store_degraded(const logd_store_t *st)
{
    return !st->attached || st->degraded;
}
