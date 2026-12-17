// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stdlib.h>

#include "net.h"

/*
 * Userland helpers and the wrappers for the temporary network syscalls
 * (70 net_resolve, 71 net_ping).  The raw syscall wrapper applies the
 * usual errno translation, so these return -1 with errno set on failure.
 */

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
    return (int)syscall(70, (uintptr_t)name, (uintptr_t)ip_out, 0);
}

int net_ping(uint32_t ip, uint32_t seq, uint32_t *rtt_ns_out)
{
    return (int)syscall(71, (uintptr_t)ip, (uintptr_t)seq,
                        (uintptr_t)rtt_ns_out);
}

/* Experimental TCP client (syscalls 72..75), see libc/include/net.h. */
int net_connect(uint32_t ip, uint32_t port)
{
    return (int)syscall(72, (uintptr_t)ip, (uintptr_t)port, 0);
}

int net_send(const void *buf, uint32_t len)
{
    return (int)syscall(73, (uintptr_t)buf, (uintptr_t)len, 0);
}

int net_recv(void *buf, uint32_t max, uint32_t timeout_ticks)
{
    return (int)syscall(74, (uintptr_t)buf, (uintptr_t)max,
                        (uintptr_t)timeout_ticks);
}

int net_disconnect(void)
{
    return (int)syscall(75, 0, 0, 0);
}
