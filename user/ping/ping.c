// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/ping/ping.c - ICMP echo through the temporary network syscalls.
 *
 *   ping [-c count] host
 *
 * The host is either a dotted IPv4 literal (parsed locally, no DNS) or a
 * name resolved with net_resolve().  Each echo is synchronous:
 * net_ping() returns the round trip in kernel ticks (one tick = 10 ms at
 * the 100 Hz tick) or an error.  -c is the only option.
 */
#include <errno.h>
#include <net.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_COUNT 4

static void say(int fd, const char *s)
{
    write(fd, s, (int)strlen(s));
}

static void usage(void)
{
    say(2, "usage: ping [-c count] host\n");
}

static int parse_count(const char *s)
{
    int v = 0;
    int digits = 0;

    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
        digits++;
        if (v > 1000)
            return -1;
    }
    return (digits > 0 && *s == '\0') ? v : -1;
}

int main(int argc, char *argv[])
{
    const char *host = 0;
    int count = DEFAULT_COUNT;
    uint32_t ip = 0;
    char ipbuf[16];
    int sent = 0;
    int received = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0) {
            if (i + 1 >= argc || (count = parse_count(argv[++i])) <= 0) {
                say(2, "ping: bad count\n");
                usage();
                return 2;
            }
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            usage();
            return 2;
        } else if (!host) {
            host = argv[i];
        } else {
            usage();
            return 2;
        }
    }
    if (!host) {
        usage();
        return 2;
    }

    if (net_aton(host, &ip) != 0) {
        if (net_resolve(host, &ip) < 0) {
            const int e = errno;

            say(2, "ping: cannot resolve ");
            say(2, host);
            if (e == ENODEV)
                say(2, ": no network device\n");
            else if (e == EPIPE)
                say(2, ": network service disconnected\n");
            else if (e == ENOENT)
                say(2, ": name does not exist\n");
            else if (e == ETIMEDOUT)
                say(2, ": DNS timeout\n");
            else {
                printf(": error %d\n", e);
            }
            return 1;
        }
    }

    printf("PING %s (%s)\n", host, net_ntoa(ip, ipbuf));

    for (int seq = 1; seq <= count; seq++) {
        uint32_t rtt = 0;

        sent++;
        if (net_ping(ip, (uint32_t)seq, &rtt) == 0) {
            received++;
            /*
             * rtt is nanoseconds; print milliseconds with three
             * decimals.  Resolution is a tick on i386 (10 ms) and
             * 100 ns on riscv64, where rdtime gives sub-tick time.
             * The fraction is printed digit by digit: this libc's
             * printf has no width or zero-padding specifiers.
             */
            {
                const uint32_t frac = (rtt / 1000u) % 1000u;

                printf("reply from %s: seq=%d time=%d.%d%d%d ms\n",
                       net_ntoa(ip, ipbuf), seq, (int)(rtt / 1000000u),
                       (int)(frac / 100u), (int)((frac / 10u) % 10u),
                       (int)(frac % 10u));
            }
        } else if (errno == ENODEV) {
            say(2, "ping: no network device\n");
            return 1;
        } else if (errno == EPIPE) {
            say(2, "ping: network service disconnected\n");
            return 1;
        } else {
            printf("request timeout for seq=%d\n", seq);
        }
        if (seq < count)
            sleep(1); /* one tick between requests */
    }

    printf("\n--- %s ping statistics ---\n", host);
    printf("%d packets transmitted, %d received, %d%% packet loss\n", sent,
           received, sent ? (sent - received) * 100 / sent : 0);
    return received > 0 ? 0 : 1;
}
