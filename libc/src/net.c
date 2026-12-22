// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <net.h>
#include <net_ipc.h>
#include <netclient.h>
#include <stdint.h>

/*
 * Userland network convenience wrappers (MUPIX 0.9-D).
 *
 * All networking operations go exclusively through the ring-3 network server
 * (/services/net over IPC v2 via netclient.c).  No kernel network syscalls
 * remain.
 */

static int g_tcp_sock = -1;

int net_aton(const char *s, uint32_t *ip_out)
{
    uint32_t ip = 0;
    int parts = 0;

    if (!s || !ip_out)
        return -1;

    while (parts < 4)
    {
        uint32_t v = 0;
        int digits = 0;

        while (*s >= '0' && *s <= '9')
        {
            v = v * 10 + (uint32_t)(*s - '0');
            if (v > 255 || ++digits > 3)
                return -1;
            s++;
        }
        if (digits == 0)
            return -1;

        ip = (ip << 8) | v;
        parts++;
        if (parts < 4)
        {
            if (*s != '.')
                return -1;
            s++;
        }
    }

    if (*s != '\0')
        return -1;
    *ip_out = ip;
    return 0;
}

const char *net_ntoa(uint32_t ip, char *buf)
{
    int k = 0;

    if (!buf)
        return buf;

    for (int shift = 24; shift >= 0; shift -= 8)
    {
        unsigned v = (ip >> shift) & 0xffu;
        char tmp[3];
        int n = 0;

        do
        {
            tmp[n++] = (char)('0' + v % 10);
            v /= 10;
        } while (v);
        while (n > 0)
            buf[k++] = tmp[--n];
        if (shift)
            buf[k++] = '.';
    }
    buf[k] = '\0';
    return buf;
}

int net_resolve(const char *name, uint32_t *ip_out)
{
    return netsrv_resolve(name, ip_out);
}

int net_ping(uint32_t ip, uint32_t seq, uint32_t *rtt_ns_out)
{
    return netsrv_ping(ip, (uint16_t)seq, rtt_ns_out);
}

int net_connect(uint32_t ip, uint32_t port)
{
    if (port == 0 || port > 65535u)
    {
        errno = EINVAL;
        return -1;
    }
    if (g_tcp_sock > 0)
    {
        (void)netsrv_close(g_tcp_sock);
        g_tcp_sock = -1;
    }

    const int fd = netsrv_socket(NET_AF_INET, NET_SOCK_STREAM);
    if (fd < 0)
        return -1;

    if (netsrv_connect(fd, ip, (uint16_t)port) < 0)
    {
        const int err = errno;
        (void)netsrv_close(fd);
        errno = err;
        return -1;
    }

    g_tcp_sock = fd;
    return 0;
}

int net_send(const void *buf, uint32_t len)
{
    if (g_tcp_sock <= 0)
    {
        errno = ENOTCONN;
        return -1;
    }
    if (!buf && len > 0)
    {
        errno = EINVAL;
        return -1;
    }

    const uint8_t *p = (const uint8_t *)buf;
    uint32_t sent = 0;

    while (sent < len)
    {
        uint32_t chunk = len - sent;
        if (chunk > NET_IPC_MAX_DATA)
            chunk = NET_IPC_MAX_DATA;
        const int n = netsrv_send(g_tcp_sock, p + sent, chunk);
        if (n < 0)
        {
            if (errno == EPIPE || errno == ENODEV || errno == EBADF)
                g_tcp_sock = -1;
            return sent > 0 ? (int)sent : -1;
        }
        if (n == 0)
            break;
        sent += (uint32_t)n;
    }
    return (int)sent;
}

int net_recv(void *buf, uint32_t max, uint32_t timeout_ticks)
{
    if (g_tcp_sock <= 0)
    {
        errno = ENOTCONN;
        return -1;
    }
    if (!buf && max > 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (max > NET_IPC_MAX_DATA)
        max = NET_IPC_MAX_DATA;

    const int n = netsrv_recv_timeout(g_tcp_sock, buf, max, timeout_ticks);
    if (n < 0 && (errno == EPIPE || errno == ENODEV || errno == EBADF))
        g_tcp_sock = -1;
    return n;
}

int net_disconnect(void)
{
    if (g_tcp_sock > 0)
    {
        const int fd = g_tcp_sock;
        g_tcp_sock = -1;
        (void)netsrv_close(fd);
    }
    return 0;
}
