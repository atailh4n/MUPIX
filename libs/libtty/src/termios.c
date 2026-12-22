// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libtty/termios.c - the termios ABI: defaults, flag validation.
 *
 * The supported sets are exactly plan 00 T3.  Anything outside them is
 * rejected instead of silently dropped, so a caller that asks for a mode
 * we do not implement learns about it from tcsetattr()'s EINVAL.
 */
#include <errno.h>
#include <string.h>

#include "internal.h"

/* T3 supported flag sets. */
#define TTY_IFLAG_SUPPORTED                                                    \
    (IGNBRK | BRKINT | IGNPAR | PARMRK | INPCK | ISTRIP | INLCR | IGNCR |      \
     ICRNL | IXON | IXANY | IXOFF | IMAXBEL)

#define TTY_OFLAG_SUPPORTED (OPOST | ONLCR | OCRNL | ONOCR | ONLRET)

#define TTY_CFLAG_SUPPORTED                                                    \
    (CSIZE | CSTOPB | CREAD | PARENB | PARODD | HUPCL | CLOCAL)

#define TTY_LFLAG_SUPPORTED                                                    \
    (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL | ECHOKE |        \
     IEXTEN | NOFLSH | TOSTOP)

/* Standard control characters of a sane cooked terminal. */
#define TTY_DEF_INTR    0x03 /* ^C */
#define TTY_DEF_QUIT    0x1c /* ^\ */
#define TTY_DEF_ERASE   0x7f /* DEL */
#define TTY_DEF_KILL    0x15 /* ^U */
#define TTY_DEF_EOF     0x04 /* ^D */
#define TTY_DEF_START   0x11 /* ^Q */
#define TTY_DEF_STOP    0x13 /* ^S */
#define TTY_DEF_SUSP    0x1a /* ^Z */
#define TTY_DEF_REPRINT 0x12 /* ^R */
#define TTY_DEF_DISCARD 0x0f /* ^O */
#define TTY_DEF_WERASE  0x17 /* ^W */
#define TTY_DEF_LNEXT   0x16 /* ^V */

/* Fill @tio with a sane cooked-mode default. */
void tty_termios_defaults(struct termios *tio)
{
    memset(tio, 0, sizeof *tio);

    tio->c_iflag = ICRNL | IXON;
    tio->c_oflag = OPOST | ONLCR;
    tio->c_cflag = CREAD | CS8;
    tio->c_lflag =
        ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;

    tio->c_line = 0; /* the only line discipline */

    tio->c_cc[VINTR] = TTY_DEF_INTR;
    tio->c_cc[VQUIT] = TTY_DEF_QUIT;
    tio->c_cc[VERASE] = TTY_DEF_ERASE;
    tio->c_cc[VKILL] = TTY_DEF_KILL;
    tio->c_cc[VEOF] = TTY_DEF_EOF;
    tio->c_cc[VMIN] = 1;
    tio->c_cc[VTIME] = 0;
    tio->c_cc[VSTART] = TTY_DEF_START;
    tio->c_cc[VSTOP] = TTY_DEF_STOP;
    tio->c_cc[VSUSP] = TTY_DEF_SUSP;
    tio->c_cc[VREPRINT] = TTY_DEF_REPRINT;
    tio->c_cc[VDISCARD] = TTY_DEF_DISCARD;
    tio->c_cc[VWERASE] = TTY_DEF_WERASE;
    tio->c_cc[VLNEXT] = TTY_DEF_LNEXT;

    tio->c_ispeed = B38400;
    tio->c_ospeed = B38400;
}

/* Reject anything outside the T3 supported sets (and a non-N_TTY line). */
int tty_termios_validate(const struct termios *tio)
{
    if (!tio)
        return -EINVAL;

    if (tio->c_iflag & ~(tcflag_t)TTY_IFLAG_SUPPORTED)
        return -EINVAL;
    if (tio->c_oflag & ~(tcflag_t)TTY_OFLAG_SUPPORTED)
        return -EINVAL;
    if (tio->c_lflag & ~(tcflag_t)TTY_LFLAG_SUPPORTED)
        return -EINVAL;

    /* CS8 is the only character size the terminal models. */
    if ((tio->c_cflag & CSIZE) != CS8)
        return -EINVAL;
    if (tio->c_cflag & ~(tcflag_t)TTY_CFLAG_SUPPORTED)
        return -EINVAL;

    /* Only the N_TTY-style discipline exists. */
    if (tio->c_line != 0)
        return -EINVAL;

    return 0;
}
