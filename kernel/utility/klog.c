// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/klog.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/spinlock.h>

#include <kernel/console.h>
#include <kernel/sched.h>
#include <kernel/time.h>

/*
 * Record-based kernel log ring (plan 00 L1/L4).
 *
 * Storage is a circular byte buffer.  A record may wrap around the end of
 * the buffer, but it is always written and read as one record: the reader
 * walks records by their full aligned size, and eviction always removes a
 * whole oldest record.  All ring state is protected by klog_lock; console
 * capture is additionally serialized by the console lock above it, giving
 * the fixed order console_lock -> klog_lock.
 */

/* Ring storage and bookkeeping. */
static uint8_t klog_ring[KLOG_CAPACITY];
static size_t klog_head;   /* next byte to write */
static size_t klog_tail;   /* oldest record */
static size_t klog_used;   /* bytes of complete records stored */
static uint64_t klog_next_seq = 1;
static uint64_t klog_dropped_count;
static spinlock_t klog_lock;

/*
 * Console line assembly: console_putc() feeds characters here and a
 * completed line becomes one INFO record.  A line longer than the message
 * limit is split into consecutive records.
 */
static char klog_line[LOG_MSG_MAX];
static size_t klog_line_len;

/*
 * Set by the panic path.  Console capture stops touching the ring so a
 * panic print can never deadlock on a ring lock another CPU holds.
 */
static volatile int klog_panic_mode;

#define KLOG_TEXT_MAX 768u

static void klog_ring_write(size_t off, const void *src, size_t n)
{
    const uint8_t *p = (const uint8_t *)src;
    const size_t first = KLOG_CAPACITY - off < n ? KLOG_CAPACITY - off : n;

    memcpy(klog_ring + off, p, first);
    if (n > first)
        memcpy(klog_ring, p + first, n - first);
}

static void klog_ring_read(size_t off, void *dst, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const size_t first = KLOG_CAPACITY - off < n ? KLOG_CAPACITY - off : n;

    memcpy(d, klog_ring + off, first);
    if (n > first)
        memcpy(d + first, klog_ring, n - first);
}

void klog_init(void)
{
    uint32_t flags;

    spin_lock_irqsave(&klog_lock, &flags);
    klog_head = 0;
    klog_tail = 0;
    klog_used = 0;
    klog_next_seq = 1;
    klog_dropped_count = 0;
    klog_line_len = 0;
    klog_panic_mode = 0;
    memset(klog_ring, 0, sizeof(klog_ring));
    spin_unlock_irqrestore(&klog_lock, flags);
}

/* Caller holds klog_lock. */
static void klog_evict_oldest(void)
{
    log_hdr_t hdr;
    size_t total;

    klog_ring_read(klog_tail, &hdr, sizeof(hdr));
    total = log_record_size(hdr.msg_len);
    if (total > klog_used)
        total = klog_used; /* defensive: never underflow the bookkeeping */

    klog_tail = (klog_tail + total) % KLOG_CAPACITY;
    klog_used -= total;
    klog_dropped_count++;
}

/* Caller holds klog_lock. */
static void klog_write_record(const log_hdr_t *hdr, const char *msg)
{
    const size_t total = log_record_size(hdr->msg_len);
    const size_t msg_off = (klog_head + sizeof(*hdr)) % KLOG_CAPACITY;
    const size_t pad = total - sizeof(*hdr) - hdr->msg_len;

    while (klog_used + total > KLOG_CAPACITY && klog_used > 0)
        klog_evict_oldest();

    klog_ring_write(klog_head, hdr, sizeof(*hdr));
    klog_ring_write(msg_off, msg, hdr->msg_len);
    for (size_t i = 0; i < pad; i++)
    {
        const size_t off = (msg_off + hdr->msg_len + i) % KLOG_CAPACITY;
        klog_ring[off] = 0;
    }

    klog_head = (klog_head + total) % KLOG_CAPACITY;
    klog_used += total;
}

/* Caller holds klog_lock. */
static void klog_commit(uint8_t severity, uint16_t event_id, int32_t error,
                        const char *component, const char *msg,
                        size_t msg_len, uint16_t flags)
{
    log_hdr_t hdr;
    size_t component_len = 0;

    if (msg_len > LOG_MSG_MAX)
    {
        msg_len = LOG_MSG_MAX;
        flags |= LOG_F_TRUNCATED;
    }
    if (component)
    {
        while (component_len < LOG_COMP_MAX && component[component_len])
            component_len++;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.seq = klog_next_seq++;
    /*
     * Sub-tick interpolation needs rdtime, which riscv64 has not probed
     * yet when the first console lines are logged.  Scheduler ticks are a
     * safe monotonic base on every arch; once timekeeping is initialized
     * the precise clock takes over (it is never behind the tick value).
     */
    hdr.mono_ns = sched_get_ticks() * (uint64_t)MUPIX_TICK_NS;
    if (time_monotonic_ready())
        hdr.mono_ns = time_monotonic_ns();
    /*
     * Kernel records have no owning process: pid/generation stay 0.  The
     * per-record peer cred (and the CAP_SYSLOG gate) arrives with Auth-A
     * (task 01); klog must stay usable before the scheduler and per-CPU
     * state exist on riscv64.
     */
    hdr.error = error;
    hdr.event_id = event_id;
    hdr.severity = severity;
    hdr.component_len = (uint8_t)component_len;
    if (component_len)
        memcpy(hdr.component, component, component_len);
    hdr.msg_len = (uint16_t)msg_len;
    hdr.flags = flags;

    klog_write_record(&hdr, msg);
}

/* ------------------------------------------------------------------ */
/* Minimal bounded formatter (no kmalloc, no 64-bit division)          */
/* ------------------------------------------------------------------ */

typedef struct
{
    char *dst;
    size_t cap;
    size_t len; /* total intended length, even past cap */
} ktext_t;

static void ktext_putc(ktext_t *t, char c)
{
    if (t->cap && t->len + 1 < t->cap)
        t->dst[t->len] = c;
    t->len++;
}

static void ktext_write(ktext_t *t, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        ktext_putc(t, s[i]);
}

static void ktext_str(ktext_t *t, const char *s)
{
    if (!s)
        s = "(null)";
    ktext_write(t, s, strlen(s));
}

/*
 * Decimal without 64-bit division: subtract powers of ten.  This matters
 * on i386, where uint64_t / 10 would pull in a compiler-rt helper.
 */
static void ktext_u64(ktext_t *t, uint64_t v)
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
            ktext_putc(t, (char)('0' + digit));
            started = 1;
        }
    }
}

static void ktext_i64(ktext_t *t, int64_t v)
{
    uint64_t mag;

    if (v < 0)
    {
        ktext_putc(t, '-');
        mag = (uint64_t)0 - (uint64_t)v;
    }
    else
    {
        mag = (uint64_t)v;
    }
    ktext_u64(t, mag);
}

static void ktext_u64_hex(ktext_t *t, uint64_t v, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int started = 0;

    for (int shift = 60; shift >= 0; shift -= 4)
    {
        const unsigned d = (unsigned)((v >> shift) & 0xFu);
        if (d || started || shift == 0)
        {
            ktext_putc(t, digits[d]);
            started = 1;
        }
    }
}

static size_t klog_vformat(char *dst, size_t cap, const char *fmt, va_list ap)
{
    ktext_t t = { dst, cap, 0 };

    for (const char *p = fmt; p && *p; p++)
    {
        if (*p != '%')
        {
            ktext_putc(&t, *p);
            continue;
        }

        p++;
        if (*p == '%')
        {
            ktext_putc(&t, '%');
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
            ktext_str(&t, va_arg(ap, const char *));
            break;
        case 'c':
            ktext_putc(&t, (char)va_arg(ap, int));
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
            ktext_i64(&t, v);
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
                ktext_u64(&t, v);
            else
                ktext_u64_hex(&t, v, *p == 'X');
            break;
        }
        case 'p':
            ktext_str(&t, "0x");
            ktext_u64_hex(&t, (uint64_t)(uintptr_t)va_arg(ap, void *), 0);
            break;
        case '\0':
            ktext_putc(&t, '%');
            p--;
            break;
        default:
            /* Unknown conversion: keep it visible, never lose bytes. */
            ktext_putc(&t, '%');
            for (int i = 0; i < longs; i++)
                ktext_putc(&t, 'l');
            if (is_size)
                ktext_putc(&t, 'z');
            ktext_putc(&t, *p);
            break;
        }
    }

    if (cap)
        dst[t.len < cap ? t.len : cap - 1] = '\0';
    return t.len;
}

/* Format one record as text into @t (bounded by its cap). */
static void klog_format_record(const log_hdr_t *hdr, size_t msg_off,
                               ktext_t *t)
{
    static const char *const severity_names[] = {
        "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL",
    };
    char msg[LOG_MSG_MAX];
    size_t msg_len = hdr->msg_len;
    size_t component_len = hdr->component_len;

    if (component_len > LOG_COMP_MAX)
        component_len = LOG_COMP_MAX;
    if (msg_len > LOG_MSG_MAX)
        msg_len = LOG_MSG_MAX;

    ktext_u64(t, hdr->mono_ns);
    ktext_putc(t, ' ');
    ktext_str(t, hdr->severity < 6 ? severity_names[hdr->severity]
                                   : "UNKNOWN");
    ktext_putc(t, ' ');

    for (size_t i = 0; i < component_len && hdr->component[i]; i++)
        ktext_putc(t, hdr->component[i]);

    ktext_putc(t, '[');
    ktext_u64(t, hdr->pid);
    ktext_putc(t, '.');
    ktext_u64(t, hdr->generation);
    ktext_str(t, "] event=");
    ktext_u64(t, hdr->event_id);
    ktext_str(t, " err=");
    ktext_i64(t, hdr->error);
    ktext_putc(t, ' ');

    if (msg_len)
    {
        klog_ring_read(msg_off, msg, msg_len);
        ktext_write(t, msg, msg_len);
    }
    ktext_putc(t, '\n');
}

/* ------------------------------------------------------------------ */
/* Emit paths                                                          */
/* ------------------------------------------------------------------ */

void klog_emit(uint8_t severity, uint16_t event_id, int32_t error,
               const char *component, const char *fmt, ...)
{
    char buf[KLOG_FORMAT_MAX];
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = klog_vformat(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    uint32_t flags;
    spin_lock_irqsave(&klog_lock, &flags);
    klog_commit(severity, event_id, error, component, buf,
                len > LOG_MSG_MAX ? LOG_MSG_MAX : len,
                len > LOG_MSG_MAX ? LOG_F_TRUNCATED : 0);
    spin_unlock_irqrestore(&klog_lock, flags);
}

size_t klog_formatv(char *dst, size_t cap, const char *fmt, va_list ap)
{
    return klog_vformat(dst, cap, fmt, ap);
}

size_t klog_format(char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = klog_vformat(dst, cap, fmt, ap);
    va_end(ap);
    return len;
}

void klog_panic_enter(void)
{
    klog_panic_mode = 1;
}

void klog_emit_panic(uint8_t severity, uint16_t event_id, int32_t error,
                     const char *component, const char *fmt, ...)
{
    char buf[KLOG_FORMAT_MAX];
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = klog_vformat(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    klog_panic_enter();

    if (spin_trylock(&klog_lock))
    {
        /* spin_trylock() does not record the lock for lockdep; pair it
         * with spin_unlock() below by recording the acquisition here. */
        lockdep_acquire(&klog_lock);
        klog_commit(severity, event_id, error, component, buf,
                    len > LOG_MSG_MAX ? LOG_MSG_MAX : len,
                    len > LOG_MSG_MAX ? LOG_F_TRUNCATED : 0);
        spin_unlock(&klog_lock);
        return;
    }

    /*
     * Another CPU owns the ring (possibly a wedged one).  The console is
     * the only output we can still trust: capture is suspended, so the
     * console path below never touches klog_lock.
     */
    console_puts(buf);
}

void kmsg_emit(const char *s, uint8_t color)
{
    uint32_t flags;
    size_t len;

    (void)color;
    if (!s || klog_panic_mode)
        return;

    len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r'))
        len--;

    spin_lock_irqsave(&klog_lock, &flags);
    klog_commit(LOG_SEV_INFO, 0, 0, "console", s, len,
                len > LOG_MSG_MAX ? LOG_F_TRUNCATED : 0);
    spin_unlock_irqrestore(&klog_lock, flags);
}

void kmsg_emit_char(char c, uint8_t color)
{
    uint32_t flags;

    (void)color;
    if (klog_panic_mode)
        return;

    spin_lock_irqsave(&klog_lock, &flags);
    if (c == '\n')
    {
        if (klog_line_len)
            klog_commit(LOG_SEV_INFO, 0, 0, "console", klog_line,
                        klog_line_len, 0);
        klog_line_len = 0;
    }
    else if (c != '\r')
    {
        if (klog_line_len == sizeof(klog_line))
        {
            klog_commit(LOG_SEV_INFO, 0, 0, "console", klog_line,
                        klog_line_len, 0);
            klog_line_len = 0;
        }
        klog_line[klog_line_len++] = c;
    }
    spin_unlock_irqrestore(&klog_lock, flags);
}

/* ------------------------------------------------------------------ */
/* Cursor-based reader                                                 */
/* ------------------------------------------------------------------ */

size_t klog_read(char *out, size_t cap, uint64_t *cursor)
{
    const int filtered = cursor != NULL;
    uint64_t cur = filtered ? *cursor : 0;
    uint64_t last_seq = 0;
    int examined = 0;
    size_t written = 0;
    size_t off, left;
    uint32_t flags;

    if (!out || cap == 0)
        return 0;

    spin_lock_irqsave(&klog_lock, &flags);
    off = klog_tail;
    left = klog_used;

    while (left >= sizeof(log_hdr_t))
    {
        log_hdr_t hdr;
        size_t total;

        klog_ring_read(off, &hdr, sizeof(hdr));
        total = log_record_size(hdr.msg_len);
        if (total > left)
            break; /* defensive: never walk past the stored records */

        if (!filtered || hdr.seq > cur)
        {
            char text[KLOG_TEXT_MAX];
            ktext_t t = { text, sizeof(text), 0 };

            klog_format_record(&hdr, (off + sizeof(hdr)) % KLOG_CAPACITY,
                               &t);
            if (t.len <= cap - written)
            {
                memcpy(out + written, text, t.len);
                written += t.len;
            }
            last_seq = hdr.seq;
            examined = 1;
        }

        off = (off + total) % KLOG_CAPACITY;
        left -= total;
    }

    if (examined && cursor)
        *cursor = last_seq;

    spin_unlock_irqrestore(&klog_lock, flags);
    return written;
}

uint64_t klog_dropped(void)
{
    uint32_t flags;
    uint64_t dropped;

    spin_lock_irqsave(&klog_lock, &flags);
    dropped = klog_dropped_count;
    spin_unlock_irqrestore(&klog_lock, flags);
    return dropped;
}
