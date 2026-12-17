// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "displib.h"

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

#include "disp_protocol.h"

/*
 * Display server client library (see displib.h).
 *
 * CONNECT transfers the client's reply endpoint as the message capability;
 * the server answers on it with SURFACE, whose capability is the surface
 * shm descriptor.  The reply endpoint is one-shot, so it is closed once the
 * answer arrives.
 */

int disp_connect(int srv_fd, int *surface_fd)
{
    uintptr_t msg[4];
    int cap = -1;
    int ep;

    if (!surface_fd)
    {
        errno = EINVAL;
        return -1;
    }

    ep = endpoint_create();
    if (ep < 0)
        return -1;

    if (send(srv_fd, DISP_MSG_CONNECT, 0, 0, 0, ep) < 0)
    {
        close(ep);
        return -1;
    }

    if (recv(ep, msg, &cap) < 0 || msg[0] != DISP_MSG_SURFACE || cap < 0)
    {
        close(ep);
        errno = EINVAL;
        return -1;
    }

    /* The endpoint delivered its single answer; the server is done with it. */
    close(ep);

    *surface_fd = cap;
    return 0;
}

int disp_damage(int srv_fd, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return 0;

    return send(srv_fd, DISP_MSG_DAMAGE, (uintptr_t)x, (uintptr_t)y,
                disp_pack_size((uint32_t)w, (uint32_t)h), -1) < 0
               ? -1
               : 0;
}

int disp_exit(int srv_fd)
{
    return send(srv_fd, DISP_MSG_EXIT, 0, 0, 0, -1) < 0 ? -1 : 0;
}
