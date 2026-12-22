// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _CONSOLE_H
#define _CONSOLE_H

#include <ipc.h>
#include <stdint.h>
#include <termios.h>

/*
 * Console control protocol (plan 00 T5).
 *
 * The console service (consrv) owns the terminal state (libtty).  Clients
 * reach it through the console endpoint pair inherited as fds 0/1/2:
 *
 *   fd 0  the input endpoint: keystrokes are received here, and control
 *         calls may be sent here too (the descriptor has full access).
 *   fd 1  the output endpoint: console output is sent here.  init grants
 *   fd 2  it ACCESS_WRITE | ACCESS_IPC_SEND | ACCESS_IPC_CALL |
 *         ACCESS_TRANSFER, so a control call is allowed as well.
 *
 * A control request is an IPC v2 CALL (ipc_call_v2) on one of those fds:
 *
 *   proto    CONSOLE_CTL_PROTO
 *   cap_fd   a shared-memory descriptor holding the request payload
 *   words[0] CONSOLE_OP_*
 *   words[1] payload length in bytes
 *   words[2] tcsetattr() action for CONSOLE_OP_SETATTR (TCSANOW,
 *            TCSADRAIN, TCSAFLUSH), 0 otherwise
 *   words[3] reserved, 0
 *
 * The payload is a struct termios (GETATTR/SETATTR), a struct winsize
 * (GETWINSZ/SETWINSZ) or an int process group id (GETPGRP/SETPGRP).  For
 * SET* the client fills it before the call; for GET* the server fills it
 * before replying.  The shared page must be at least words[1] bytes.
 *
 * Foreground process group (S3): GETPGRP/SETPGRP read and write the
 * tty's foreground group, the target of ISIG signals (VINTR -> SIGINT,
 * VQUIT -> SIGQUIT, VSUSP -> SIGTSTP) and of SIGWINCH on a real window
 * size change.  Sessions and controlling terminals are 04, so until then
 * there is exactly one implicit session containing every process and a
 * group is accepted when it exists (some process is in it).  PID 1's
 * group is always accepted; non-positive groups are -EINVAL and unknown
 * ones -EPERM.
 *
 * The reply reuses the request envelope in place (ipc_reply_v2):
 *
 *   words[0] 0 on success, or a negative errno
 *   words[1] payload length the server accepted (same as the request)
 *   words[2..3] reserved, 0
 *   cap_fd   -1
 *
 * Errors are the kernel's Linux errno numbers: -EINVAL for a malformed
 * request or unsupported flags, -ENOTTY for an unknown operation,
 * -EACCES/-EBADF when the fd is not a console endpoint.
 *
 * The protocol is additive: ordinary write(1, ...) console output and
 * read(0, ...) console input keep their existing message format, so old
 * clients are untouched.
 */

#define CONSOLE_CTL_PROTO 0x434f4e53u /* "CONS" */

#define CONSOLE_OP_GETATTR 1u
#define CONSOLE_OP_SETATTR 2u
#define CONSOLE_OP_GETWINSZ 3u
#define CONSOLE_OP_SETWINSZ 4u
#define CONSOLE_OP_GETPGRP 5u
#define CONSOLE_OP_SETPGRP 6u

/* Largest payload any operation carries (struct termios). */
#define CONSOLE_CTL_PAYLOAD_MAX sizeof(struct termios)

/* Fill a request envelope.  @shm_fd is transferred to the server. */
static inline void console_ctl_request(mupix_ipc_msg_t *msg, uint32_t op,
                                       uint32_t len, uint32_t action,
                                       int shm_fd)
{
    ipc_msg_init(msg, CONSOLE_CTL_PROTO);
    msg->cap_fd = shm_fd;
    msg->cap_rights = IPC_RIGHTS_SAME;
    msg->words[0] = op;
    msg->words[1] = len;
    msg->words[2] = action;
    msg->words[3] = 0;
}

/* Signed status carried in a reply's first word. */
static inline int32_t console_ctl_status(const mupix_ipc_msg_t *reply)
{
    return (int32_t)(uint32_t)reply->words[0];
}

static inline uint32_t console_ctl_reply_len(const mupix_ipc_msg_t *reply)
{
    return (uint32_t)reply->words[1];
}

/*
 * Map a control operation to the terminal ioctl the owning tty implements.
 * Both the client (ioctl) and the server (consrv) use this table, so the
 * request numbers and the server's switch cannot drift apart.
 * Returns 0 for an unknown operation.
 */
static inline unsigned console_op_request(uint32_t op, uint32_t action)
{
    switch (op)
    {
    case CONSOLE_OP_GETATTR:
        return TCGETS;
    case CONSOLE_OP_SETATTR:
        if (action == TCSADRAIN)
            return TCSETSW;
        if (action == TCSAFLUSH)
            return TCSETSF;
        return TCSETS;
    case CONSOLE_OP_GETWINSZ:
        return TIOCGWINSZ;
    case CONSOLE_OP_SETWINSZ:
        return TIOCSWINSZ;
    case CONSOLE_OP_GETPGRP:
        return TIOCGPGRP;
    case CONSOLE_OP_SETPGRP:
        return TIOCSPGRP;
    default:
        return 0;
    }
}

/*
 * fd-based terminal calls.  All return 0 on success, or -1 with errno set
 * (ENOTTY when fd does not reach a console endpoint).
 */
int tcgetattr(int fd, struct termios *tio);
int tcsetattr(int fd, int action, const struct termios *tio);

/* Foreground process group of the terminal behind fd (S3).  tcgetpgrp
 * returns the group or -1; tcsetpgrp returns 0 or -1 with errno (EINVAL
 * for a non-positive group, EPERM for one that does not exist). */
int tcgetpgrp(int fd);
int tcsetpgrp(int fd, int pgrp);

/*
 * Terminal ioctls: TCGETS, TCSETS, TCSETSW, TCSETSF, TIOCGWINSZ,
 * TIOCSWINSZ, TIOCGPGRP and TIOCSPGRP are forwarded to the owning console
 * tty; any other request fails with ENOTTY (there is no generic kernel
 * ioctl in MUPIX).
 */
int ioctl(int fd, unsigned long request, ...);

#endif /* _CONSOLE_H */
