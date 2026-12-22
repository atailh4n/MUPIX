// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libconsole/ctl.c - server side of the CONS control protocol.
 *
 * One implementation shared by consrv (kernel console tty) and dispsrv
 * (display terminal tty).  The protocol itself is defined in <console.h>;
 * this file only turns a request into the tty ioctl it names, after the
 * same validation both servers must perform.
 */
#include <console.h>
#include <errno.h>
#include <signal.h>
#include <termios.h>

#include <console_srv.h>

size_t console_ctl_size(uint32_t op)
{
    switch (op)
    {
    case CONSOLE_OP_GETATTR:
    case CONSOLE_OP_SETATTR:
        return sizeof(struct termios);
    case CONSOLE_OP_GETWINSZ:
    case CONSOLE_OP_SETWINSZ:
        return sizeof(struct winsize);
    case CONSOLE_OP_GETPGRP:
    case CONSOLE_OP_SETPGRP:
        return sizeof(int32_t);
    default:
        return 0;
    }
}

int console_ctl_pgrp_valid(int32_t pgid)
{
    if (pgid <= 0)
        return 0;
    if (pgid == 1)
        return 1;
#ifdef CONSOLE_CTL_HOST_TEST
    /* Host builds have no MUPIX process table: the test uses group 1 as
     * the accepted group and any other positive group as rejected. */
    return 0;
#else
    return kill(-pgid, 0) == 0;
#endif
}

int console_ctl_apply(tty_t *tty, uint32_t op, uint32_t action, void *payload,
                      uint32_t len)
{
    const unsigned cmd = console_op_request(op, action);
    const size_t want = console_ctl_size(op);

    if (!tty || !payload)
        return -EINVAL;
    if (!cmd || !want)
        return -ENOTTY;
    if (len != want)
        return -EINVAL;
    if (op == CONSOLE_OP_SETPGRP && !console_ctl_pgrp_valid(*(int32_t *)payload))
        return *(int32_t *)payload <= 0 ? -EINVAL : -EPERM;
    return tty_ioctl(tty, cmd, payload);
}

void console_tty_defaults(tty_t *tty)
{
    struct termios tio;

    if (!tty || tty_getattr(tty, &tio) < 0)
        return;
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL |
                     ECHOKE | ISIG | IEXTEN);
    tio.c_iflag &= ~(IXON | IXOFF);
    tio.c_oflag |= OPOST | ONLCR;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    (void)tty_setattr(tty, &tio, TCSANOW);
}
