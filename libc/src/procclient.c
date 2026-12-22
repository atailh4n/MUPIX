// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/procclient.c
#include <proc_ipc.h>
#include <ipc.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

/*
 * Client library for the process server (proc_ipc.h).
 *
 * The server only carries the kill policy now: process information is the
 * kernel's SYS_QUERY, which checks the caller's own credential.
 */

int proc_client_init(proc_client_t *client, int ep)
{
    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    return 0;
}

void proc_client_destroy(proc_client_t *client)
{
    if (!client)
        return;

    client->ep = -1;
}

/*
 * One request/reply exchange.  Returns the reply's value0 on success, or
 * -1 with errno set from the reply status.
 */
static int proc_exchange(proc_client_t *client, uintptr_t op, uintptr_t arg0,
                         uintptr_t arg1, uintptr_t arg2)
{
    mupix_ipc_msg_t m;
    intptr_t status;

    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    ipc_msg_init(&m, PROC_IPC_PROTO);
    m.words[0] = op;
    m.words[1] = arg0;
    m.words[2] = arg1;
    m.words[3] = arg2;
    m.deadline_ns = 2000000000ULL;
    m.cap_fd = -1;
    if (ipc_call_v2(client->ep, &m) < 0)
        return -1;
    if (m.cap_fd >= 0)
        close(m.cap_fd);
    if (m.proto != PROC_IPC_PROTO)
    {
        errno = EIO;
        return -1;
    }
    status = (intptr_t)m.words[PROC_REP_STATUS];
    if (status < 0)
    {
        errno = (int)-status;
        return -1;
    }
    return (int)m.words[PROC_REP_VALUE0];
}

int proc_client_kill(proc_client_t *client, int pid, int sig)
{
    return proc_exchange(client, PROC_OP_KILL, (uintptr_t)pid,
                         (uintptr_t)sig, 0) < 0 ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Default client, discovered by name                                  */
/* ------------------------------------------------------------------ */

/* Reconnect only on a new request. Never replay a possibly delivered kill. */
static int default_ep = -1;
static proc_client_t default_client;
static int default_ready;

static int default_ep_get(void)
{
    if (default_ep >= 0 && fcntl(default_ep, F_ENDPOINT_STATUS, 0) < 0)
    {
        if (default_ready)
            proc_client_destroy(&default_client);
        default_ready = 0;
        close(default_ep);
        default_ep = -1;
    }
    if (default_ep < 0)
    {
        default_ep = service_open("proc", ACCESS_IPC_CALL);
        if (default_ep >= 0)
            fcntl(default_ep, F_SETFD, FD_CLOEXEC);
    }
    return default_ep;
}

int proc_ipc_available(void)
{
    return default_ep_get() >= 0;
}

static proc_client_t *default_client_get(void)
{
    if (default_ep_get() < 0)
        return 0;
    if (!default_ready)
    {
        if (proc_client_init(&default_client, default_ep) < 0)
            return 0;
        default_ready = 1;
    }
    return &default_client;
}

int proc_kill_client(int pid, int sig)
{
    proc_client_t *client = default_client_get();

    if (!client)
    {
        errno = ENODEV;
        return -1;
    }
    return proc_client_kill(client, pid, sig);
}
