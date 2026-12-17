// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/nettest/nettest.c - network server smoke test.
 *
 * Three checks, each PASS/FAIL:
 *
 *   RESOLVE  google.com through DNS
 *   PING     10.0.2.2, three ICMP echoes
 *   TCP      connect to 10.0.2.2:8000 and GET /hello.txt
 *
 * When a network server is reachable (/services/net) every check goes
 * through netsrv over IPC (libc/include/netclient.h).  Without
 * one - i386, where the virtio-pci transport cannot be driven from ring 3,
 * or a boot where netsrv failed - the same checks use the kernel's
 * temporary net_*() syscalls instead, so the program still reports the
 * state of the kernel stack.
 *
 * The HTTP peer is a host python http.server forwarded by QEMU user-mode
 * networking to 10.0.2.2; see scripts/run_nettest.sh.
 */
#include <errno.h>
#include <net.h>
#include <net_ipc.h>
#include <netclient.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define HTTP_TIMEOUT_TICKS 1000 /* 10 s at the 100 Hz tick */
#define HTTP_CHUNK 512
#define HTTP_MAX (4 * HTTP_CHUNK)

/* Host-order IPv4, the NET_IP4 convention without the kernel header. */
#define IP4(a, b, c, d)                                                        \
    ((((uint32_t)(a) & 0xffu) << 24) | (((uint32_t)(b) & 0xffu) << 16) |       \
     (((uint32_t)(c) & 0xffu) << 8) | ((uint32_t)(d) & 0xffu))

static int failures;
static int server_mode;
static int http_fd = -1;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

/* No strstr in the in-tree libc. */
static int contains(const char *haystack, const char *needle)
{
    const size_t n = strlen(needle);

    for (; *haystack; haystack++)
        if (memcmp(haystack, needle, n) == 0)
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* One API, two implementations: the server or the kernel syscalls      */
/* ------------------------------------------------------------------ */

static int do_resolve(const char *name, uint32_t *ip)
{
    return server_mode ? netsrv_resolve(name, ip) : net_resolve(name, ip);
}

static int do_ping(uint32_t ip, uint16_t seq, uint32_t *rtt)
{
    return server_mode ? netsrv_ping(ip, seq, rtt) : net_ping(ip, seq, rtt);
}

static int do_connect(uint32_t ip, uint16_t port)
{
    if (!server_mode)
        return net_connect(ip, port);

    http_fd = netsrv_socket(NET_AF_INET, NET_SOCK_STREAM);
    if (http_fd < 0)
        return -1;
    if (netsrv_connect(http_fd, ip, port) < 0)
    {
        netsrv_close(http_fd);
        http_fd = -1;
        return -1;
    }
    return 0;
}

static int do_send(const void *buf, size_t len)
{
    return server_mode ? netsrv_send(http_fd, buf, len)
                       : net_send(buf, (uint32_t)len);
}

static int do_recv(void *buf, size_t len)
{
    return server_mode
               ? netsrv_recv(http_fd, buf, len)
               : net_recv(buf, (uint32_t)len, HTTP_TIMEOUT_TICKS);
}

static void do_disconnect(void)
{
    if (server_mode)
    {
        if (http_fd >= 0)
            netsrv_close(http_fd);
        http_fd = -1;
    }
    else
    {
        net_disconnect();
    }
}

/* ------------------------------------------------------------------ */

int main(void)
{
    char ipbuf[16];
    uint32_t ip = 0;

    server_mode = netsrv_available();
    printf("nettest: network server %s\n",
           server_mode ? "(ring 3)" : "absent: kernel stack fallback");

    /* 1. DNS. */
    if (do_resolve("google.com", &ip) == 0 && ip != 0)
    {
        printf("      google.com = %s\n", net_ntoa(ip, ipbuf));
        check(1, "RESOLVE google.com");
    }
    else
    {
        printf("      resolve error %d\n", errno);
        check(0, "RESOLVE google.com");
    }

    /* 2. ICMP echo to the QEMU user-net gateway, three replies. */
    {
        const uint32_t gw = IP4(10, 0, 2, 2);
        int replies = 0;

        for (uint16_t seq = 1; seq <= 3; seq++)
        {
            uint32_t rtt = 0;

            if (do_ping(gw, seq, &rtt) == 0)
            {
                replies++;
                printf("      reply from %s: seq=%d time=%d us\n",
                       net_ntoa(gw, ipbuf), seq, (int)(rtt / 1000u));
            }
            else
            {
                printf("      request timeout for seq=%d\n", seq);
            }
        }
        check(replies == 3, "PING 10.0.2.2 (3 replies)");
    }

    /* 3. TCP connect + one HTTP/1.0 request. */
    if (do_connect(IP4(10, 0, 2, 2), 8000) == 0)
    {
        static const char request[] = "GET /hello.txt HTTP/1.0\r\n\r\n";
        char response[HTTP_MAX + 1];
        int total = 0;

        check(do_send(request, sizeof(request) - 1) ==
                  (int)(sizeof(request) - 1),
              "TCP SEND of the HTTP request");

        while (total < HTTP_MAX)
        {
            int n = do_recv(response + total, (size_t)(HTTP_MAX - total));

            if (n <= 0)
                break;
            total += n;
        }
        response[total] = '\0';

        if (total > 0)
            printf("---- HTTP response ----\n%s\n-----------------------\n",
                   response);
        check(total > 0 && contains(response, "200") &&
                  contains(response, "hello"),
              "TCP CONNECT + HTTP GET 10.0.2.2:8000");
        do_disconnect();
    }
    else
    {
        printf("      connect error %d\n", errno);
        check(0, "TCP CONNECT + HTTP GET 10.0.2.2:8000");
    }

    printf("nettest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS",
           failures);
    return failures ? 1 : 0;
}
