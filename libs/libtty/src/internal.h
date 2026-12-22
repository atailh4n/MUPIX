// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_LIBTTY_INTERNAL_H
#define MUPIX_LIBTTY_INTERNAL_H

#include <termios.h>

#include <tty.h>

/* Shared between termios.c, tty.c and ldisc.c; not part of the public ABI. */

/* Fill @tio with the MUPIX default terminal attributes (sane cooked mode,
 * 38400 baud, standard control characters). */
void tty_termios_defaults(struct termios *tio);

/* Return 0 if every flag in @tio is supported (T3), -EINVAL otherwise. */
int tty_termios_validate(const struct termios *tio);

/* Drop the read queue, completed canonical lines and the edit buffer.
 * Called by TCSAFLUSH; also drops the key decoder's pending escape
 * sequence. */
void tty_ldisc_flush(tty_t *t);

/* ICANON changed without TCSAFLUSH: drop the canonical state and the
 * half-edited line but KEEP queued bytes (POSIX does not discard input for
 * TCSANOW/TCSADRAIN). */
void tty_ldisc_mode_change(tty_t *t);

/* One processed input byte for the key decoder (T4).  Returns 0 with *c
 * set, 1 for a canonical EOF record (no byte; read would return 0), or
 * -EAGAIN when nothing is queued.  It never blocks: VMIN/VTIME are
 * bypassed exactly like O_NONBLOCK. */
int tty_ldisc_getc(tty_t *t, unsigned char *c);

/* Key decoder helpers shared with tty.c (T4), implemented in keys.c. */
void tty_key_flush(tty_t *t);
int  tty_key_ready(const tty_t *t);

/* Poll-queue notifications (T4), implemented in tty.c.  The listener is
 * woken with the events it asked for that the change made ready. */
#define TTY_WAKE_INPUT  1
#define TTY_WAKE_OUTPUT 2
#define TTY_WAKE_RESIZE 3
#define TTY_WAKE_HUP    4
void tty_wake(tty_t *t, int what);

/* ANSI/VT100 output path (T3), implemented in vt.c. */
int  tty_screen_init(tty_screen_t *s, unsigned rows, unsigned cols);
int  tty_screen_resize(tty_screen_t *s, unsigned rows, unsigned cols);
void tty_screen_free(tty_screen_t *s);
void tty_vt_reset(tty_t *t);
void tty_vt_feed(tty_t *t, unsigned char c);
/* Apply OPOST to @c; returns the 0..2 bytes to emit and updates the
 * output column used by ONOCR/ONLRET. */
size_t tty_opost_byte(tty_t *t, unsigned char c, unsigned char out[2]);

#endif /* MUPIX_LIBTTY_INTERNAL_H */
