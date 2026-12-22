// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/procsrv/procsrv.c - the user-space process server.
 *
 * Wraps the kernel's kill primitive (83) into an IPC service: process
 * *management policy* lives here in ring 3 while the kernel keeps the
 * scheduler mechanics (task list, exit_requested, run queues) that only it
 * can touch safely.
 *
 * Process INFORMATION is not served here: clients use the kernel's
 * SYS_QUERY directly (libc/include/query.h), so the kernel checks the
 * client's own credential instead of the server's.
 *
 * USAGE: procsrv <endpoint-fd> [ready-fd]
 *
 * Init publishes the client endpoint after the ready pipe signals R.
 *
 * PROTOCOL (libc/include/proc_ipc.h): request {op, arg0, arg1, arg2},
 * reply {status, value0, value1, 0}.
 */
#include <errno.h>
#include <proc_ipc.h>
#include <ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

/* Parse a small non-negative decimal argument. */
static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

static void handle_request(const uintptr_t msg[4], uintptr_t rep[4])
{
    const uintptr_t op = msg[PROC_REQ_OP];
    const uintptr_t arg0 = msg[PROC_REQ_ARG0];
    const uintptr_t arg1 = msg[PROC_REQ_ARG1];
    int rc;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;

    switch (op)
    {
    case PROC_OP_KILL:
        rc = kill((int)arg0, (int)arg1) < 0 ? -errno : 0;
        break;
    default:
        rc = -EINVAL;
        break;
    }

    rep[PROC_REP_STATUS] = (uintptr_t)rc;
}

int main(int argc, char **argv)
{
    int ep;
    int ready_fd = -1;

    if (argc < 2)
    {
        write(2, "procsrv: usage: procsrv <endpoint-fd> [ready-fd]\n", 49);
        return 1;
    }

    ep = parse_fd(argv[1]);
    ready_fd = argc > 2 ? parse_fd(argv[2]) : -1;
    if (ep < 0 || (argc > 2 && ready_fd < 0))
    {
        write(2, "procsrv: bad endpoint fd\n", 25);
        return 1;
    }

    if (ready_fd >= 0)
    {
        const char ready = 'R';

        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    for (;;)
    {
        uintptr_t msg[4];
        uintptr_t rep[4] = { 0, 0, 0, 0 };
        mupix_ipc_msg_t req, response;

        ipc_msg_init(&req, 0);
        if (ipc_recv_v2(ep, &req) < 0)
            return 1;
        for (int i = 0; i < 4; i++)
            msg[i] = (uintptr_t)req.words[i];

        /* Information endpoints are gone; a stray capability is closed. */
        if (req.cap_fd >= 0)
            close(req.cap_fd);

        if (req.proto == PROC_IPC_PROTO)
            handle_request(msg, rep);
        else
            rep[PROC_REP_STATUS] = (uintptr_t)-EINVAL;

        ipc_msg_init(&response, PROC_IPC_PROTO);
        for (int i = 0; i < 4; i++)
            response.words[i] = rep[i];
        (void)ipc_reply_v2(&response); /* a timed-out client may be gone */
    }
}
