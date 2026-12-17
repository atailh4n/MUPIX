// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/netclient.c
#include <netclient.h>

#include <errno.h>
#include <net_ipc.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Client side of the network-server protocol (net_ipc.h).
 *
 * One shared page is allocated and mapped on the first call, then its
 * handle travels with every request.  The server is a rendezvous:
 * send() returns once the server took the request, and the reply arrives
 * on the same endpoint.
 */

static int g_ep = -1;
static int g_page_fd = -1;
static uint8_t *g_page;

/* Reserve a free page, then map the object there (shm_map needs pages
 * that are unmapped and outside every VMA; there is no size query). */
static void *map_page(int fd)
{
    void *hint = mmap(0, NET_IPC_BUF_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, NET_IPC_BUF_SIZE) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

/* Open the network service once and keep it for the process lifetime. */
static int endpoint_get(void)
{
    if (g_ep < 0)
    {
        g_ep = service_open("net", ACCESS_READ | ACCESS_WRITE);
        if (g_ep < 0)
        {
            errno = ENODEV;
            return -1;
        }
    }
    return g_ep;
}

static int client_init(void)
{
    if (g_page)
        return 0;

    if (endpoint_get() < 0)
        return -1;

    g_page_fd = shm_create(NET_IPC_BUF_SIZE);
    if (g_page_fd < 0)
        return -1;

    g_page = map_page(g_page_fd);
    if (!g_page)
    {
        close(g_page_fd);
        g_page_fd = -1;
        return -1;
    }
    return 0;
}

/* One request/reply exchange carrying @cap (-1 for none). */
static int exchange(uintptr_t op, uintptr_t arg0, uintptr_t arg1,
                    uintptr_t arg2, int cap, uintptr_t rep[4])
{
    int reply_cap = -1;

    if (!g_page && client_init() < 0)
        return -1;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;
    if (send(g_ep, op, arg0, arg1, arg2, cap) < 0)
        return -1;
    if (recv(g_ep, rep, &reply_cap) < 0)
        return -1;
    if (reply_cap >= 0)
        close(reply_cap);
    return 0;
}

/* Translate the reply status into the libc convention. */
static int check_status(const uintptr_t rep[4])
{
    const intptr_t status = (intptr_t)rep[NET_REP_STATUS];

    if (status < 0)
    {
        errno = (int)-status;
        return -1;
    }
    return 0;
}

/*
 * Is a network server reachable?  Opens (and caches) the endpoint on first
 * use; the server's own replies still report whether it has a device.
 */
int netsrv_available(void)
{
    return endpoint_get() >= 0;
}

int netsrv_socket(int domain, int type)
{
    uintptr_t rep[4];

    if (exchange(NET_OP_SOCKET, (uintptr_t)domain, (uintptr_t)type, 0, -1,
                 rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;
    return (int)rep[NET_REP_VALUE0];
}

int netsrv_bind(int fd, uint16_t port)
{
    uintptr_t rep[4];

    if (exchange(NET_OP_BIND, (uintptr_t)fd, (uintptr_t)port, 0, -1, rep) < 0)
        return -1;
    return check_status(rep);
}

int netsrv_connect(int fd, uint32_t ip, uint16_t port)
{
    uintptr_t rep[4];

    if (exchange(NET_OP_CONNECT, (uintptr_t)fd, (uintptr_t)ip,
                 (uintptr_t)port, -1, rep) < 0)
        return -1;
    return check_status(rep);
}

int netsrv_send(int fd, const void *buf, size_t len)
{
    uintptr_t rep[4];

    if ((!buf && len) || len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }
    if (!g_page && client_init() < 0)
        return -1;
    if (len)
        memcpy(g_page, buf, len);
    if (exchange(NET_OP_SEND, (uintptr_t)fd, (uintptr_t)len, 0, g_page_fd,
                 rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;
    return (int)rep[NET_REP_VALUE0];
}

int netsrv_recv(int fd, void *buf, size_t len)
{
    uintptr_t rep[4];
    int n;

    if ((!buf && len) || len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }
    if (!g_page && client_init() < 0)
        return -1;
    if (exchange(NET_OP_RECV, (uintptr_t)fd, (uintptr_t)len, 0, g_page_fd,
                 rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;

    n = (int)rep[NET_REP_VALUE0];
    if (n < 0 || (size_t)n > len)
    {
        errno = EIO;
        return -1;
    }
    if (n)
        memcpy(buf, g_page, (size_t)n);
    return n;
}

int netsrv_sendto(uint32_t ip, uint16_t port, const void *buf, size_t len)
{
    uintptr_t rep[4];

    if ((!buf && len) || len > NET_IPC_MAX_DATAGRAM)
    {
        errno = EINVAL;
        return -1;
    }
    if (!g_page && client_init() < 0)
        return -1;
    if (len)
        memcpy(g_page, buf, len);
    if (exchange(NET_OP_SENDTO, (uintptr_t)ip, (uintptr_t)port,
                 (uintptr_t)len, g_page_fd, rep) < 0)
        return -1;
    return check_status(rep);
}

int netsrv_recvfrom(int fd, void *buf, size_t len, uint32_t *ip,
                    uint16_t *port)
{
    uintptr_t rep[4];
    const net_addr_t *addr;
    int n;

    if ((!buf && len) || len > NET_IPC_MAX_DATAGRAM)
    {
        errno = EINVAL;
        return -1;
    }
    if (!g_page && client_init() < 0)
        return -1;
    if (exchange(NET_OP_RECVFROM, (uintptr_t)fd, (uintptr_t)len, 0,
                 g_page_fd, rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;

    n = (int)rep[NET_REP_VALUE0];
    if (n < 0 || (size_t)n > len)
    {
        errno = EIO;
        return -1;
    }
    if (n)
        memcpy(buf, g_page, (size_t)n);

    addr = (const net_addr_t *)(const void *)(g_page + NET_IPC_ADDR_OFFSET);
    if (ip)
        *ip = addr->ip;
    if (port)
        *port = addr->port;
    return n;
}

int netsrv_close(int fd)
{
    uintptr_t rep[4];

    if (exchange(NET_OP_CLOSE, (uintptr_t)fd, 0, 0, -1, rep) < 0)
        return -1;
    return check_status(rep);
}

int netsrv_resolve(const char *name, uint32_t *ip)
{
    uintptr_t rep[4];
    size_t len;

    if (!name || !ip)
    {
        errno = EINVAL;
        return -1;
    }
    len = strlen(name) + 1;
    if (len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }

    if (!g_page && client_init() < 0)
        return -1;
    memcpy(g_page, name, len);

    if (exchange(NET_OP_RESOLVE, (uintptr_t)len, 0, 0, g_page_fd, rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;

    *ip = (uint32_t)rep[NET_REP_VALUE0];
    return 0;
}

int netsrv_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns)
{
    uintptr_t rep[4];

    if (exchange(NET_OP_PING, (uintptr_t)ip, (uintptr_t)seq, 0, -1, rep) < 0)
        return -1;
    if (check_status(rep) < 0)
        return -1;

    if (rtt_ns)
        *rtt_ns = (uint32_t)rep[NET_REP_VALUE0];
    return 0;
}
