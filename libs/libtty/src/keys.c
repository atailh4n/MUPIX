// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libtty/keys.c - normalized key decoding (plan 00 T7).
 *
 * tty_key_read() consumes processed input bytes and turns them into
 * tty_key_t values.  Escape sequences are parsed across calls: an
 * incomplete "ESC [ 1 ; 5" stays pending in the tty until its final byte
 * arrives, so a sequence split over several reads decodes normally.
 *
 * A lone ESC is ambiguous - the ESC key or the start of a sequence - so
 * it is only reported once 50 ms passed without a continuation byte,
 * measured with the T2 clock hook.  The timer is inter-byte: every byte
 * of a pending sequence restarts it.
 *
 * Bytes that cannot belong to the pending sequence are never swallowed:
 * a control byte inside CSI/SS3 aborts the sequence (TTY_KEY_UNKNOWN) and
 * is pushed back, and a byte after a bare ESC is pushed back while ESC
 * itself is reported.  Unknown but complete sequences are consumed as a
 * whole and decode as TTY_KEY_UNKNOWN (T7).
 */
#include <errno.h>

#include "internal.h"

/* Escape ambiguity window (T7): 50 ms. */
#define TTY_ESC_TIMEOUT_NS 50000000ull

/* Decoder states (stored in tty_t.key_state). */
enum
{
    KEY_GROUND = 0,
    KEY_ESC,
    KEY_CSI,
    KEY_SS3,
};

/* Overflow marker in key_seq: no valid CSI byte has this value. */
#define KEY_SEQ_OVERFLOW 0xff

static uint64_t key_now(const tty_t *t)
{
    return t->clock ? t->clock(t->clock_ctx) : 0;
}

/* Has the pending sequence waited 50 ms for its next byte?  Without a
 * clock the timeout cannot be measured, so a lone ESC stays pending. */
static int key_timed_out(const tty_t *t)
{
    if (t->key_state == KEY_GROUND || !t->clock)
        return 0;
    return key_now(t) - t->key_esc_ns >= TTY_ESC_TIMEOUT_NS;
}

/* Can tty_key_read() produce a key right now?  tty.c uses this for
 * TTY_POLLIN. */
int tty_key_ready(const tty_t *t)
{
    if (!t)
        return 0;
    if (t->key_putback_len || t->inq_len)
        return 1;
    return key_timed_out(t);
}

static void key_reset(tty_t *t)
{
    t->key_state = KEY_GROUND;
    t->key_seq_len = 0;
    t->key_esc_ns = 0;
}

/* Drop the pending sequence and pushed-back bytes (TCSAFLUSH, mode
 * switch, hangup). */
void tty_key_flush(tty_t *t)
{
    if (!t)
        return;
    key_reset(t);
    t->key_putback_len = 0;
}

/* Remember @c for the next call instead of consuming it. */
static void key_push(tty_t *t, unsigned char c)
{
    if (t->key_putback_len < sizeof t->key_putback)
        t->key_putback[t->key_putback_len++] = c;
}

/* Next processed byte: pushed-back bytes first, then the line queue. */
static int key_getc(tty_t *t, unsigned char *c)
{
    if (t->key_putback_len)
    {
        unsigned i;

        *c = t->key_putback[0];
        t->key_putback_len--;
        for (i = 0; i < t->key_putback_len; i++)
            t->key_putback[i] = t->key_putback[i + 1];
        return 0;
    }
    return tty_ldisc_getc(t, c);
}

/* A single data byte.  ESC never reaches this: it starts a sequence. */
static tty_key_t byte_key(unsigned char c)
{
    switch (c)
    {
    case '\r':
    case '\n':
        return TTY_KEY_ENTER;
    case '\t':
        return TTY_KEY_TAB;
    case 0x08:
    case 0x7f:
        return TTY_KEY_BACKSPACE;
    case 0x04:
        return TTY_KEY_EOF;
    default:
        break;
    }
    if (c < 0x20)
        return TTY_KEY_CTRL(c + 0x40);
    return TTY_KEY_CHAR(c);
}

/* First numeric CSI parameter (0 when absent or non-numeric). */
static unsigned key_param0(const tty_t *t)
{
    unsigned v = 0;
    unsigned i;

    for (i = 0; i < t->key_seq_len; i++)
    {
        if (t->key_seq[i] < '0' || t->key_seq[i] > '9')
            break;
        v = v * 10u + (unsigned)(t->key_seq[i] - '0');
        if (v > 65535u)
            v = 65535u;
    }
    return v;
}

/* F1-F12 as sent by "CSI n ~" (xterm numbers). */
static tty_key_t tilde_fn_key(unsigned p)
{
    switch (p)
    {
    case 11:
        return TTY_KEY_F1;
    case 12:
        return TTY_KEY_F2;
    case 13:
        return TTY_KEY_F3;
    case 14:
        return TTY_KEY_F4;
    case 15:
        return TTY_KEY_F5;
    case 17:
        return TTY_KEY_F6;
    case 18:
        return TTY_KEY_F7;
    case 19:
        return TTY_KEY_F8;
    case 20:
        return TTY_KEY_F9;
    case 21:
        return TTY_KEY_F10;
    case 23:
        return TTY_KEY_F11;
    case 24:
        return TTY_KEY_F12;
    default:
        return TTY_KEY_UNKNOWN;
    }
}

/* Decode a complete CSI sequence (ESC [ ... final).  Modifier parameters
 * ("CSI 1 ; 5 A") are ignored: the base key is reported. */
static tty_key_t csi_key(const tty_t *t, unsigned char final)
{
    const unsigned p0 = key_param0(t);

    if (t->key_seq_len && t->key_seq[t->key_seq_len - 1] == KEY_SEQ_OVERFLOW)
        return TTY_KEY_UNKNOWN;

    switch (final)
    {
    case 'A':
        return TTY_KEY_UP;
    case 'B':
        return TTY_KEY_DOWN;
    case 'C':
        return TTY_KEY_RIGHT;
    case 'D':
        return TTY_KEY_LEFT;
    case 'H':
        return TTY_KEY_HOME;
    case 'F':
        return TTY_KEY_END;
    case 'P':
        return TTY_KEY_F1;
    case 'Q':
        return TTY_KEY_F2;
    case 'R':
        return TTY_KEY_F3;
    case 'S':
        return TTY_KEY_F4;
    case '~':
        switch (p0)
        {
        case 1:
        case 7:
            return TTY_KEY_HOME;
        case 2:
            return TTY_KEY_INSERT;
        case 3:
            return TTY_KEY_DELETE;
        case 4:
        case 8:
            return TTY_KEY_END;
        case 5:
            return TTY_KEY_PAGE_UP;
        case 6:
            return TTY_KEY_PAGE_DOWN;
        default:
            return tilde_fn_key(p0);
        }
    default:
        return TTY_KEY_UNKNOWN;
    }
}

/* Decode a complete SS3 sequence (ESC O final). */
static tty_key_t ss3_key(unsigned char final)
{
    switch (final)
    {
    case 'A':
        return TTY_KEY_UP;
    case 'B':
        return TTY_KEY_DOWN;
    case 'C':
        return TTY_KEY_RIGHT;
    case 'D':
        return TTY_KEY_LEFT;
    case 'H':
        return TTY_KEY_HOME;
    case 'F':
        return TTY_KEY_END;
    case 'P':
        return TTY_KEY_F1;
    case 'Q':
        return TTY_KEY_F2;
    case 'R':
        return TTY_KEY_F3;
    case 'S':
        return TTY_KEY_F4;
    default:
        return TTY_KEY_UNKNOWN;
    }
}

/* Feed one byte to the sequence parser.  Returns 1 when @k was produced,
 * 0 when the sequence needs more bytes. */
static int key_feed(tty_t *t, unsigned char c, tty_key_t *k)
{
    switch (t->key_state)
    {
    case KEY_ESC:
        if (c == '[' || c == 'O')
        {
            t->key_state = c == '[' ? KEY_CSI : KEY_SS3;
            t->key_seq_len = 0;
            t->key_esc_ns = key_now(t);
            return 0;
        }
        /* Not a sequence: report ESC and keep @c for the next call. */
        key_reset(t);
        key_push(t, c);
        *k = TTY_KEY_ESC;
        return 1;

    case KEY_CSI:
        if (c >= 0x20 && c <= 0x3f)
        {
            if (t->key_seq_len < TTY_KEY_SEQ_MAX)
                t->key_seq[t->key_seq_len++] = c;
            else
                t->key_seq[TTY_KEY_SEQ_MAX - 1] = KEY_SEQ_OVERFLOW;
            t->key_esc_ns = key_now(t);
            return 0;
        }
        if (c >= 0x40 && c <= 0x7e)
        {
            *k = csi_key(t, c);
            key_reset(t);
            return 1;
        }
        /* Control byte or DEL: abort, do not swallow it. */
        key_reset(t);
        key_push(t, c);
        *k = TTY_KEY_UNKNOWN;
        return 1;

    case KEY_SS3:
        if (c >= 0x20 && c <= 0x7e)
        {
            *k = ss3_key(c);
            key_reset(t);
            return 1;
        }
        key_reset(t);
        key_push(t, c);
        *k = TTY_KEY_UNKNOWN;
        return 1;

    case KEY_GROUND:
    default:
        if (c == 0x1b)
        {
            t->key_state = KEY_ESC;
            t->key_seq_len = 0;
            t->key_esc_ns = key_now(t);
            return 0;
        }
        *k = byte_key(c);
        return 1;
    }
}

/* Decode one key.  An incomplete sequence returns -EAGAIN and stays
 * pending; a pending sequence that timed out resolves to TTY_KEY_ESC
 * (after a bare ESC) or TTY_KEY_UNKNOWN (after ESC [ / ESC O). */
int tty_key_read(tty_t *t, tty_key_t *k)
{
    if (!t || !k)
        return -EINVAL;
    if (t->hung_up)
        return -EIO;

    for (;;)
    {
        unsigned char c;
        int r;

        if (key_timed_out(t))
        {
            *k = t->key_state == KEY_ESC ? TTY_KEY_ESC : TTY_KEY_UNKNOWN;
            key_reset(t);
            return 0;
        }

        r = key_getc(t, &c);
        if (r == 1) /* canonical VEOF record: read would return 0 */
        {
            *k = TTY_KEY_EOF;
            return 0;
        }
        if (r < 0)
            return r;

        if (key_feed(t, c, k))
            return 0;
    }
}
