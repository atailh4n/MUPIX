// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libtty/ldisc.c - the line discipline (plan 00 T2, T4-T5).
 *
 * Input path:
 *
 *   raw byte -> iflag (CR/NL translation, ISTRIP) -> IXON flow control
 *            -> ISIG characters -> canonical edit buffer or raw queue
 *            -> ECHO output -> read queue consumed by tty_read()
 *
 * The discipline never blocks.  tty_input() processes bytes as they
 * arrive and tty_read() consumes the result; raw-mode VMIN/VTIME is
 * expressed as "enough bytes now", "the VTIME window expired" (with the
 * clock installed by the caller) or -EAGAIN so the service can poll and
 * retry.  ISIG characters are handed to the tty_signal() hook; sending the
 * actual signal to the foreground group is S3's job.
 *
 * Overflow policy (T5): the read queue drops its oldest bytes and counts
 * them in inq_overflow.  Completed canonical lines are dropped whole so a
 * line is never truncated by the queue, and a full canonical edit buffer
 * drops the incoming byte (it is still counted).
 */
#include <errno.h>
#include <signal.h>
#include <string.h>

#include "internal.h"

/* Timeout unit for VTIME: 100 ms. */
#define LDISC_TICK_NS 100000000ull

/* IXOFF watermarks, in bytes of pending input. */
#define LDISC_IXOFF_HIGH (TTY_INQ_SIZE * 3 / 4)
#define LDISC_IXOFF_LOW  (TTY_INQ_SIZE / 4)

/* ------------------------------------------------------------------ */
/* Queues                                                              */

/* Append one byte to the read queue, dropping the oldest byte when full. */
static void inq_push(tty_t *t, unsigned char c)
{
    if (t->inq_len == TTY_INQ_SIZE)
    {
        t->inq_head = (t->inq_head + 1) % TTY_INQ_SIZE;
        t->inq_len--;
        t->inq_overflow++;
    }
    t->inq[(t->inq_head + t->inq_len) % TTY_INQ_SIZE] = c;
    t->inq_len++;
}

static int inq_pop(tty_t *t, unsigned char *c)
{
    if (!t->inq_len)
        return -EAGAIN;
    *c = t->inq[t->inq_head];
    t->inq_head = (t->inq_head + 1) % TTY_INQ_SIZE;
    t->inq_len--;
    return 0;
}

/* Discard @n bytes from the front of the read queue. */
static void inq_drop_front(tty_t *t, size_t n)
{
    if (n > t->inq_len)
        n = t->inq_len;
    t->inq_head = (t->inq_head + n) % TTY_INQ_SIZE;
    t->inq_len -= n;
}

static void line_pop_head(tty_t *t)
{
    t->line_len[t->line_head] = 0;
    t->line_flags[t->line_head] = 0;
    t->line_head = (t->line_head + 1) % TTY_LINE_SLOTS;
    t->line_count--;
}

/* Drop the oldest completed line, bytes and record together. */
static void line_drop_head(tty_t *t)
{
    size_t len = t->line_len[t->line_head];

    inq_drop_front(t, len);
    t->inq_overflow += len;
    line_pop_head(t);
}

/* Queue one completed line (or a zero-length EOF record). */
static void line_push(tty_t *t, const unsigned char *data, size_t len, int eof)
{
    unsigned slot;
    size_t   i;

    if (len > TTY_INQ_SIZE)
        len = TTY_INQ_SIZE;
    if (!len && !eof)
        return;

    /* Keep whole lines: make room by dropping the oldest line first. */
    while (t->inq_len + len > TTY_INQ_SIZE)
    {
        if (t->line_count)
            line_drop_head(t);
        else if (t->inq_len)
        {
            inq_drop_front(t, 1);
            t->inq_overflow++;
        }
        else
            break;
    }

    if (t->line_count == TTY_LINE_SLOTS)
        line_drop_head(t);

    for (i = 0; i < len; i++)
        inq_push(t, data[i]);

    slot = (t->line_head + t->line_count) % TTY_LINE_SLOTS;
    t->line_len[slot] = len;
    t->line_flags[slot] = eof ? TTY_LINE_EOF : 0;
    t->line_count++;
}

/*
 * ICANON changed without TCSAFLUSH.  POSIX does not discard unread input for
 * TCSANOW/TCSADRAIN, so keep the byte queue (completed lines already live in
 * it) and only drop the canonical bookkeeping and the half-edited line.
 * Without this, type-ahead sent while a foreground job owned the terminal is
 * lost when the shell restores raw mode.
 */
void tty_ldisc_mode_change(tty_t *t)
{
    t->line_head = 0;
    t->line_count = 0;
    memset(t->line_len, 0, sizeof t->line_len);
    memset(t->line_flags, 0, sizeof t->line_flags);
    t->canon_len = 0;
    t->lnext = 0;
    t->timer_active = 0;
    tty_key_flush(t);
}

/* Drop every pending input byte and the canonical state. */
void tty_ldisc_flush(tty_t *t)
{
    t->inq_head = 0;
    t->inq_len = 0;
    t->line_head = 0;
    t->line_count = 0;
    memset(t->line_len, 0, sizeof t->line_len);
    memset(t->line_flags, 0, sizeof t->line_flags);
    t->canon_len = 0;
    t->lnext = 0;
    t->timer_active = 0;
    tty_key_flush(t);
}

/* ------------------------------------------------------------------ */
/* Echo                                                                */

static void echo_bytes(tty_t *t, const void *buf, size_t n)
{
    if (n)
        tty_write(t, buf, n);
}

static int echo_control(unsigned char c)
{
    return (c < 0x20 && c != '\t' && c != '\n') || c == 0x7f;
}

/* Echo one accepted character, honoring ECHO and ECHOCTL. */
static void echo_char(tty_t *t, unsigned char c)
{
    char b[2];

    if (!(t->tio.c_lflag & ECHO))
        return;
    if ((t->tio.c_lflag & ECHOCTL) && echo_control(c))
    {
        b[0] = '^';
        b[1] = c == 0x7f ? '?' : (char)(c + 0x40);
        echo_bytes(t, b, 2);
        return;
    }
    echo_bytes(t, &c, 1);
}

/* Erase one echoed character from the screen (ECHOE). */
static void echo_erase(tty_t *t, unsigned char c)
{
    if (!(t->tio.c_lflag & ECHO) || !(t->tio.c_lflag & ECHOE))
        return;
    if ((t->tio.c_lflag & ECHOCTL) && echo_control(c))
        echo_bytes(t, "\b \b\b \b", 6); /* "^X" is two columns */
    else
        echo_bytes(t, "\b \b", 3);
}

/* Echo NL: always with ECHO, and with ECHONL even when ECHO is off. */
static void echo_newline(tty_t *t)
{
    if (t->tio.c_lflag & (ECHO | ECHONL))
        echo_bytes(t, "\n", 1);
}

/* ------------------------------------------------------------------ */
/* Canonical mode                                                      */

static void canon_put(tty_t *t, unsigned char c)
{
    if (t->canon_len == MAX_CANON)
    {
        /* Full edit line: drop the new byte, keep the line intact. */
        t->inq_overflow++;
        return;
    }
    t->canon[t->canon_len++] = c;
}

static void canon_commit(tty_t *t)
{
    line_push(t, t->canon, t->canon_len, 0);
    t->canon_len = 0;
}

static void canon_erase_one(tty_t *t)
{
    unsigned char gone;

    if (!t->canon_len)
        return;
    gone = t->canon[--t->canon_len];
    echo_erase(t, gone);
}

/* Process one byte in canonical mode. */
static void canon_byte(tty_t *t, unsigned char c)
{
    struct termios *tio = &t->tio;
    size_t          i;

    /* A pending VLNEXT makes the next byte literal. */
    if (t->lnext)
    {
        t->lnext = 0;
        canon_put(t, c);
        echo_char(t, c);
        return;
    }

    if ((tio->c_lflag & IEXTEN) && c && c == tio->c_cc[VLNEXT])
    {
        t->lnext = 1;
        echo_char(t, c);
        return;
    }

    /* Line delimiters: NL, VEOL and VEOL2. */
    if (c == '\n' || (tio->c_cc[VEOL] && c == tio->c_cc[VEOL]) ||
        (tio->c_cc[VEOL2] && c == tio->c_cc[VEOL2]))
    {
        canon_put(t, c);
        canon_commit(t);
        if (c == '\n')
            echo_newline(t);
        else
            echo_char(t, c);
        return;
    }

    if (c && c == tio->c_cc[VEOF])
    {
        if (t->canon_len == 0)
            line_push(t, NULL, 0, 1); /* empty line: read returns 0 */
        else
            canon_commit(t);
        return;
    }

    if (c && c == tio->c_cc[VERASE])
    {
        canon_erase_one(t);
        return;
    }

    if (c && c == tio->c_cc[VKILL])
    {
        if ((tio->c_lflag & ECHOKE) && (tio->c_lflag & ECHOE))
        {
            while (t->canon_len)
                canon_erase_one(t);
        }
        else
        {
            if ((tio->c_lflag & ECHO) && (tio->c_lflag & ECHOK))
                echo_bytes(t, "\n", 1);
            t->canon_len = 0;
        }
        return;
    }

    if ((tio->c_lflag & IEXTEN) && c && c == tio->c_cc[VWERASE])
    {
        i = t->canon_len;
        while (i > 0 && (t->canon[i - 1] == ' ' || t->canon[i - 1] == '\t'))
            i--;
        while (i > 0 && t->canon[i - 1] != ' ' && t->canon[i - 1] != '\t')
            i--;
        while (t->canon_len > i)
            canon_erase_one(t);
        return;
    }

    if ((tio->c_lflag & IEXTEN) && c && c == tio->c_cc[VREPRINT])
    {
        if (tio->c_lflag & ECHO)
        {
            echo_bytes(t, "\n", 1);
            for (i = 0; i < t->canon_len; i++)
                echo_char(t, t->canon[i]);
        }
        return;
    }

    canon_put(t, c);
    echo_char(t, c);
}

/* ------------------------------------------------------------------ */
/* Raw mode                                                            */

static int raw_copy(tty_t *t, unsigned char *buf, size_t n)
{
    size_t take = t->inq_len < n ? t->inq_len : n;
    size_t i;

    for (i = 0; i < take; i++)
        inq_pop(t, &buf[i]);
    return (int)take;
}

static uint64_t ldisc_now(tty_t *t)
{
    return t->clock ? t->clock(t->clock_ctx) : 0;
}

/* Process one byte in raw mode. */
static void raw_byte(tty_t *t, unsigned char c)
{
    inq_push(t, c);
    if (t->timer_active)
        t->timer_ns = ldisc_now(t); /* restart the inter-byte timer */
    if (c == '\n')
        echo_newline(t);
    else
        echo_char(t, c);
}

/* Raw-mode read: VMIN/VTIME (T4), or O_NONBLOCK-like zero wait. */
static int raw_read(tty_t *t, unsigned char *buf, size_t n)
{
    struct termios *tio = &t->tio;
    size_t          vmin = tio->c_cc[VMIN];
    size_t          vtime = tio->c_cc[VTIME];
    size_t          avail = t->inq_len;
    size_t          need = vmin < n ? vmin : n;
    uint64_t        now;
    uint64_t        span;

    if (t->nonblock)
        return avail ? raw_copy(t, buf, n) : -EAGAIN;

    /* MIN=0, TIME=0: polling read, return whatever is there (maybe 0). */
    if (vmin == 0 && vtime == 0)
        return raw_copy(t, buf, n);

    /* MIN>0, TIME=0: wait for MIN bytes (capped by n). */
    if (vmin > 0 && vtime == 0)
    {
        if (avail < need)
            return -EAGAIN;
        return raw_copy(t, buf, n);
    }

    if (!t->clock)
    {
        /* No clock: VTIME cannot expire.  TIME-only reads poll, the rest
         * follow the VMIN rule. */
        if (vmin == 0)
            return raw_copy(t, buf, n);
        if (avail < need)
            return -EAGAIN;
        return raw_copy(t, buf, n);
    }

    now = ldisc_now(t);
    span = (uint64_t)vtime * LDISC_TICK_NS;

    if (vmin == 0)
    {
        /* TIME>0: return as soon as one byte arrives, else wait out the
         * timeout since the read started (0 on expiry). */
        if (avail)
        {
            t->timer_active = 0;
            return raw_copy(t, buf, n);
        }
        if (!t->timer_active)
        {
            t->timer_active = 1;
            t->timer_ns = now;
            return -EAGAIN;
        }
        if (now - t->timer_ns >= span)
        {
            t->timer_active = 0;
            return 0;
        }
        return -EAGAIN;
    }

    /* MIN>0, TIME>0: inter-byte timer. */
    if (avail >= need)
    {
        t->timer_active = 0;
        return raw_copy(t, buf, n);
    }
    if (!avail)
        return -EAGAIN;
    if (!t->timer_active)
    {
        t->timer_active = 1;
        t->timer_ns = now;
        return -EAGAIN;
    }
    if (now - t->timer_ns >= span)
    {
        t->timer_active = 0;
        return raw_copy(t, buf, n);
    }
    return -EAGAIN;
}

/* ------------------------------------------------------------------ */
/* Common processing                                                   */

/* Deliver a signal character: echo it, flush input unless NOFLSH, and
 * call the hook. */
static void isig_byte(tty_t *t, unsigned char c, int sig)
{
    echo_char(t, c);
    if (!(t->tio.c_lflag & NOFLSH))
        tty_ldisc_flush(t);
    tty_signal(t, sig);
}

/* IXOFF: ask the terminal to stop sending when the input queue is almost
 * full, and to resume when it has drained. */
static void ixoff_update(tty_t *t)
{
    size_t used;
    unsigned char flow;

    if (!(t->tio.c_iflag & IXOFF))
    {
        t->ixoff_stopped = 0;
        return;
    }

    used = t->inq_len;
    if (t->tio.c_lflag & ICANON)
        used += t->canon_len;

    if (!t->ixoff_stopped && used >= LDISC_IXOFF_HIGH)
    {
        flow = t->tio.c_cc[VSTOP];
        if (flow)
        {
            tty_write(t, &flow, 1);
            t->ixoff_stopped = 1;
        }
    }
    else if (t->ixoff_stopped && used <= LDISC_IXOFF_LOW)
    {
        flow = t->tio.c_cc[VSTART];
        if (flow)
        {
            tty_write(t, &flow, 1);
            t->ixoff_stopped = 0;
        }
    }
}

/* Process one raw input byte through the whole discipline. */
static void ldisc_byte(tty_t *t, unsigned char c)
{
    struct termios *tio = &t->tio;
    int             sig = 0;

    /* iflag: strip first (the parity bit is the eighth bit), then CR/NL
     * translation. */
    if (tio->c_iflag & ISTRIP)
        c &= 0x7f;
    if (c == '\r')
    {
        if (tio->c_iflag & IGNCR)
            return;
        if (tio->c_iflag & ICRNL)
            c = '\n';
    }
    else if (c == '\n' && (tio->c_iflag & INLCR))
        c = '\r';

    /* IXON: VSTOP/VSTART are consumed here, never delivered. */
    if (tio->c_iflag & IXON)
    {
        if (tio->c_cc[VSTOP] && c == tio->c_cc[VSTOP])
        {
            t->stopped = 1;
            return;
        }
        if (tio->c_cc[VSTART] && c == tio->c_cc[VSTART])
        {
            t->stopped = 0;
            return;
        }
        if (t->stopped && (tio->c_iflag & IXANY))
            t->stopped = 0; /* IXANY: this character also resumes */
    }

    /* ISIG: VINTR/VQUIT/VSUSP become signals. */
    if (tio->c_lflag & ISIG)
    {
        if (tio->c_cc[VINTR] && c == tio->c_cc[VINTR])
            sig = SIGINT;
        else if (tio->c_cc[VQUIT] && c == tio->c_cc[VQUIT])
            sig = SIGQUIT;
        else if (tio->c_cc[VSUSP] && c == tio->c_cc[VSUSP])
            sig = SIGTSTP;
        if (sig)
        {
            isig_byte(t, c, sig);
            ixoff_update(t);
            return;
        }
    }

    if (tio->c_lflag & ICANON)
        canon_byte(t, c);
    else
        raw_byte(t, c);

    ixoff_update(t);
}

/* ------------------------------------------------------------------ */
/* Public edges                                                        */

/* Feed raw input bytes through the line discipline. */
int tty_input(tty_t *t, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    size_t               i;

    if (!t || (!buf && n))
        return -EINVAL;
    if (t->hung_up)
        return -EIO;
    for (i = 0; i < n; i++)
        ldisc_byte(t, p[i]);
    if (n)
        tty_wake(t, TTY_WAKE_INPUT);
    return (int)n;
}

/* Canonical read: at most one queued line, or the EOF marker. */
static int canon_read(tty_t *t, unsigned char *buf, size_t n)
{
    size_t take;
    size_t i;

    if (!t->line_count)
        return -EAGAIN;

    if ((t->line_flags[t->line_head] & TTY_LINE_EOF) &&
        t->line_len[t->line_head] == 0)
    {
        line_pop_head(t);
        return 0;
    }

    take = t->line_len[t->line_head];
    if (take > n)
        take = n;
    for (i = 0; i < take; i++)
        inq_pop(t, &buf[i]);
    t->line_len[t->line_head] -= take;
    if (t->line_len[t->line_head] == 0)
        line_pop_head(t);
    return (int)take;
}

/* One processed byte for the key decoder (T4).  It reuses tty_read() with
 * O_NONBLOCK semantics so canonical line bookkeeping stays in one place:
 * 0 with *c set, 1 for a canonical EOF record, -EAGAIN when empty. */
int tty_ldisc_getc(tty_t *t, unsigned char *c)
{
    int saved;
    int r;

    saved = t->nonblock;
    t->nonblock = 1;
    r = tty_read(t, c, 1);
    t->nonblock = saved;

    if (r == 1)
        return 0;
    if (r == 0) /* canonical VEOF; in raw mode an empty VMIN=0 read */
        return (t->tio.c_lflag & ICANON) ? 1 : -EAGAIN;
    return r;
}

/* Read processed input: one canonical line, or raw bytes under the
 * VMIN/VTIME rule. */
int tty_read(tty_t *t, void *buf, size_t n)
{
    unsigned char *p = buf;
    int            r;

    if (!t || (!buf && n))
        return -EINVAL;
    if (t->hung_up)
        return -EIO;
    if (!n)
        return 0;

    if (t->tio.c_lflag & ICANON)
        r = canon_read(t, p, n);
    else
        r = raw_read(t, p, n);

    ixoff_update(t);
    return r;
}

/* Install the monotonic clock used by VTIME (NULL disables timeouts). */
void tty_set_clock(tty_t *t, tty_clock_fn fn, void *ctx)
{
    if (!t)
        return;
    t->clock = fn;
    t->clock_ctx = ctx;
    t->timer_active = 0;
}

/* Install the ISIG sink (S3 binds it to the foreground process group). */
void tty_set_signal(tty_t *t, tty_signal_fn fn, void *ctx)
{
    if (!t)
        return;
    t->signal = fn;
    t->signal_ctx = ctx;
}

/* Make reads behave like O_NONBLOCK: ignore VMIN/VTIME. */
void tty_set_nonblock(tty_t *t, int on)
{
    if (!t)
        return;
    t->nonblock = on ? 1 : 0;
}

/* The ISIG hook.  It deliberately does not pretend to have sent anything:
 * with no hook installed the signal is dropped, and S3 installs the real
 * kill(-fg_pgid, sig). */
void tty_signal(tty_t *t, int sig)
{
    if (!t)
        return;
    if (t->signal)
        t->signal(t->signal_ctx, sig);
}
