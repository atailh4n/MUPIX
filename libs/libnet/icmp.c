// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libnet/net.h>
#include <libnet/platform.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * ICMP echo (RFC 792), the only ICMP message this stack speaks.
 *
 * net_ping() is synchronous and bounded: it arms a small pending state,
 * sends one echo request and pumps the device (net_poll) until the
 * matching reply arrives or the tick/iteration budget runs out.  There
 * are no threads or interrupts involved, so a reply can only be seen from
 * this loop - which is exactly what a polled driver provides today.
 */

#define ICMP_ECHO_REPLY   0u
#define ICMP_ECHO_REQUEST 8u

#define PING_ID    0x4d50u /* "MP" */
#define PING_MAGIC 0x4d555049u /* "MUPI" */

#define PING_PAYLOAD 16u

static struct
{
    int state; /* 0 idle, 1 waiting, 2 done */
    uint32_t from;
    uint16_t id;
    uint16_t seq;
    uint64_t done_ns;
} ping;

static int icmp_in_receive;

void icmp_reset(void)
{
    memset(&ping, 0, sizeof(ping));
    __atomic_store_n(&icmp_in_receive, 0, __ATOMIC_RELEASE);
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Rewrite the checksum field of an ICMP message in place. */
static void icmp_fix_checksum(uint8_t *pkt, size_t len)
{
    put_be16(pkt + 2, 0);
    put_be16(pkt + 2, net_checksum(pkt, len));
}

void icmp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                  uint32_t dst)
{
    uint8_t reply[NET_MTU - 20];

    if (!dev || !pkt || len < 8)
        return;
    if (net_checksum(pkt, len) != 0)
    {
        dev->stats.bad_checksum++;
        return;
    }

    if (pkt[0] == ICMP_ECHO_REQUEST && pkt[1] == 0)
    {
        if (dst != dev->ip)
            return;
        if (len > sizeof(reply))
        {
            dev->stats.rx_dropped++;
            return;
        }
        if (__atomic_exchange_n(&icmp_in_receive, 1, __ATOMIC_ACQ_REL))
        {
            dev->stats.rx_dropped++;
            return;
        }
        dev->stats.icmp_requests++;
        memcpy(reply, pkt, len);
        reply[0] = ICMP_ECHO_REPLY;
        reply[1] = 0;
        icmp_fix_checksum(reply, len);
        ipv4_send(dev, src, NET_IP_PROTO_ICMP, reply, len);
        __atomic_store_n(&icmp_in_receive, 0, __ATOMIC_RELEASE);
        return;
    }

    if (pkt[0] == ICMP_ECHO_REPLY && pkt[1] == 0)
    {
        dev->stats.icmp_replies++;
        if (ping.state != 1)
            return;
        if (src != ping.from || get_be16(pkt + 4) != ping.id ||
            get_be16(pkt + 6) != ping.seq)
            return;
        if (len < 12 || get_be32(pkt + 8) != PING_MAGIC)
            return;
        ping.state = 2;
        ping.done_ns = net_monotonic_ns();
    }
}

int net_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns)
{
    netdev_t *dev = net_first();
    uint8_t pkt[8 + PING_PAYLOAD];
    uint64_t start, deadline;

    if (!dev)
        return -1;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = ICMP_ECHO_REQUEST;
    put_be16(pkt + 4, PING_ID);
    put_be16(pkt + 6, seq);
    put_be32(pkt + 8, PING_MAGIC);
    put_be32(pkt + 12, seq);
    icmp_fix_checksum(pkt, sizeof(pkt));

    ping.from = ip;
    ping.id = PING_ID;
    ping.seq = seq;
    ping.done_ns = 0;
    ping.state = 1;

    start = net_monotonic_ns();
    /* The timeout budget stays in ticks; only the RTT uses the ns clock. */
    deadline = net_ticks() + NET_PING_TIMEOUT_TICKS;

    if (ipv4_send(dev, ip, NET_IP_PROTO_ICMP, pkt, sizeof(pkt)) != 0)
    {
        ping.state = 0;
        return -1;
    }

    for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
    {
        net_poll(dev);
        if (ping.state == 2)
        {
            if (rtt_ns)
                *rtt_ns = (uint32_t)(ping.done_ns - start);
            ping.state = 0;
            return 0;
        }
        if (net_ticks() >= deadline)
            break;
    }

    ping.state = 0;
    return -1;
}
