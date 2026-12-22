// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libc/console.c - fd-based terminal control (plan 00 T5).
 *
 * tcgetattr()/tcsetattr()/ioctl() are implemented entirely in userspace:
 * the console service owns the terminal state, so the call is an IPC v2
 * request to the console endpoint (see <console.h> for the wire format).
 * The payload travels through a one-page shared-memory object because a
 * struct termios does not fit in the four message words.
 *
 * No kernel ioctl exists in MUPIX; a request on an fd that is not a console
 * endpoint fails with ENOTTY instead of pretending to work.
 */
#include <console.h>
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CONSOLE_PAGE 4096u

/*
 * Reserve one free page for shm_map(): it insists on an address range that
 * is not mapped yet, so ask the VM for a page and give it back right away.
 * The address stays free until the shared object is mapped there.
 */
static void *console_reserve_page(void)
{
    void *hint = mmap(NULL, CONSOLE_PAGE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return NULL;
    if (munmap(hint, CONSOLE_PAGE) < 0)
        return NULL;
    return hint;
}

/* Operations whose payload the client sends to the server. */
static int console_op_set(uint32_t op)
{
    return op == CONSOLE_OP_SETATTR || op == CONSOLE_OP_SETWINSZ ||
           op == CONSOLE_OP_SETPGRP;
}

/* Operations whose payload the server fills in for the client. */
static int console_op_get(uint32_t op)
{
    return op == CONSOLE_OP_GETATTR || op == CONSOLE_OP_GETWINSZ ||
           op == CONSOLE_OP_GETPGRP;
}

/*
 * One control round-trip.  @data is the in/out payload of @len bytes.
 * Returns 0, or -1 with errno set.
 */
static int console_ctl(int fd, uint32_t op, uint32_t action, void *data,
                       size_t len)
{
    mupix_ipc_msg_t msg;
    void           *win;
    int             shm_fd;
    int             rc;

    if (fd < 0 || !data || len == 0 || len > CONSOLE_CTL_PAYLOAD_MAX)
    {
        errno = EINVAL;
        return -1;
    }

    win = console_reserve_page();
    if (!win)
        return -1; /* errno from mmap/munmap */

    shm_fd = shm_create(CONSOLE_PAGE);
    if (shm_fd < 0)
        return -1;

    if (shm_map(shm_fd, win, SHM_WRITABLE) < 0)
    {
        close(shm_fd);
        return -1;
    }

    /* SET* carries the payload in; GET* leaves the page zeroed. */
    if (console_op_set(op))
        memcpy(win, data, len);

    console_ctl_request(&msg, op, (uint32_t)len, action, shm_fd);
    rc = ipc_call_v2(fd, &msg);

    if (rc == 0)
    {
        const int32_t status = console_ctl_status(&msg);

        if (status < 0)
        {
            errno = (int)-status;
            rc = -1;
        }
        else if (console_op_get(op))
        {
            memcpy(data, win, len);
        }
    }
    else if (errno == EBADF || errno == EACCES)
    {
        /* A descriptor that cannot reach the console is not a terminal. */
        errno = ENOTTY;
    }

    shm_unmap(win);
    close(shm_fd);
    return rc;
}

int tcgetattr(int fd, struct termios *tio)
{
    return console_ctl(fd, CONSOLE_OP_GETATTR, 0, tio, sizeof *tio);
}

int tcsetattr(int fd, int action, const struct termios *tio)
{
    if (action != TCSANOW && action != TCSADRAIN && action != TCSAFLUSH)
    {
        errno = EINVAL;
        return -1;
    }
    return console_ctl(fd, CONSOLE_OP_SETATTR, (uint32_t)action,
                       (void *)tio, sizeof *tio);
}

/* Foreground process group (S3); the payload is one int. */
int tcgetpgrp(int fd)
{
    int pgrp = 0;

    if (console_ctl(fd, CONSOLE_OP_GETPGRP, 0, &pgrp, sizeof pgrp) < 0)
        return -1;
    return pgrp;
}

int tcsetpgrp(int fd, int pgrp)
{
    return console_ctl(fd, CONSOLE_OP_SETPGRP, 0, &pgrp, sizeof pgrp);
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    void   *arg;
    int     rc;

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    switch (request)
    {
    case TCGETS:
        return console_ctl(fd, CONSOLE_OP_GETATTR, 0, arg,
                           sizeof(struct termios));
    case TCSETS:
        return console_ctl(fd, CONSOLE_OP_SETATTR, TCSANOW, arg,
                           sizeof(struct termios));
    case TCSETSW:
        return console_ctl(fd, CONSOLE_OP_SETATTR, TCSADRAIN, arg,
                           sizeof(struct termios));
    case TCSETSF:
        return console_ctl(fd, CONSOLE_OP_SETATTR, TCSAFLUSH, arg,
                           sizeof(struct termios));
    case TIOCGWINSZ:
        rc = console_ctl(fd, CONSOLE_OP_GETWINSZ, 0, arg,
                         sizeof(struct winsize));
        return rc;
    case TIOCSWINSZ:
        return console_ctl(fd, CONSOLE_OP_SETWINSZ, 0, arg,
                           sizeof(struct winsize));
    case TIOCGPGRP:
        return console_ctl(fd, CONSOLE_OP_GETPGRP, 0, arg, sizeof(int));
    case TIOCSPGRP:
        return console_ctl(fd, CONSOLE_OP_SETPGRP, 0, arg, sizeof(int));
    default:
        errno = ENOTTY;
        return -1;
    }
}
