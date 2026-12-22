// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/httpget/httpget.c - minimal HTTP/1.0 client over the experimental
 * TCP syscalls (72..75).
 *
 *   httpget <host> [path] [port]
 *
 * <host> is a dotted IPv4 literal (parsed locally, no DNS) or a name
 * resolved with net_resolve().  The request is
 *
 *   GET <path> HTTP/1.0
 *   Host: <host>
 *   User-Agent: mupix
 *
 * and the response is printed as it arrives until the peer closes or the
 * 10-second budget runs out.  The program stops printing after 4 KiB so a
 * large page does not flood the console.
 */
#include <errno.h>
#include <net.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HTTP_TIMEOUT_TICKS 1000 /* 10 s at the 100 Hz tick */
#define HTTP_PRINT_MAX 4096
#define HTTP_CHUNK 512

static char request[1024];
static int request_len;

static void say(int fd, const char *s)
{
    write(fd, s, (int)strlen(s));
}

static void req_append(const char *s)
{
    while (*s && request_len < (int)sizeof(request) - 1)
        request[request_len++] = *s++;
}

static int parse_port(const char *s)
{
    int v = 0;
    int digits = 0;

    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
        digits++;
        if (v > 65535)
            return -1;
    }
    return (digits > 0 && *s == '\0' && v > 0) ? v : -1;
}

/* CLOCK_MONOTONIC in 100 Hz ticks, the TCP timeout unit. */
static int64_t monotonic_ticks(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    /*
     * Compute in 32 bits: seconds since boot fit easily and i386 userland
     * does not link the 64-bit division builtins (__divdi3).
     */
    return (int64_t)((int)ts.tv_sec * 100 + (int)ts.tv_nsec / 10000000);
}

static void usage(void)
{
    say(2, "usage: httpget <host> [path] [port]\n");
}

static void resolve_error(const char *host, int e)
{
    say(2, "httpget: cannot resolve ");
    say(2, host);
    switch (e) {
    case ENODEV:
        say(2, ": no network device\n");
        break;
    case EPIPE:
        say(2, ": network service disconnected\n");
        break;
    case ENOENT:
        say(2, ": name does not exist\n");
        break;
    case ETIMEDOUT:
        say(2, ": DNS timeout\n");
        break;
    default:
        printf(": error %d\n", e);
        break;
    }
}

static void connect_error(int e)
{
    switch (e) {
    case ECONNREFUSED:
        say(2, "httpget: connection refused\n");
        break;
    case ETIMEDOUT:
        say(2, "httpget: connection timed out\n");
        break;
    case ECONNRESET:
        say(2, "httpget: connection reset\n");
        break;
    case ENODEV:
        say(2, "httpget: no network device\n");
        break;
    case EPIPE:
        say(2, "httpget: network service disconnected\n");
        break;
    default:
        printf("httpget: connect: error %d\n", e);
        break;
    }
}

int main(int argc, char *argv[])
{
    const char *host;
    const char *path = "/";
    int port = 80;
    uint32_t ip = 0;
    char ipbuf[16];
    char buf[HTTP_CHUNK];
    int64_t start, now;
    int total = 0;
    int timed_out = 0;

    if (argc < 2 || argc > 4) {
        usage();
        return 2;
    }
    host = argv[1];
    if (argc >= 3)
        path = argv[2];
    if (argc >= 4) {
        port = parse_port(argv[3]);
        if (port <= 0) {
            say(2, "httpget: bad port\n");
            return 2;
        }
    }

    if (net_aton(host, &ip) != 0) {
        if (net_resolve(host, &ip) < 0) {
            resolve_error(host, errno);
            return 1;
        }
    }

    printf("httpget: %s (%s:%d) GET %s\n", host, net_ntoa(ip, ipbuf), port,
           path);

    if (net_connect(ip, (uint32_t)port) < 0) {
        connect_error(errno);
        return 1;
    }

    request_len = 0;
    req_append("GET ");
    req_append(path);
    req_append(" HTTP/1.0\r\nHost: ");
    req_append(host);
    req_append("\r\nUser-Agent: mupix\r\n\r\n");

    if (net_send(request, (uint32_t)request_len) < 0) {
        printf("httpget: send: error %d\n", errno);
        net_disconnect();
        return 1;
    }

    start = monotonic_ticks();
    while (total < HTTP_PRINT_MAX) {
        int n;

        now = monotonic_ticks();
        if (now - start >= HTTP_TIMEOUT_TICKS) {
            timed_out = 1;
            break;
        }

        n = net_recv(buf, sizeof(buf),
                     (uint32_t)(HTTP_TIMEOUT_TICKS - (now - start)));
        if (n < 0) {
            if (errno == ECONNRESET)
                say(2, "\nhttpget: connection reset\n");
            else if (errno == ETIMEDOUT)
                say(2, "\nhttpget: receive timed out\n");
            else
                printf("\nhttpget: recv: error %d\n", errno);
            break;
        }
        if (n == 0)
            break; /* orderly close: the response is complete */
        if (write(1, buf, n) < 0)
            break;
        total += n;
    }

    if (timed_out)
        say(2, "\nhttpget: timed out\n");
    else if (total >= HTTP_PRINT_MAX)
        say(2, "\nhttpget: output truncated after 4 KiB\n");

    net_disconnect();
    return total > 0 ? 0 : 1;
}
