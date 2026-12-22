// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/nettest/nettest.c - Userspace network server verification test
 * (MUPIX 0.9-D).
 *
 * Requires the ring-3 network server (/services/net over IPC v2).  There is
 * NO kernel fallback: if /services/net or a live NIC is absent, nettest fails.
 *
 * Checks (each PASS/FAIL):
 *   1. INFO     /services/net reports live IPv4 config and NIC up
 *   2. RESOLVE  DNS A lookup over UDP (supports local --dns IP:PORT)
 *   3. PING     3 ICMP echo replies from gateway (default 10.0.2.2)
 *   4. UDP      DGRAM socket BIND + SENDTO + RECVFROM echo (when --udp-port > 0)
 *   5. TCP      STREAM socket CONNECT + SEND + RECV HTTP/1.0 GET /hello.txt
 *
 * Usage:
 *   nettest [--dns IP:PORT] [--host NAME] [--expect-ip IP]
 *           [--gateway IP] [--http-port PORT] [--udp-port PORT]
 */
#include <errno.h>
#include <net.h>
#include <net_ipc.h>
#include <netclient.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define HTTP_CHUNK 512
#define HTTP_MAX   (4 * HTTP_CHUNK)

#define IP4(a, b, c, d)                                                        \
    ((((uint32_t)(a) & 0xffu) << 24) | (((uint32_t)(b) & 0xffu) << 16) |       \
     (((uint32_t)(c) & 0xffu) << 8) | ((uint32_t)(d) & 0xffu))

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int contains(const char *haystack, const char *needle)
{
    const size_t n = strlen(needle);

    for (; *haystack; haystack++)
        if (memcmp(haystack, needle, n) == 0)
            return 1;
    return 0;
}

static int parse_u16(const char *s, uint16_t *out)
{
    uint32_t v = 0;
    if (!s || *s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 65535u)
            return -1;
        s++;
    }
    if (*s != '\0')
        return -1;
    *out = (uint16_t)v;
    return 0;
}

static int parse_ip_port(const char *s, uint32_t *ip_out, uint16_t *port_out)
{
    char buf[32];
    size_t colon = 0;
    const size_t len = strlen(s);

    while (colon < len && s[colon] != ':')
        colon++;
    if (colon == 0 || colon >= sizeof(buf))
        return -1;
    memcpy(buf, s, colon);
    buf[colon] = '\0';
    if (net_aton(buf, ip_out) != 0)
        return -1;
    if (colon == len)
    {
        *port_out = 53u;
        return 0;
    }
    return parse_u16(s + colon + 1u, port_out);
}

int main(int argc, char **argv)
{
    const char *dns_host = "google.com";
    uint32_t dns_ip = 0;
    uint16_t dns_port = 0;
    uint32_t expect_ip = 0;
    uint32_t gw_ip = IP4(10, 0, 2, 2);
    uint16_t http_port = 8000u;
    uint16_t udp_port = 0u;
    char ipbuf[16];

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--dns") == 0 && i + 1 < argc)
        {
            if (parse_ip_port(argv[++i], &dns_ip, &dns_port) != 0)
            {
                printf("nettest: bad --dns argument\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc)
        {
            dns_host = argv[++i];
        }
        else if (strcmp(argv[i], "--expect-ip") == 0 && i + 1 < argc)
        {
            if (net_aton(argv[++i], &expect_ip) != 0)
            {
                printf("nettest: bad --expect-ip argument\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--gateway") == 0 && i + 1 < argc)
        {
            if (net_aton(argv[++i], &gw_ip) != 0)
            {
                printf("nettest: bad --gateway argument\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--http-port") == 0 && i + 1 < argc)
        {
            if (parse_u16(argv[++i], &http_port) != 0 || http_port == 0)
            {
                printf("nettest: bad --http-port argument\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc)
        {
            if (parse_u16(argv[++i], &udp_port) != 0)
            {
                printf("nettest: bad --udp-port argument\n");
                return 2;
            }
        }
        else
        {
            printf("usage: nettest [--dns IP:PORT] [--host NAME] [--expect-ip IP] [--gateway IP] [--http-port PORT] [--udp-port PORT]\n");
            return 2;
        }
    }

    if (!netsrv_available())
    {
        printf("nettest: /services/net unavailable (errno %d)\n", errno);
        check(0, "userspace network server available");
        printf("nettest: FAIL (%d failure(s))\n", failures);
        return 1;
    }

    uint32_t local_ip = 0, local_mask = 0, local_gw = 0, dev_id = 0, flags = 0;
    const int info_ok =
        netsrv_info(&local_ip, &local_mask, &local_gw, &dev_id, &flags) == 0 &&
        (flags & NET_INFO_FLAG_NIC_UP) != 0;
    printf("nettest: network server (ring 3, %s, ip=%s, dev_id=%u)\n",
           (flags & NET_INFO_FLAG_NET_V2) ? "net.v2" : "direct",
           net_ntoa(local_ip, ipbuf), (unsigned)dev_id);
    check(info_ok, "INFO /services/net NIC active");
    if (!info_ok)
    {
        printf("nettest: FAIL (%d failure(s))\n", failures);
        return 1;
    }

    /* 1. DNS A lookup over UDP. */
    {
        uint32_t ip = 0;
        const int rc = (dns_ip != 0)
                           ? netsrv_resolve_at(dns_host, dns_ip, dns_port, &ip)
                           : netsrv_resolve(dns_host, &ip);
        const int ok = (rc == 0 && ip != 0 &&
                        (expect_ip == 0 || ip == expect_ip));
        if (rc == 0)
            printf("      %s = %s\n", dns_host, net_ntoa(ip, ipbuf));
        else
            printf("      resolve %s error %d\n", dns_host, errno);
        check(ok, "RESOLVE DNS A record");
    }

    /* 2. ICMP echo to the gateway, three replies. */
    {
        int replies = 0;
        for (uint16_t seq = 1; seq <= 3; seq++)
        {
            uint32_t rtt = 0;
            if (netsrv_ping(gw_ip, seq, &rtt) == 0)
            {
                replies++;
                printf("      reply from %s: seq=%u time=%u us\n",
                       net_ntoa(gw_ip, ipbuf), (unsigned)seq,
                       (unsigned)(rtt / 1000u));
            }
            else
            {
                printf("      ping error %d for seq=%u\n", errno, (unsigned)seq);
            }
        }
        check(replies == 3, "PING gateway (3 replies)");
    }

    /* 3. UDP datagram round-trip (BIND + SENDTO + RECVFROM + CLOSE). */
    if (udp_port != 0)
    {
        static const char ping_msg[] = "MUPIX-UDP-ECHO-09D";
        char rx_buf[128];
        uint32_t from_ip = 0;
        uint16_t from_port = 0;
        int udp_ok = 0;

        int ufd = netsrv_socket(NET_AF_INET, NET_SOCK_DGRAM);
        if (ufd > 0)
        {
            if (netsrv_bind(ufd, 41234u) == 0 &&
                netsrv_sendto_fd(ufd, gw_ip, udp_port, ping_msg,
                                 sizeof(ping_msg) - 1u) == 0)
            {
                const int n = netsrv_recvfrom_timeout(
                    ufd, rx_buf, sizeof(rx_buf) - 1u, 300u, &from_ip,
                    &from_port);
                if (n == (int)(sizeof(ping_msg) - 1u))
                {
                    rx_buf[n] = '\0';
                    if (strcmp(rx_buf, ping_msg) == 0 &&
                        from_ip == gw_ip && from_port == udp_port)
                        udp_ok = 1;
                }
            }
            (void)netsrv_close(ufd);
        }
        check(udp_ok, "UDP BIND + SENDTO + RECVFROM echo");
    }

    /* 4. TCP connect + HTTP/1.0 GET /hello.txt. */
    {
        int tfd = netsrv_socket(NET_AF_INET, NET_SOCK_STREAM);
        if (tfd > 0 && netsrv_connect(tfd, gw_ip, http_port) == 0)
        {
            static const char request[] = "GET /hello.txt HTTP/1.0\r\n\r\n";
            char response[HTTP_MAX + 1];
            int total = 0;

            check(netsrv_send(tfd, request, sizeof(request) - 1u) ==
                      (int)(sizeof(request) - 1u),
                  "TCP SEND HTTP request");

            while (total < HTTP_MAX)
            {
                const int n =
                    netsrv_recv(tfd, response + total, (size_t)(HTTP_MAX - total));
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
                  "TCP CONNECT + HTTP GET /hello.txt");
            (void)netsrv_close(tfd);
        }
        else
        {
            printf("      tcp connect error %d\n", errno);
            if (tfd > 0)
                (void)netsrv_close(tfd);
            check(0, "TCP CONNECT + HTTP GET /hello.txt");
        }
    }

    printf("nettest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS",
           failures);
    return failures ? 1 : 0;
}
