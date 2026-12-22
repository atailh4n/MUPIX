// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/netclient.c
#include <netclient.h>

#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <net_ipc.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * IPC v2 client side of the userspace network server (net_ipc.h, MUPIX 0.9-D).
 *
 * Uses ipc_call_v2 with bounded deadlines so concurrent clients never
 * interleave replies and a stalled or crashed server produces -ETIMEDOUT /
 * -EPIPE cleanly.  Internal fds carry FD_CLOEXEC so execve() never leaks
 * them into unrelated children.
 */

#define NETCLIENT_FAST_TIMEOUT_NS (5000ULL * 1000000ULL)
#define NETCLIENT_IO_TIMEOUT_NS   (15000ULL * 1000000ULL)

#ifdef MUPIX_NETCLIENT_HOST_TEST
#ifndef ACCESS_READ
#define ACCESS_READ  (1u << 0)
#endif
#ifndef ACCESS_WRITE
#define ACCESS_WRITE (1u << 1)
#endif
extern int mupix_netclient_test_open(void);
extern int mupix_netclient_test_call(int ep, mupix_ipc_msg_t *msg,
                                     uint8_t *page);
extern void mupix_netclient_test_close(int ep);
static uint8_t g_test_page[NET_IPC_BUF_SIZE];
#endif

static int g_ep = -1;
static int g_page_fd = -1;
static uint8_t *g_page;
static uint32_t g_server_gen;

#ifndef MUPIX_NETCLIENT_HOST_TEST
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
#endif

void netsrv_reset(void)
{
#ifdef MUPIX_NETCLIENT_HOST_TEST
    if (g_ep >= 0)
        mupix_netclient_test_close(g_ep);
    g_ep = -1;
    g_page_fd = -1;
    g_page = 0;
    g_server_gen = 0;
#else
    if (g_page)
    {
        (void)shm_unmap(g_page);
        g_page = 0;
    }
    if (g_page_fd >= 0)
    {
        close(g_page_fd);
        g_page_fd = -1;
    }
    if (g_ep >= 0)
    {
        close(g_ep);
        g_ep = -1;
    }
    g_server_gen = 0;
#endif
}

static int endpoint_get(void)
{
    if (g_ep >= 0)
        return g_ep;

#ifdef MUPIX_NETCLIENT_HOST_TEST
    g_ep = mupix_netclient_test_open();
    if (g_ep < 0)
    {
        errno = ENODEV;
        return -1;
    }
    return g_ep;
#else
    g_ep = service_open("net", ACCESS_IPC_CALL);
    if (g_ep < 0)
    {
        errno = ENODEV;
        return -1;
    }
    (void)fcntl(g_ep, F_SETFD, FD_CLOEXEC);
    return g_ep;
#endif
}

static int client_init(void)
{
    if (g_page && g_ep >= 0)
        return 0;

    if (endpoint_get() < 0)
        return -1;

#ifdef MUPIX_NETCLIENT_HOST_TEST
    g_page = g_test_page;
    g_page_fd = 1;
    return 0;
#else
    if (!g_page)
    {
        g_page_fd = shm_create(NET_IPC_BUF_SIZE);
        if (g_page_fd < 0)
        {
            close(g_ep);
            g_ep = -1;
            return -1;
        }
        (void)fcntl(g_page_fd, F_SETFD, FD_CLOEXEC);

        g_page = map_page(g_page_fd);
        if (!g_page)
        {
            close(g_page_fd);
            g_page_fd = -1;
            close(g_ep);
            g_ep = -1;
            return -1;
        }
    }
    return 0;
#endif
}

static int call_server(mupix_ipc_msg_t *msg, uint64_t timeout_ns)
{
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;

    msg->deadline_ns = timeout_ns;
    errno = 0;

#ifdef MUPIX_NETCLIENT_HOST_TEST
    if (mupix_netclient_test_call(g_ep, msg, g_page) < 0)
    {
        const int err = errno ? errno : EIO;
        if (err == EPIPE || err == EBADF)
            netsrv_reset();
        errno = err;
        return -1;
    }
#else
    if (ipc_call_v2(g_ep, msg) < 0)
    {
        const int err = errno ? errno : EIO;
        if (err == EPIPE || err == EBADF)
            netsrv_reset();
        errno = err;
        return -1;
    }
    if (msg->cap_fd >= 0)
    {
        close(msg->cap_fd);
        msg->cap_fd = -1;
    }
#endif

    if (msg->proto != NET_SVC_IPC_PROTO)
    {
        errno = EIO;
        return -1;
    }

    const int64_t status = (int64_t)msg->words[0];
    if (status < 0)
    {
        errno = (int)(-status);
        return -1;
    }
    return 0;
}

int netsrv_available(void)
{
    return endpoint_get() >= 0;
}

int netsrv_info(uint32_t *ip, uint32_t *netmask, uint32_t *gateway,
                uint32_t *dev_id, uint32_t *flags)
{
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_INFO, 0u);

    if (call_server(&m, NETCLIENT_FAST_TIMEOUT_NS) < 0)
        return -1;

    const uint32_t sgen = (uint32_t)(m.words[2] >> 32);
    if (sgen != 0)
        g_server_gen = sgen;
    if (ip)
        *ip = (uint32_t)(m.words[1] & 0xFFFFFFFFu);
    if (netmask)
        *netmask = (uint32_t)(m.words[1] >> 32);
    if (gateway)
        *gateway = (uint32_t)(m.words[2] & 0xFFFFFFFFu);
    if (flags)
        *flags = (uint32_t)(m.words[3] & 0xFFFFFFFFu);
    if (dev_id)
        *dev_id = (uint32_t)(m.words[3] >> 32);
    return 0;
}

int netsrv_socket(int domain, int type)
{
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_SOCKET, 0u);
    m.words[1] = (uint64_t)(uint32_t)domain | ((uint64_t)(uint32_t)type << 32);

    if (call_server(&m, NETCLIENT_FAST_TIMEOUT_NS) < 0)
        return -1;

    const uint32_t handle = (uint32_t)(m.words[1] & 0xFFFFFFFFu);
    const uint32_t sgen = (uint32_t)(m.words[1] >> 32);
    if (sgen != 0)
        g_server_gen = sgen;
    return (int)handle;
}

int netsrv_bind(int fd, uint16_t port)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_BIND, (uint32_t)fd);
    m.words[1] = (uint64_t)port;
    m.words[3] = (uint64_t)g_server_gen;
    return call_server(&m, NETCLIENT_FAST_TIMEOUT_NS);
}

int netsrv_connect(int fd, uint32_t ip, uint16_t port)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_CONNECT, (uint32_t)fd);
    m.words[1] = net_ipc_pack_ip_port(ip, port);
    m.words[3] = (uint64_t)g_server_gen;
    return call_server(&m, NETCLIENT_IO_TIMEOUT_NS);
}

int netsrv_send(int fd, const void *buf, size_t len)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }
    if ((!buf && len) || len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;
    if (len)
        memcpy(g_page, buf, len);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_SEND, (uint32_t)fd);
    m.words[1] = (uint64_t)len;
    m.words[3] = (uint64_t)g_server_gen;
    m.cap_fd = g_page_fd;
    m.cap_rights = ACCESS_READ;

    if (call_server(&m, NETCLIENT_IO_TIMEOUT_NS) < 0)
        return -1;
    return (int)(uint32_t)m.words[1];
}

int netsrv_recv_timeout(int fd, void *buf, size_t len, uint32_t timeout_ticks)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }
    if ((!buf && len) || len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;

    uint64_t deadline = NETCLIENT_IO_TIMEOUT_NS;
    if (timeout_ticks > 0)
    {
        const uint64_t want_ns =
            (uint64_t)timeout_ticks * 10000000ULL + 5000ULL * 1000000ULL;
        if (want_ns > deadline)
            deadline = want_ns;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_RECV, (uint32_t)fd);
    m.words[1] = (uint64_t)len | ((uint64_t)timeout_ticks << 32);
    m.words[3] = (uint64_t)g_server_gen;
    m.cap_fd = g_page_fd;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;

    if (call_server(&m, deadline) < 0)
        return -1;

    const int n = (int)(uint32_t)m.words[1];
    if (n < 0 || (size_t)n > len)
    {
        errno = EIO;
        return -1;
    }
    if (n > 0)
        memcpy(buf, g_page, (size_t)n);
    return n;
}

int netsrv_recv(int fd, void *buf, size_t len)
{
    return netsrv_recv_timeout(fd, buf, len, 1000u);
}

int netsrv_sendto_fd(int fd, uint32_t ip, uint16_t port, const void *buf,
                     size_t len)
{
    if (fd < 0)
    {
        errno = EBADF;
        return -1;
    }
    if ((!buf && len) || len > NET_IPC_MAX_DATAGRAM)
    {
        errno = EINVAL;
        return -1;
    }
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;
    if (len)
        memcpy(g_page, buf, len);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_SENDTO, (uint32_t)fd);
    m.words[1] = net_ipc_pack_ip_port(ip, port);
    m.words[2] = (uint64_t)len;
    m.words[3] = (uint64_t)g_server_gen;
    m.cap_fd = g_page_fd;
    m.cap_rights = ACCESS_READ;

    return call_server(&m, NETCLIENT_IO_TIMEOUT_NS);
}

int netsrv_sendto(uint32_t ip, uint16_t port, const void *buf, size_t len)
{
    return netsrv_sendto_fd(0, ip, port, buf, len);
}

int netsrv_recvfrom_timeout(int fd, void *buf, size_t len,
                            uint32_t timeout_ticks, uint32_t *ip,
                            uint16_t *port)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }
    if ((!buf && len) || len > NET_IPC_MAX_DATAGRAM)
    {
        errno = EINVAL;
        return -1;
    }
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;

    uint64_t deadline = NETCLIENT_IO_TIMEOUT_NS;
    if (timeout_ticks > 0)
    {
        const uint64_t want_ns =
            (uint64_t)timeout_ticks * 10000000ULL + 5000ULL * 1000000ULL;
        if (want_ns > deadline)
            deadline = want_ns;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_RECVFROM, (uint32_t)fd);
    m.words[1] = (uint64_t)len | ((uint64_t)timeout_ticks << 32);
    m.words[3] = (uint64_t)g_server_gen;
    m.cap_fd = g_page_fd;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;

    if (call_server(&m, deadline) < 0)
        return -1;

    const int n = (int)(uint32_t)m.words[1];
    if (n < 0 || (size_t)n > len)
    {
        errno = EIO;
        return -1;
    }
    if (n > 0)
        memcpy(buf, g_page, (size_t)n);

    if (ip)
        *ip = net_ipc_unpack_ip(m.words[2]);
    if (port)
        *port = net_ipc_unpack_port(m.words[2]);
    return n;
}

int netsrv_recvfrom(int fd, void *buf, size_t len, uint32_t *ip,
                    uint16_t *port)
{
    return netsrv_recvfrom_timeout(fd, buf, len, 1000u, ip, port);
}

int netsrv_close(int fd)
{
    if (fd <= 0)
    {
        errno = EBADF;
        return -1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_CLOSE, (uint32_t)fd);
    m.words[3] = (uint64_t)g_server_gen;
    return call_server(&m, NETCLIENT_FAST_TIMEOUT_NS);
}

int netsrv_resolve_at(const char *name, uint32_t dns_ip, uint16_t dns_port,
                      uint32_t *ip)
{
    if (!name || !ip)
    {
        errno = EINVAL;
        return -1;
    }
    const size_t len = strlen(name) + 1u;
    if (len < 2u || len > NET_IPC_MAX_DATA)
    {
        errno = EINVAL;
        return -1;
    }
    if ((!g_page || g_ep < 0) && client_init() < 0)
        return -1;

    memcpy(g_page, name, len);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_RESOLVE, 0u);
    m.words[1] = (uint64_t)len;
    m.words[2] = net_ipc_pack_ip_port(dns_ip, dns_port);
    m.cap_fd = g_page_fd;
    m.cap_rights = ACCESS_READ;

    if (call_server(&m, NETCLIENT_IO_TIMEOUT_NS) < 0)
        return -1;

    *ip = (uint32_t)m.words[1];
    return 0;
}

int netsrv_resolve(const char *name, uint32_t *ip)
{
    return netsrv_resolve_at(name, 0u, 0u, ip);
}

int netsrv_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns)
{
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_SVC_IPC_PROTO);
    m.words[0] = net_ipc_pack_w0(NET_OP_PING, 0u);
    m.words[1] = net_ipc_pack_ip_port(ip, seq);

    if (call_server(&m, NETCLIENT_IO_TIMEOUT_NS) < 0)
        return -1;

    if (rtt_ns)
        *rtt_ns = (uint32_t)m.words[1];
    return 0;
}
