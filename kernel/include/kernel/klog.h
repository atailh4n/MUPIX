// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_KLOG_H
#define KERNEL_KLOG_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/*
 * The record format, severities, flags and limits are the public logging
 * ABI: libc/include/log.h is the single definition and the kernel compiles
 * the same header (the kernel include path carries libc/include).
 */
#include <log.h>

/**
 * Kernel log ring (plan 00 L1/L4).
 *
 * A fixed-size, record-based ring written by the kernel itself.  Every
 * record is a log_hdr_t followed by msg_len message bytes, padded to an
 * 8-byte boundary.  The ring never allocates and never blocks: when it is
 * full the oldest WHOLE record is evicted and the dropped counter grows.
 * A reader therefore never observes a half record.
 *
 * The ring is fed from two places:
 *   - console output, through the kmsg_emit()/kmsg_emit_char()
 *     compatibility wrappers (one INFO record per completed line), and
 *   - klog_emit()/klog_emit_panic() for structured kernel events.
 *
 * Readers copy records out as text with klog_read() (SYS_DMESG).  The
 * cursor is opaque to the ring: a NULL cursor starts at the oldest record,
 * otherwise only records with seq > *cursor are returned and *cursor is
 * advanced to the last record examined.
 *
 * The public userspace home of these records is libc/include/log.h; the
 * kernel includes the same header so the two can never drift.
 */

/*
 * Kernel ring capacity and per-record bound (L4): 64 KiB total, at most
 * 1 KiB of formatting buffer per record (the stored message itself is
 * capped at LOG_MSG_MAX by L13).
 */
#define KLOG_CAPACITY (64u * 1024u)
#define KLOG_FORMAT_MAX 1024u

/* Reset the ring.  Called once at boot from console_init(). */
void klog_init(void);

/*
 * Append one kernel record.  fmt supports the printf subset
 * %s %c %d %i %u %x %X %p %% with the l/ll/z length modifiers; the message
 * is truncated to LOG_MSG_MAX bytes and LOG_F_TRUNCATED is set when that
 * happens.  Never allocates and never blocks.
 */
void klog_emit(uint8_t severity, uint16_t event_id, int32_t error,
               const char *component, const char *fmt, ...);

/*
 * Bounded formatting into dst (cap bytes, always NUL terminated when
 * cap > 0) with the same subset as klog_emit().  Returns the intended
 * length, so a result >= cap means the text was cut.
 */
size_t klog_format(char *dst, size_t cap, const char *fmt, ...);
size_t klog_formatv(char *dst, size_t cap, const char *fmt, va_list ap);

/*
 * Panic-safe variant: tries the ring lock once.  On success the record is
 * stored; on failure the formatted line goes to the console and the ring
 * is left untouched.  Console capture is suspended from here on so the
 * panic path can never deadlock on the ring lock.
 */
void klog_emit_panic(uint8_t severity, uint16_t event_id, int32_t error,
                     const char *component, const char *fmt, ...);

/* Stop feeding the ring from console output (panic path). */
void klog_panic_enter(void);

/*
 * Format records newer than *cursor (or all records when cursor is NULL)
 * as text into out, up to cap bytes.  Returns the number of bytes written;
 * out is not NUL terminated (callers reserve room themselves).  A record
 * that does not fit is skipped but still advances the cursor, so a seq gap
 * stays observable to the reader (logd reports it as "records dropped").
 * *cursor is only updated when at least one record was examined.
 *
 * Line format: <mono_ns> <sev> <component>[<pid>.<gen>] event=<id>
 *              err=<error> <message>\n
 */
size_t klog_read(char *out, size_t cap, uint64_t *cursor);

/* Records evicted since klog_init() (LOG_STATS.dropped in L2+). */
uint64_t klog_dropped(void);

/*
 * Compatibility wrappers for the retired character ring: console output
 * is still captured as INFO records and the hardware path is untouched.
 */
void kmsg_emit(const char *s, uint8_t color);
void kmsg_emit_char(char c, uint8_t color);

#endif /* KERNEL_KLOG_H */
