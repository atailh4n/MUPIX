// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/procsrv/procsrv.c - the user-space process server.
 *
 * Turns the kernel's process primitives (kill 83, proc_list 84) into an IPC
 * service: process *management policy* lives here in ring 3 while the
 * kernel keeps the scheduler mechanics (task list, exit_requested, run
 * queues) that only it can touch safely.
 *
 * USAGE: procsrv <endpoint-fd> [ready-fd]
 *
 * The shell creates an endpoint, forks and execs this program with the
 * server-side end; the server publishes it as /services/proc and clients
 * discover it by name.  The ready pipe gets one 'R' once the endpoint is
 * served, the same handshake as blksrv/fssrv.
 *
 * PROTOCOL (libc/include/proc_ipc.h): request {op, arg0, arg1, arg2},
 * reply {status, value0, value1, 0}.  PROCLIST fills a client-owned shared
 * page (sent as the request capability) with an array of mupix_proc_info.
 */
#include <errno.h>
#include <proc_ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void *g_window;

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

/*
 * Reserve a free page once; each received capability is mapped there for
 * the duration of one request and unmapped afterwards.
 */
static int reserve_window(void)
{
    void *hint = mmap(0, PROC_IPC_BUF_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, PROC_IPC_BUF_SIZE) < 0)
        return -1;
    g_window = hint;
    return 0;
}

static uint8_t *map_capability(int cap)
{
    if (cap < 0 || !g_window)
        return 0;
    if (shm_map(cap, g_window, SHM_WRITABLE) < 0)
        return 0;
    return (uint8_t *)g_window;
}

static void unmap_capability(uint8_t *page)
{
    if (page)
        shm_unmap(page);
}

/*
 * PROCLIST: fill the client's page with the thread snapshot.  The page size
 * is not queryable (like the fs server's buffer), so the capacity comes from
 * the client and is capped at what one page can hold.
 */
static int do_list(uint8_t *buf, int cap)
{
    if (!buf)
        return -EINVAL;
    if (cap < 0)
        return -EINVAL;
    if (cap > PROC_IPC_MAX_ENTRIES)
        cap = PROC_IPC_MAX_ENTRIES;

    return proc_list((struct mupix_proc_info *)buf, cap);
}

/*
 * PROCINFO: the reply has two value words, so it reports the two facts a
 * caller cannot get from PROCLIST cheaply: the matching thread's scheduler
 * state and the process's uid.  A pid may name the process or any thread.
 */
static int do_info(int pid, uint32_t *state, uint32_t *uid)
{
    static mupix_proc_info_t rows[PROC_IPC_MAX_ENTRIES];
    int n = proc_list(rows, PROC_IPC_MAX_ENTRIES);

    if (n < 0)
        return -errno;

    for (int i = 0; i < n; i++)
    {
        if (rows[i].pid == pid || rows[i].tid == pid)
        {
            *state = rows[i].state;
            *uid = rows[i].uid;
            return 0;
        }
    }
    return -ESRCH;
}

static void handle_request(const uintptr_t msg[4], uint8_t *buf,
                           uintptr_t rep[4])
{
    const uintptr_t op = msg[PROC_REQ_OP];
    const uintptr_t arg0 = msg[PROC_REQ_ARG0];
    const uintptr_t arg1 = msg[PROC_REQ_ARG1];
    uint32_t value1 = 0;
    int rc;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;

    switch (op)
    {
    case PROC_OP_LIST:
        rc = do_list(buf, (int)arg0);
        if (rc >= 0)
        {
            rep[PROC_REP_VALUE0] = (uintptr_t)rc;
            rc = 0;
        }
        break;
    case PROC_OP_INFO:
    {
        uint32_t state = 0;
        uint32_t uid = 0;

        rc = do_info((int)arg0, &state, &uid);
        if (rc == 0)
        {
            rep[PROC_REP_VALUE0] = (uintptr_t)state;
            value1 = uid;
        }
        break;
    }
    case PROC_OP_KILL:
        rc = kill((int)arg0, (int)arg1) < 0 ? -errno : 0;
        break;
    default:
        rc = -EINVAL;
        break;
    }

    rep[PROC_REP_STATUS] = (uintptr_t)rc;
    rep[PROC_REP_VALUE1] = (uintptr_t)value1;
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

    if (reserve_window() < 0)
    {
        printf("procsrv: cannot reserve the shared-page window\n");
        return 1;
    }

    /*
     * Name the endpoint for clients: /services/proc.  A failure (non-root,
     * name already taken) is reported but the server keeps serving.
     */
    if (object_publish(ep, "proc") < 0)
        printf("procsrv: cannot publish /services/proc (errno %d)\n", errno);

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
        uint8_t *buf = 0;
        int cap = -1;

        /* Losing the endpoint means the shell (and every client) is gone. */
        if (recv(ep, msg, &cap) < 0)
            return 1;

        if (cap >= 0)
            buf = map_capability(cap);

        handle_request(msg, buf, rep);

        unmap_capability(buf);
        if (cap >= 0)
            close(cap);

        if (send(ep, rep[0], rep[1], rep[2], rep[3], -1) < 0)
            return 1;
    }
}
