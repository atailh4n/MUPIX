// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/proto.c
#include <log_proto.h>

#include <stdarg.h>
#include <string.h>

/*
 * Pure protocol helpers for the MUPIX logging ABI (plan 00, L2).
 *
 * No syscalls and no state: logd, the client library and the host test all
 * compile this file.  Wire layout lives in libc/include/log.h.
 */

const char *log_severity_name(uint8_t severity)
{
    switch (severity)
    {
    case LOG_SEV_TRACE:
        return "TRACE";
    case LOG_SEV_DEBUG:
        return "DEBUG";
    case LOG_SEV_INFO:
        return "INFO";
    case LOG_SEV_WARN:
        return "WARN";
    case LOG_SEV_ERROR:
        return "ERROR";
    case LOG_SEV_FATAL:
        return "FATAL";
    default:
        return "UNKNOWN";
    }
}

int log_severity_parse(const char *name)
{
    static const char *const names[] = {
        "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL",
    };

    if (!name || !name[0])
        return -1;
    if (name[0] >= '0' && name[0] <= '9' && name[1] == '\0')
    {
        const int level = name[0] - '0';
        return level <= LOG_SEV_MAX ? level : -1;
    }
    for (int i = 0; i <= LOG_SEV_MAX; i++)
    {
        const char *n = names[i];
        const char *s = name;
        while (*n && *s)
        {
            const char nc = (*n >= 'a' && *n <= 'z') ? (char)(*n - 32) : *n;
            const char sc = (*s >= 'a' && *s <= 'z') ? (char)(*s - 32) : *s;
            if (nc != sc)
                break;
            n++;
            s++;
        }
        if (*n == '\0' && *s == '\0')
            return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Canonical record text                                              */
/* ------------------------------------------------------------------ */

typedef struct log_text
{
    char *dst;
    size_t cap;
    size_t len; /* intended length, even past cap */
} log_text_t;

static void lt_putc(log_text_t *t, char c)
{
    if (t->cap && t->len + 1 < t->cap)
        t->dst[t->len] = c;
    t->len++;
}

static void lt_write(log_text_t *t, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        lt_putc(t, s[i]);
}

static void lt_str(log_text_t *t, const char *s)
{
    if (s)
        lt_write(t, s, strlen(s));
}

/*
 * Decimal without 64-bit division: i386 userland has no __udivdi3, so
 * subtract powers of ten instead (the same rule as the kernel formatter).
 */
static void lt_u64(log_text_t *t, uint64_t v)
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
    int started = 0;

    for (size_t i = 0; i < sizeof(pow10) / sizeof(pow10[0]); i++)
    {
        unsigned digit = 0;
        while (v >= pow10[i])
        {
            v -= pow10[i];
            digit++;
        }
        if (digit || started || pow10[i] == 1)
        {
            lt_putc(t, (char)('0' + digit));
            started = 1;
        }
    }
}

static void lt_i64(log_text_t *t, int64_t v)
{
    if (v < 0)
    {
        lt_putc(t, '-');
        lt_u64(t, (uint64_t)0 - (uint64_t)v);
    }
    else
    {
        lt_u64(t, (uint64_t)v);
    }
}

static void lt_hex(log_text_t *t, uint64_t v, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int started = 0;

    for (int shift = 60; shift >= 0; shift -= 4)
    {
        const unsigned d = (unsigned)((v >> shift) & 0xFu);
        if (d || started || shift == 0)
        {
            lt_putc(t, digits[d]);
            started = 1;
        }
    }
}

size_t log_vformat(char *dst, size_t cap, const char *fmt, va_list ap)
{
    log_text_t t = { dst, cap, 0 };

    if (!fmt)
        fmt = "";
    for (const char *p = fmt; *p; p++)
    {
        if (*p != '%')
        {
            lt_putc(&t, *p);
            continue;
        }

        p++;
        if (*p == '%')
        {
            lt_putc(&t, '%');
            continue;
        }

        int longs = 0;
        int is_size = 0;
        while (*p == 'l')
        {
            longs++;
            p++;
        }
        if (*p == 'z')
        {
            is_size = 1;
            p++;
        }

        switch (*p)
        {
        case 's':
        {
            const char *s = va_arg(ap, const char *);
            lt_str(&t, s ? s : "(null)");
            break;
        }
        case 'c':
            lt_putc(&t, (char)va_arg(ap, int));
            break;
        case 'd':
        case 'i':
        {
            int64_t v;
            if (is_size)
                v = (int64_t)va_arg(ap, size_t);
            else if (longs >= 2)
                v = (int64_t)va_arg(ap, long long);
            else if (longs == 1)
                v = (int64_t)va_arg(ap, long);
            else
                v = (int64_t)va_arg(ap, int);
            lt_i64(&t, v);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        {
            uint64_t v;
            if (is_size)
                v = (uint64_t)va_arg(ap, size_t);
            else if (longs >= 2)
                v = (uint64_t)va_arg(ap, unsigned long long);
            else if (longs == 1)
                v = (uint64_t)va_arg(ap, unsigned long);
            else
                v = (uint64_t)va_arg(ap, unsigned int);
            if (*p == 'u')
                lt_u64(&t, v);
            else
                lt_hex(&t, v, *p == 'X');
            break;
        }
        case 'p':
            lt_str(&t, "0x");
            lt_hex(&t, (uint64_t)(uintptr_t)va_arg(ap, void *), 0);
            break;
        case '\0':
            lt_putc(&t, '%');
            p--;
            break;
        default:
            /* Unknown conversion: keep it visible, never lose bytes. */
            lt_putc(&t, '%');
            for (int i = 0; i < longs; i++)
                lt_putc(&t, 'l');
            if (is_size)
                lt_putc(&t, 'z');
            lt_putc(&t, *p);
            break;
        }
    }

    if (cap)
        dst[t.len < cap ? t.len : cap - 1] = '\0';
    return t.len;
}

size_t log_format(char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = log_vformat(dst, cap, fmt, ap);
    va_end(ap);
    return len;
}

size_t log_record_format(const log_hdr_t *hdr, const char *msg, char *dst,
                         size_t cap)
{
    log_text_t t = { dst, cap, 0 };

    if (!hdr)
    {
        if (cap)
            dst[0] = '\0';
        return 0;
    }

    lt_u64(&t, hdr->mono_ns);
    lt_putc(&t, ' ');
    lt_str(&t, log_severity_name(hdr->severity));
    lt_putc(&t, ' ');

    const size_t comp = hdr->component_len > LOG_COMP_MAX ? LOG_COMP_MAX
                                                          : hdr->component_len;
    lt_write(&t, hdr->component, comp);
    lt_putc(&t, '[');
    lt_u64(&t, hdr->pid);
    lt_putc(&t, '.');
    lt_u64(&t, hdr->generation);
    lt_str(&t, "] event=");
    lt_u64(&t, hdr->event_id);
    lt_str(&t, " err=");
    lt_i64(&t, hdr->error);
    lt_putc(&t, ' ');

    const size_t msg_len = hdr->msg_len > LOG_MSG_MAX ? LOG_MSG_MAX
                                                      : hdr->msg_len;
    if (msg)
        lt_write(&t, msg, msg_len);
    lt_putc(&t, '\n');

    if (cap)
        dst[t.len < cap ? t.len : cap - 1] = '\0';
    return t.len;
}

const char *log_event_space_name(uint16_t event_id)
{
    switch (log_event_space(event_id))
    {
    case LOG_EVENT_SPACE_KERNEL:
        return "kernel";
    case LOG_EVENT_SPACE_AUTH:
        return "auth";
    case LOG_EVENT_SPACE_VFS:
        return "vfs";
    case LOG_EVENT_SPACE_DEVICE:
        return "device";
    case LOG_EVENT_SPACE_BOOT:
        return "boot";
    case LOG_EVENT_SPACE_NET:
        return "net";
    case LOG_EVENT_SPACE_BLOCK:
        return "block";
    default:
        return "unknown";
    }
}

const char *log_event_name(uint16_t event_id)
{
    switch (event_id)
    {
    case LOG_EVENT_NONE:
        return "none";
    case LOG_EVENT_KERNEL_PANIC:
        return "kernel.panic";
    case LOG_EVENT_KERNEL_FAULT:
        return "kernel.fault";
    case LOG_EVENT_KERNEL_BOOT:
        return "kernel.boot";
    case LOG_EVENT_KERNEL_CONSOLE:
        return "kernel.console";
    case LOG_EVENT_KERNEL_DROPPED:
        return "kernel.dropped";
    case LOG_EVENT_AUTH_DENIED:
        return "auth.denied";
    case LOG_EVENT_AUTH_LOGIN:
        return "auth.login";
    case LOG_EVENT_AUTH_LOGOUT:
        return "auth.logout";
    case LOG_EVENT_AUTH_CRED_CHANGE:
        return "auth.cred_change";
    case LOG_EVENT_VFS_ACCESS_ERROR:
        return "vfs.access_error";
    case LOG_EVENT_VFS_MOUNT:
        return "vfs.mount";
    case LOG_EVENT_VFS_UNMOUNT:
        return "vfs.unmount";
    case LOG_EVENT_VFS_CORRUPT:
        return "vfs.corrupt";
    case LOG_EVENT_DEV_CLAIM:
        return "device.claim";
    case LOG_EVENT_DEV_RELEASE:
        return "device.release";
    case LOG_EVENT_DEV_QUARANTINE:
        return "device.quarantine";
    case LOG_EVENT_DEV_FAULT:
        return "device.fault";
    case LOG_EVENT_BOOT_STAGE:
        return "boot.stage";
    case LOG_EVENT_SERVICE_START:
        return "service.start";
    case LOG_EVENT_SERVICE_EXIT:
        return "service.exit";
    case LOG_EVENT_SERVICE_CRASH:
        return "service.crash";
    case LOG_EVENT_SERVICE_RESTART:
        return "service.restart";
    case LOG_EVENT_NET_LINK:
        return "net.link";
    case LOG_EVENT_NET_ERROR:
        return "net.error";
    case LOG_EVENT_NET_PROTO:
        return "net.proto";
    case LOG_EVENT_BLOCK_IO_ERROR:
        return "block.io_error";
    case LOG_EVENT_BLOCK_MEDIA:
        return "block.media";
    default:
        return NULL;
    }
}

uint8_t log_component_copy(char dst[LOG_COMP_MAX], const char *src)
{
    size_t len = 0;

    if (!dst)
        return 0;
    if (src)
        while (len < LOG_COMP_MAX && src[len])
            len++;
    if (len)
        memcpy(dst, src, len);
    for (size_t i = len; i < LOG_COMP_MAX; i++)
        dst[i] = '\0';
    return (uint8_t)len;
}

void log_component_text(char out[LOG_COMP_MAX + 1], const char *component,
                        uint8_t len)
{
    size_t n = len;

    if (!out)
        return;
    if (n > LOG_COMP_MAX - 1)
        n = LOG_COMP_MAX - 1;
    if (component)
        memcpy(out, component, n);
    out[n] = '\0';
}

uint16_t log_message_copy(char *dst, size_t cap, const char *src,
                          int *truncated)
{
    const size_t max = cap < LOG_MSG_MAX ? cap : LOG_MSG_MAX;
    size_t len = src ? strlen(src) : 0;
    const size_t n = len < max ? len : max;

    if (truncated)
        *truncated = len > n;
    if (dst && n)
        memcpy(dst, src, n);
    return (uint16_t)n;
}

size_t log_write_init(log_write_req_t *req, size_t cap, uint8_t severity,
                      uint16_t event_id, int32_t error, const char *component,
                      const char *message)
{
    int truncated = 0;

    if (!req || cap < sizeof(*req) || !log_severity_valid(severity))
        return 0;

    memset(req, 0, sizeof(*req));
    req->size = (uint32_t)sizeof(*req);
    req->severity = severity;
    req->event_id = event_id;
    req->error = error;
    req->component_len = log_component_copy(req->component, component);
    req->msg_len = log_message_copy(req->msg, cap - sizeof(*req), message,
                                    &truncated);
    if (truncated)
        req->flags |= LOG_F_TRUNCATED;
    return sizeof(*req) + req->msg_len;
}

void log_filter_init(log_filter_t *filter)
{
    if (!filter)
        return;
    memset(filter, 0, sizeof(*filter));
    filter->min_severity = LOG_SEV_TRACE;
    filter->source = LOG_SRC_ALL;
}

int log_filter_valid(const log_filter_t *filter)
{
    if (!filter)
        return 0;
    if (filter->min_severity > LOG_SEV_MAX)
        return 0;
    if (filter->source & ~(uint8_t)LOG_SRC_ALL)
        return 0;
    if (filter->component_len > LOG_COMP_MAX)
        return 0;
    if (filter->since_ns && filter->until_ns &&
        filter->since_ns > filter->until_ns)
        return 0;
    return 1;
}

log_filter_check_t log_filter_check(const log_filter_t *filter,
                                    uint32_t caller_pid,
                                    uint32_t caller_generation,
                                    int has_cap_syslog)
{
    if (!log_filter_valid(filter))
        return LOG_FILTER_INVALID;
    if (has_cap_syslog)
        return LOG_FILTER_OK;

    /*
     * Kernel-origin records carry pid 0, which no caller can match, so a
     * kernel-only query can never leak one.  Deny it explicitly anyway:
     * asking for kernel records at all is a CAP_SYSLOG operation, and the
     * caller deserves EACCES instead of a silently empty reply.  A mixed
     * source mask stays allowed and is narrowed by the pid below.
     */
    if (filter->source == LOG_SRC_KERNEL)
        return LOG_FILTER_DENIED;

    const uint32_t pid = filter->pid ? filter->pid : caller_pid;
    if (pid != caller_pid)
        return LOG_FILTER_DENIED;
    if (filter->generation && filter->generation != caller_generation)
        return LOG_FILTER_DENIED;
    return LOG_FILTER_OK;
}

int log_filter_match(const log_filter_t *filter, const log_hdr_t *hdr)
{
    if (!filter || !hdr)
        return 0;
    if (hdr->severity < filter->min_severity || hdr->severity > LOG_SEV_MAX)
        return 0;
    if (filter->source && !(log_record_source(hdr) & filter->source))
        return 0;
    if (filter->pid && hdr->pid != filter->pid)
        return 0;
    if (filter->generation && hdr->generation != filter->generation)
        return 0;
    if (filter->event_id && hdr->event_id != filter->event_id)
        return 0;
    if (filter->since_ns && hdr->mono_ns < filter->since_ns)
        return 0;
    if (filter->until_ns && hdr->mono_ns > filter->until_ns)
        return 0;
    if (filter->component_len)
    {
        if (hdr->component_len < filter->component_len)
            return 0;
        if (memcmp(hdr->component, filter->component,
                   filter->component_len) != 0)
            return 0;
    }
    return 1;
}

void log_query_init(log_query_req_t *req, const log_filter_t *filter,
                    uint32_t index, uint32_t max_records, uint32_t max_bytes)
{
    if (!req)
        return;
    memset(req, 0, sizeof(*req));
    req->size = (uint32_t)sizeof(*req);
    req->index = index;
    req->max_records = max_records > LOG_QUERY_MAX_RECORDS
                           ? LOG_QUERY_MAX_RECORDS
                           : max_records;
    req->max_bytes =
        max_bytes > LOG_QUERY_MAX_BYTES ? LOG_QUERY_MAX_BYTES : max_bytes;
    if (filter)
        req->filter = *filter;
    else
        log_filter_init(&req->filter);
}

/* ------------------------------------------------------------------ */
/* Privacy redaction                                                  */
/* ------------------------------------------------------------------ */

static int log_char_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

static int log_ident_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static int log_key_equal(const char *key, size_t len, const char *name)
{
    size_t n = strlen(name);

    if (len != n)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (log_char_lower((unsigned char)key[i]) != name[i])
            return 0;
    return 1;
}

static int log_key_suffix(const char *key, size_t len, const char *suffix)
{
    const size_t n = strlen(suffix);

    if (len < n)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (log_char_lower((unsigned char)key[len - n + i]) != suffix[i])
            return 0;
    return 1;
}

static int log_key_is_secret(const char *key, size_t len)
{
    static const char *const exact[] = {
        "password", "passwd", "passphrase", "secret", "token", "key",
        "apikey",   "hash",   "phc",        "credential", "credentials",
        "authorization", "auth", "cookie",
    };
    static const char *const suffixes[] = {
        "_key", "_token", "_secret", "_password", "_passwd", "_hash", "_phc",
    };

    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
        if (log_key_equal(key, len, exact[i]))
            return 1;
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++)
        if (log_key_suffix(key, len, suffixes[i]))
            return 1;
    return 0;
}

static int log_key_masks_line(const char *key, size_t len)
{
    return log_key_equal(key, len, "authorization") ||
           log_key_equal(key, len, "proxy-authorization") ||
           log_key_equal(key, len, "cookie") ||
           log_key_equal(key, len, "set-cookie");
}

static int log_value_end(int c)
{
    return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == ',' || c == ';' || c == '&' || c == '"' || c == '\'' ||
           c == '}' || c == ']';
}

static int log_starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

/* A crypt/PHC hash is recognizable by its leading "$<scheme>$". */
static int log_looks_like_hash(const char *s)
{
    static const char *const prefixes[] = {
        "$argon2", "$2a$", "$2b$", "$2x$", "$2y$", "$6$",
        "$5$",     "$1$",  "$y$",  "$pbkdf2",
    };

    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
        if (log_starts_with(s, prefixes[i]))
            return 1;
    return 0;
}

static void log_put_lit(char *dst, size_t cap, size_t *out, const char *lit)
{
    while (*lit && *out + 1 < cap)
        dst[(*out)++] = *lit++;
}

size_t log_redact(char *dst, size_t cap, const char *src)
{
    size_t out = 0;
    size_t i = 0;

    if (!dst || cap == 0)
        return 0;
    if (!src)
        src = "";

    while (src[i] && out + 1 < cap)
    {
        /* Hash material: "$argon2id$v=19$..." or "$6$salt$hash". */
        if (src[i] == '$' && log_looks_like_hash(src + i))
        {
            log_put_lit(dst, cap, &out, LOG_REDACTED);
            while (src[i] && src[i] != ' ' && src[i] != '\t' && src[i] != '\n')
                i++;
            continue;
        }

        /* "key=value", "key: value" or "\"key\": \"value\"". */
        if (log_ident_char((unsigned char)src[i]) &&
            (i == 0 || !log_ident_char((unsigned char)src[i - 1])))
        {
            size_t k = i;
            while (log_ident_char((unsigned char)src[k]))
                k++;
            size_t j = k;
            while (src[j] == ' ' || src[j] == '\t')
                j++;
            if (src[j] == '"' || src[j] == '\'')
            {
                j++;
                while (src[j] == ' ' || src[j] == '\t')
                    j++;
            }
            if ((src[j] == '=' || src[j] == ':') &&
                log_key_is_secret(src + i, k - i))
            {
                /* Headers carry a whole credential line: mask to the EOL. */
                const int mask_line = log_key_masks_line(src + i, k - i);

                /* Keep the key and separator, mask the value. */
                while (i <= j && out + 1 < cap)
                    dst[out++] = src[i++];
                while ((src[i] == ' ' || src[i] == '\t') && out + 1 < cap)
                    dst[out++] = src[i++];

                char quote = 0;
                if (src[i] == '"' || src[i] == '\'')
                {
                    quote = src[i];
                    if (out + 1 < cap)
                        dst[out++] = src[i];
                    i++;
                }
                log_put_lit(dst, cap, &out, LOG_REDACTED);
                while (src[i])
                {
                    if (quote)
                    {
                        if (src[i] == quote)
                        {
                            if (out + 1 < cap)
                                dst[out++] = src[i];
                            i++;
                            break;
                        }
                    }
                    else if (mask_line ? src[i] == '\n'
                                       : log_value_end((unsigned char)src[i]))
                        break;
                    i++;
                }
                continue;
            }
        }

        dst[out++] = src[i++];
    }
    dst[out] = '\0';
    return out;
}
