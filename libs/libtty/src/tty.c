// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libtty/tty.c - the terminal object.
 *
 * T1 implements the termios state machine and the raw edges around it:
 * output bytes wait in a pending buffer and are handed to the installed
 * byte sink on drain.  The line discipline lives in ldisc.c (T2); the ANSI
 * screen model (T3), key decoding and winsize signals (T4) build on these
 * same fields.
 */
#include <errno.h>
#include <signal.h>
#include <string.h>

#include "internal.h"
#include <tty.h>

/* libc has no memmove(); shifting the pending output needs one. */
static void tty_memmove(void *dst, const void *src, size_t n)
{
    unsigned char       *d = dst;
    const unsigned char *s = src;

    if (d < s)
    {
        while (n--)
            *d++ = *s++;
    }
    else
    {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
}

/* Create a terminal in cooked mode with a @rows x @cols window. */
int tty_init(tty_t *t, unsigned rows, unsigned cols)
{
    int r;

    if (!t || !rows || !cols || rows > 0xffffu || cols > 0xffffu)
        return -EINVAL;

    memset(t, 0, sizeof *t);
    tty_termios_defaults(&t->tio);
    t->ws.ws_row = (unsigned short)rows;
    t->ws.ws_col = (unsigned short)cols;
    t->fg_pgid = 0;

    /* The screen matrix backs the T3 output path; it is heap-allocated
     * because a terminal can be much larger than a stack object. */
    r = tty_screen_init(&t->screen, rows, cols);
    if (r)
        return r;
    tty_vt_reset(t);
    return 0;
}

/* Copy the current attributes to @out. */
int tty_getattr(tty_t *t, struct termios *out)
{
    if (!t || !out)
        return -EINVAL;
    *out = t->tio;
    return 0;
}

/* Apply @in after validating it; @action is TCSANOW, TCSADRAIN or
 * TCSAFLUSH. */
int tty_setattr(tty_t *t, const struct termios *in, int action)
{
    struct termios old;
    int            r;

    if (!t || !in)
        return -EINVAL;

    /* Validate first: a rejected request changes nothing. */
    r = tty_termios_validate(in);
    if (r)
        return r;

    switch (action)
    {
    case TCSANOW:
        break;
    case TCSADRAIN:
        r = tty_drain(t);
        if (r)
            return r;
        break;
    case TCSAFLUSH:
        /* POSIX: output is transmitted first, then unread input is
         * discarded before the new attributes take effect. */
        r = tty_drain(t);
        if (r)
            return r;
        tty_ldisc_flush(t);
        break;
    default:
        return -EINVAL;
    }

    old = t->tio;
    t->tio = *in;

    /*
     * Switching between canonical and raw drops the half-processed edit
     * state.  Queued bytes survive unless the caller asked for TCSAFLUSH:
     * POSIX only discards unread input for TCSAFLUSH, and preserving it keeps
     * type-ahead across the shell's raw/canonical handovers.
     */
    if ((old.c_lflag ^ in->c_lflag) & ICANON)
    {
        if (action == TCSAFLUSH)
            tty_ldisc_flush(t);
        else
            tty_ldisc_mode_change(t);
    }
    if (!(in->c_iflag & IXON))
        t->stopped = 0;
    if (!(in->c_iflag & IXOFF))
        t->ixoff_stopped = 0;
    return 0;
}

/* Terminal ioctls: termios (T1) and winsize (T4). */
int tty_ioctl(tty_t *t, unsigned cmd, void *arg)
{
    struct winsize ws;
    int            r;

    if (!t)
        return -EINVAL;

    switch (cmd)
    {
    case TCGETS:
        return tty_getattr(t, arg);
    case TCSETS:
        return tty_setattr(t, arg, TCSANOW);
    case TCSETSW:
        return tty_setattr(t, arg, TCSADRAIN);
    case TCSETSF:
        return tty_setattr(t, arg, TCSAFLUSH);
    case TIOCGWINSZ:
        if (!arg)
            return -EINVAL;
        *(struct winsize *)arg = t->ws;
        return 0;
    case TIOCSWINSZ:
        if (!arg)
            return -EINVAL;
        ws = *(struct winsize *)arg;
        if (!ws.ws_row || !ws.ws_col)
            return -EINVAL;
        r = tty_set_size(t, ws.ws_row, ws.ws_col);
        if (r)
            return r;
        t->ws.ws_xpixel = ws.ws_xpixel;
        t->ws.ws_ypixel = ws.ws_ypixel;
        return 0;
    case TIOCGPGRP:
        if (!arg)
            return -EINVAL;
        *(pid_t *)arg = t->fg_pgid;
        return 0;
    case TIOCSPGRP:
        if (!arg)
            return -EINVAL;
        return tty_set_foreground(t, *(pid_t *)arg);
    default:
        return -ENOTTY;
    }
}

/* Install the output byte sink (NULL discards drained output). */
void tty_set_output(tty_t *t, tty_write_fn fn, void *ctx)
{
    if (!t)
        return;
    t->write = fn;
    t->write_ctx = ctx;
}

/* Push pending output through the sink; partial writes are retried.
 * IXON holds output while the terminal is stopped (VSTOP). */
int tty_drain(tty_t *t)
{
    size_t before;

    if (!t)
        return -EINVAL;
    if (t->stopped)
        return 0;

    before = t->outq_len;
    while (t->outq_len)
    {
        int n;

        if (!t->write)
        {
            /* No sink attached: the bytes have nowhere to go, but the
             * queue is empty afterwards so TCSADRAIN can complete. */
            t->outq_len = 0;
            break;
        }

        n = t->write(t->write_ctx, t->outq, t->outq_len);
        if (n < 0)
            return n;
        if (n == 0 || (size_t)n > t->outq_len)
            return -EIO;

        tty_memmove(t->outq, t->outq + n, t->outq_len - (size_t)n);
        t->outq_len -= (size_t)n;
    }
    if (t->outq_len != before)
        tty_wake(t, TTY_WAKE_OUTPUT);
    return 0;
}

/* Queue output bytes: OPOST first, then the ANSI screen model, then the
 * device sink queue.  A byte is only consumed when both the model and the
 * queue accepted it, so a retry after -EAGAIN never duplicates output. */
int tty_write(tty_t *t, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    size_t               done = 0;

    if (!t || (!buf && n))
        return -EINVAL;
    if (t->hung_up)
        return -EIO;

    while (done < n)
    {
        unsigned char out[2];
        const unsigned saved_col = t->out_col;
        size_t         outn;
        size_t         i;
        int            r;

        outn = tty_opost_byte(t, p[done], out);

        /* Make room for the whole expansion (ONLCR turns one byte into
         * two) before touching the screen. */
        while (TTY_OUTQ_SIZE - t->outq_len < outn)
        {
            r = tty_drain(t);
            if (r)
            {
                t->out_col = saved_col;
                return done ? (int)done : r;
            }
            if (TTY_OUTQ_SIZE - t->outq_len < outn)
            {
                t->out_col = saved_col;
                return done ? (int)done : -EAGAIN;
            }
        }

        for (i = 0; i < outn; i++)
        {
            tty_vt_feed(t, out[i]);
            t->outq[t->outq_len++] = out[i];
        }
        done++;
    }
    return (int)n;
}

/* Resize the window and the screen model (T8).  Only a real rows/cols
 * change wakes poll waiters and produces SIGWINCH for the foreground
 * group; the signal hook (S3) does the actual kill(-fg_pgid, ...). */
int tty_set_size(tty_t *t, unsigned rows, unsigned cols)
{
    int changed;
    int r;

    if (!t || !rows || !cols || rows > 0xffffu || cols > 0xffffu)
        return -EINVAL;

    changed = t->ws.ws_row != (unsigned short)rows ||
              t->ws.ws_col != (unsigned short)cols;
    if (!changed)
        return 0;

    r = tty_screen_resize(&t->screen, rows, cols);
    if (r)
        return r;
    t->ws.ws_row = (unsigned short)rows;
    t->ws.ws_col = (unsigned short)cols;

    tty_wake(t, TTY_WAKE_RESIZE);
    if (t->fg_pgid > 0)
        tty_signal(t, SIGWINCH);
    return 0;
}

/*
 * Record the foreground process group (S3): the target of ISIG signals
 * and SIGWINCH.  0 means "no foreground group" (signals are dropped).
 * Existence and session validation belong to the tty owner, which can
 * ask the kernel (consrv's console control handler does); libtty only
 * stores the number.
 */
int tty_set_foreground(tty_t *t, pid_t pgid)
{
    if (!t || pgid < 0)
        return -EINVAL;
    t->fg_pgid = pgid;
    return 0;
}

/* Mark the terminal hung up: reads and writes fail with -EIO. */
void tty_hangup(tty_t *t)
{
    if (!t)
        return;
    t->hung_up = 1;
    tty_ldisc_flush(t);
    tty_wake(t, TTY_WAKE_HUP);
    /* SIGHUP to the foreground group is 04's job. */
}

/* ------------------------------------------------------------------ */
/* Poll queue (T4)                                                     */

/* What can be reported right now. */
static short tty_ready(const tty_t *t)
{
    short ready = 0;

    if (t->inq_len || ((t->tio.c_lflag & ICANON) && t->line_count) ||
        (!(t->tio.c_lflag & ICANON) && t->tio.c_cc[VMIN] == 0) ||
        tty_key_ready(t))
        ready |= TTY_POLLIN;
    if (!t->stopped && t->outq_len < TTY_OUTQ_SIZE)
        ready |= TTY_POLLOUT;
    if (t->hung_up)
        ready |= TTY_POLLHUP;
    return ready;
}

/* Unlink and wake every waiter the change made interesting.  Waiters are
 * collected first, so a callback may re-register itself safely. */
void tty_wake(tty_t *t, int what)
{
    short         ready;
    tty_waiter_t *wake_list = NULL;
    tty_waiter_t **pp;

    if (!t)
        return;
    ready = tty_ready(t);
    pp = &t->waiters;

    while (*pp)
    {
        tty_waiter_t *w = *pp;
        short         mask;
        short         revents;

        switch (what)
        {
        case TTY_WAKE_INPUT:
            mask = TTY_POLLIN;
            break;
        case TTY_WAKE_OUTPUT:
            mask = TTY_POLLOUT;
            break;
        case TTY_WAKE_RESIZE:
            mask = TTY_POLLWINCH;
            break;
        default: /* hangup: both directions can observe it */
            mask = TTY_POLLIN | TTY_POLLOUT;
            break;
        }

        revents = (short)(w->events & ready & mask);
        /* Error and hangup conditions are reported regardless of the
         * requested events (POSIX poll). */
        revents |= (short)(ready & (TTY_POLLERR | TTY_POLLHUP));
        if (what == TTY_WAKE_RESIZE)
        {
            /* TTY_POLLWINCH is a notification, not a state: it is only
             * delivered for a waiter that asked for it.  Input readers
             * are woken too so they re-check the size. */
            revents |= (short)(w->events & TTY_POLLWINCH);
            if (!revents && (w->events & TTY_POLLIN))
                revents = TTY_POLLIN;
        }
        if (!revents)
        {
            pp = &w->next;
            continue;
        }

        *pp = w->next;
        w->next = wake_list;
        wake_list = w;
        w->revents = revents;
    }

    while (wake_list)
    {
        tty_waiter_t *w = wake_list;

        wake_list = w->next;
        w->next = NULL;
        if (w->wake)
            w->wake(w->ctx, w->revents);
    }
}

/* Readiness query; see the header for why timeout_ms does not block. */
int tty_poll(tty_t *t, short events, int timeout_ms)
{
    short ready;

    (void)timeout_ms;
    if (!t)
        return -EINVAL;
    ready = tty_ready(t);
    return (int)(ready &
                 (short)(events | TTY_POLLERR | TTY_POLLHUP | TTY_POLLNVAL));
}

/* Queue a one-shot waiter; a waiter may only be queued once. */
int tty_poll_register(tty_t *t, tty_waiter_t *w)
{
    tty_waiter_t *it;

    if (!t || !w || !w->events)
        return -EINVAL;
    for (it = t->waiters; it; it = it->next)
    {
        if (it == w)
            return -EBUSY;
    }
    w->next = t->waiters;
    w->revents = 0;
    t->waiters = w;
    return 0;
}

/* Unlink a waiter that has not been woken yet. */
int tty_poll_cancel(tty_t *t, tty_waiter_t *w)
{
    tty_waiter_t **pp;

    if (!t || !w)
        return -EINVAL;
    for (pp = &t->waiters; *pp; pp = &(*pp)->next)
    {
        if (*pp == w)
        {
            *pp = w->next;
            w->next = NULL;
            w->revents = 0;
            return 0;
        }
    }
    return -ENOENT;
}

/* Read access to the T3 screen model. */
const tty_screen_t *tty_get_screen(const tty_t *t)
{
    return t ? &t->screen : NULL;
}

/* Copy one cell of the model; -EINVAL outside the matrix. */
int tty_get_cell(const tty_t *t, unsigned row, unsigned col, tty_cell_t *out)
{
    if (!t || !out || !t->screen.cells || row >= t->screen.rows ||
        col >= t->screen.cols)
        return -EINVAL;
    *out = t->screen.cells[(size_t)row * t->screen.cols + col];
    return 0;
}

/* Release the screen matrix.  The terminal is unusable until the next
 * tty_init(); calling this twice (or on a zeroed tty) is safe. */
void tty_destroy(tty_t *t)
{
    if (!t)
        return;
    tty_screen_free(&t->screen);
    memset(t, 0, sizeof *t);
}
