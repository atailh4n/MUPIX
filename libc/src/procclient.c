// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/procclient.c
#include <proc_ipc.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Client library for the process server (proc_ipc.h).
 *
 * PROCLIST results travel through one shared page: the client creates the
 * object once, keeps it mapped for its lifetime and sends its handle as the
 * request capability.  KILL/PROCINFO need no page and send no capability.
 */

/* Reserve a free page, then map the object there (shm_map needs an
 * unmapped, page-aligned address outside every VMA). */
static void *map_page(int fd)
{
    void *hint = mmap(0, PROC_IPC_BUF_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, PROC_IPC_BUF_SIZE) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

int proc_client_init(proc_client_t *client, int ep)
{
    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->buf_fd = -1;

    client->buf_fd = shm_create(PROC_IPC_BUF_SIZE);
    if (client->buf_fd < 0)
        return -1;

    client->page = map_page(client->buf_fd);
    if (!client->page)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
        return -1;
    }

    return 0;
}

void proc_client_destroy(proc_client_t *client)
{
    if (!client)
        return;

    if (client->page)
    {
        shm_unmap(client->page);
        client->page = 0;
    }
    if (client->buf_fd >= 0)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
    }
}

/*
 * One request/reply exchange carrying @cap (-1 for none).  Returns the
 * reply's value0 on success, or -1 with errno set from the reply status.
 */
static int proc_exchange(proc_client_t *client, uintptr_t op, uintptr_t arg0,
                         uintptr_t arg1, uintptr_t arg2, int cap,
                         uintptr_t *value1)
{
    uintptr_t rep[4];
    int reply_cap = -1;
    intptr_t status;

    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (value1)
        *value1 = 0;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;
    if (send(client->ep, op, arg0, arg1, arg2, cap) < 0)
        return -1;
    if (recv(client->ep, rep, &reply_cap) < 0)
        return -1;
    if (reply_cap >= 0)
        close(reply_cap);

    status = (intptr_t)rep[PROC_REP_STATUS];
    if (status < 0)
    {
        errno = (int)-status;
        return -1;
    }

    if (value1)
        *value1 = rep[PROC_REP_VALUE1];
    return (int)rep[PROC_REP_VALUE0];
}

int proc_client_list(proc_client_t *client, mupix_proc_info_t *out, int max)
{
    int n;

    if (!client || !client->page || !out || max < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (max > PROC_IPC_MAX_ENTRIES)
        max = PROC_IPC_MAX_ENTRIES;

    n = proc_exchange(client, PROC_OP_LIST, (uintptr_t)max, 0, 0,
                      client->buf_fd, 0);
    if (n < 0)
        return -1;
    if (n > max)
        n = max;

    memcpy(out, client->page, (size_t)n * sizeof(*out));
    return n;
}

int proc_client_info(proc_client_t *client, int pid, uint32_t *state,
                     uint32_t *uid)
{
    uintptr_t value1 = 0;
    int rc = proc_exchange(client, PROC_OP_INFO, (uintptr_t)pid, 0, 0, -1,
                           &value1);

    if (rc < 0)
        return -1;
    if (state)
        *state = (uint32_t)rc;
    if (uid)
        *uid = (uint32_t)value1;
    return 0;
}

int proc_client_kill(proc_client_t *client, int pid, int sig)
{
    return proc_exchange(client, PROC_OP_KILL, (uintptr_t)pid,
                         (uintptr_t)sig, 0, -1, 0) < 0 ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Default client, discovered by name                                  */
/* ------------------------------------------------------------------ */

/*
 * /services/proc is opened once and kept for the process lifetime; the
 * shared page is created only when a PROCLIST actually needs it.
 */
static int default_ep = -1;
static int default_ep_state; /* 0 = not tried, 1 = open, -1 = failed */
static proc_client_t default_client;
static int default_state; /* 0 = not tried, 1 = ready, -1 = failed */

static int default_ep_get(void)
{
    if (default_ep_state == 0)
    {
        default_ep = service_open("proc", ACCESS_READ | ACCESS_WRITE);
        default_ep_state = default_ep >= 0 ? 1 : -1;
    }
    return default_ep_state == 1 ? default_ep : -1;
}

int proc_ipc_available(void)
{
    return default_ep_get() >= 0;
}

static proc_client_t *default_client_get(void)
{
    if (default_ep_get() < 0)
        return 0;
    if (default_state == 0)
        default_state =
            proc_client_init(&default_client, default_ep) == 0 ? 1 : -1;
    return default_state == 1 ? &default_client : 0;
}

int proc_list_client(mupix_proc_info_t *out, int max)
{
    proc_client_t *client = default_client_get();

    if (!client)
    {
        errno = ENODEV;
        return -1;
    }
    return proc_client_list(client, out, max);
}

int proc_info_client(int pid, uint32_t *state, uint32_t *uid)
{
    proc_client_t *client = default_client_get();

    if (!client)
    {
        errno = ENODEV;
        return -1;
    }
    return proc_client_info(client, pid, state, uid);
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
