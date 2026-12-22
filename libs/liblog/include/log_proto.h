// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/include/log_proto.h
#ifndef _MUPIX_LOG_PROTO_H
#define _MUPIX_LOG_PROTO_H

#include <log.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/*
 * liblog - pure protocol helpers (plan 00, L2).
 *
 * Everything here is stateless and free of syscalls, so the same code runs
 * in logd, in the client library and in the host test.  The public wire
 * definitions live in libc/include/log.h; the IPC client lives in
 * log_client.h.
 */

/* Severity name ("TRACE".."FATAL") or "UNKNOWN". Never NULL. */
const char *log_severity_name(uint8_t severity);

/* Parse a severity name ("TRACE".."FATAL", case-insensitive) or a decimal
 * level 0..5.  Returns -1 when unknown. */
int log_severity_parse(const char *name);

/*
 * Format one record as the canonical text line shared by SYS_DMESG, the
 * log file and the reader tools:
 *   <mono_ns> <sev> <component>[<pid>.<gen>] event=<id> err=<err> <msg>
 * @msg carries hdr->msg_len bytes.  dst is NUL terminated and returns the
 * intended length (snprintf-style), so len >= cap means it was cut.
 */
size_t log_record_format(const log_hdr_t *hdr, const char *msg, char *dst,
                         size_t cap);

/* Event-space name ("kernel", "auth", "vfs", ...) or "unknown". */
const char *log_event_space_name(uint16_t event_id);

/*
 * Exact event name, or NULL when the ID is not in the table.  The table in
 * libc/include/log.h is the only list; this just names it.
 */
const char *log_event_name(uint16_t event_id);

/*
 * Copy a component name into its 16-byte wire field: at most LOG_COMP_MAX
 * bytes, the rest zero-filled (the field is NOT NUL terminated when the
 * name is 16 bytes long).  Returns the valid length.
 */
uint8_t log_component_copy(char dst[LOG_COMP_MAX], const char *src);

/*
 * Display helper: render len valid component bytes into a NUL-terminated
 * string, clipping to LOG_COMP_MAX - 1 characters.
 */
void log_component_text(char out[LOG_COMP_MAX + 1], const char *component,
                        uint8_t len);

/*
 * Copy a message into dst (cap bytes, never more than LOG_MSG_MAX) and
 * report truncation.  The message is not NUL terminated; the caller owns
 * the terminator if it wants one.
 */
uint16_t log_message_copy(char *dst, size_t cap, const char *src,
                          int *truncated);

/*
 * Fill a LOG_WRITE payload at req (cap bytes available).  Component and
 * message are clipped to their wire limits and LOG_F_TRUNCATED is set when
 * the message did not fit.  Returns the payload length (header + message)
 * or 0 on an invalid argument.
 */
size_t log_write_init(log_write_req_t *req, size_t cap, uint8_t severity,
                      uint16_t event_id, int32_t error, const char *component,
                      const char *message);

/* Filter defaults: min_severity TRACE, source LOG_SRC_ALL, no bounds. */
void log_filter_init(log_filter_t *filter);

/* 1 when the filter fields are in range (component_len, source, bounds). */
int log_filter_valid(const log_filter_t *filter);

/*
 * Bounded formatter for log messages: the printf subset
 * %s %c %d %i %u %x %X %p %% with the l/ll/z length modifiers.  dst is
 * always NUL terminated when cap > 0; returns the intended length, so a
 * result >= cap means the text was cut (callers set LOG_F_TRUNCATED).
 * Never allocates, so it is safe in the kernel and in userland.
 */
size_t log_vformat(char *dst, size_t cap, const char *fmt, va_list ap);
size_t log_format(char *dst, size_t cap, const char *fmt, ...);

/*
 * Authority check for a query (L9).  Without CAP_SYSLOG the filter may
 * only target the caller: pid 0 means the caller's pid, a non-zero
 * generation must equal the caller's, and a kernel-only source mask
 * (LOG_SRC_KERNEL) is refused because kernel records are privileged.
 * With CAP_SYSLOG any filter is allowed.  The server maps DENIED to
 * -EACCES and INVALID to -EINVAL.
 */
typedef enum log_filter_check
{
    LOG_FILTER_OK = 0,
    LOG_FILTER_INVALID,
    LOG_FILTER_DENIED
} log_filter_check_t;

log_filter_check_t log_filter_check(const log_filter_t *filter,
                                    uint32_t caller_pid,
                                    uint32_t caller_generation,
                                    int has_cap_syslog);

/*
 * 1 when a record passes the filter, 0 otherwise.  pid/generation 0 in the
 * filter mean "any"; the authority check above maps the caller's defaults.
 */
int log_filter_match(const log_filter_t *filter, const log_hdr_t *hdr);

/*
 * Fill a LOG_QUERY request.  max_records/max_bytes are clamped to the
 * protocol limits; a NULL filter means the defaults.
 */
void log_query_init(log_query_req_t *req, const log_filter_t *filter,
                    uint32_t index, uint32_t max_records, uint32_t max_bytes);

/* Replacement text for a redacted value. */
#define LOG_REDACTED "[REDACTED]"

/*
 * Privacy helper (L13): copy src into dst (NUL terminated, cap bytes)
 * while masking the values of secret-shaped "key=value" pairs and
 * PHC/crypt hash strings.  It is defense in depth, not a licence to pass
 * secrets: file contents and free-form secrets cannot be recognized.
 * Returns the written length (excluding the NUL).
 */
size_t log_redact(char *dst, size_t cap, const char *src);

#endif /* _MUPIX_LOG_PROTO_H */
