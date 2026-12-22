// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libnet/net.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * IPv4 (RFC 791), header-only: no options parsing beyond skipping them,
 * no fragmentation and no reassembly.
 *
 * Every field comes from the wire as big-endian bytes; the accessors below
 * convert explicitly so the code is endianness-clean on both hosts.
 */

#define IPV4_MIN_HDR 20u
#define IPV4_FLAG_MF 0x2000u
#define IPV4_FRAG_MASK 0x1fffu
#define IPV4_DEFAULT_TTL 64u

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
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

int ipv4_parse(const uint8_t *frame, size_t len, ipv4_pkt_t *out)
{
    const uint8_t *p;
    size_t avail;
    uint8_t version_ihl;
    uint8_t ihl;
    size_t hdr_len;
    uint16_t total, flags_frag;

    if (!frame || !out || len < NET_ETH_HLEN + IPV4_MIN_HDR)
        return -1;

    p = frame + NET_ETH_HLEN;
    avail = len - NET_ETH_HLEN;

    version_ihl = p[0];
    if ((version_ihl >> 4) != 4)
        return -1;
    ihl = version_ihl & 0x0fu;
    if (ihl < 5)
        return -1;
    hdr_len = (size_t)ihl * 4;
    if (hdr_len > avail)
        return -1;

    total = get_be16(p + 2);
    if (total < hdr_len || total > avail)
        return -1;

    /* No reassembly: drop fragments (MF set or a non-zero offset). */
    flags_frag = get_be16(p + 6);
    if ((flags_frag & IPV4_FLAG_MF) || (flags_frag & IPV4_FRAG_MASK))
        return -1;

    if (net_checksum(p, hdr_len) != 0)
        return -1;

    out->ihl = ihl;
    out->proto = p[9];
    out->ttl = p[8];
    out->id = get_be16(p + 4);
    out->total_len = total;
    out->src = get_be32(p + 12);
    out->dst = get_be32(p + 16);
    out->payload = p + hdr_len;
    out->payload_len = (size_t)total - hdr_len;
    return 0;
}

size_t ipv4_build(uint8_t *buf, size_t cap, uint32_t src, uint32_t dst,
                  uint8_t proto, uint8_t ttl, uint16_t id,
                  const void *payload, size_t payload_len)
{
    size_t total = IPV4_MIN_HDR + payload_len;
    uint16_t csum;

    if (!buf || (!payload && payload_len))
        return 0;
    if (total > 0xffffu || cap < total)
        return 0;

    buf[0] = 0x45; /* version 4, IHL 5 */
    buf[1] = 0;
    put_be16(buf + 2, (uint16_t)total);
    put_be16(buf + 4, id);
    put_be16(buf + 6, 0x4000u); /* DF: we never fragment */
    buf[8] = ttl;
    buf[9] = proto;
    put_be16(buf + 10, 0);
    put_be32(buf + 12, src);
    put_be32(buf + 16, dst);

    csum = net_checksum(buf, IPV4_MIN_HDR);
    put_be16(buf + 10, csum);

    if (payload_len)
        memcpy(buf + IPV4_MIN_HDR, payload, payload_len);
    return total;
}

static uint32_t next_hop(netdev_t *dev, uint32_t dst)
{
    if ((dst & dev->netmask) == (dev->ip & dev->netmask))
        return dst;
    return dev->gateway;
}

int ipv4_send(netdev_t *dev, uint32_t dst, uint8_t proto, const void *payload,
              size_t len)
{
    static uint16_t next_id;
    uint8_t frame[NET_MAX_FRAME];
    uint8_t mac[NET_MAC_LEN];
    size_t total;
    uint32_t hop;

    if (!dev || (!payload && len))
        return -1;
    if (len > NET_MTU - IPV4_MIN_HDR)
    {
        dev->stats.tx_dropped++;
        return -1;
    }

    hop = next_hop(dev, dst);
    if (arp_resolve(dev, hop, mac) != 0)
    {
        dev->stats.tx_dropped++;
        return -1;
    }

    if (eth_build(frame, sizeof(frame), mac, dev->mac, NET_ETH_TYPE_IPV4) == 0)
        return -1;
    total = ipv4_build(frame + NET_ETH_HLEN, sizeof(frame) - NET_ETH_HLEN,
                       dev->ip, dst, proto, IPV4_DEFAULT_TTL, next_id++,
                       payload, len);
    if (total == 0)
        return -1;

    return net_send_frame(dev, frame, NET_ETH_HLEN + total);
}

void ipv4_receive(netdev_t *dev, const uint8_t *frame, size_t len)
{
    ipv4_pkt_t pkt;

    if (!dev)
        return;
    if (ipv4_parse(frame, len, &pkt) != 0)
    {
        dev->stats.rx_dropped++;
        return;
    }

    /* The stack is a host, not a router: only our own address. */
    if (pkt.dst != dev->ip)
        return;

    switch (pkt.proto)
    {
    case NET_IP_PROTO_ICMP:
        icmp_receive(dev, pkt.payload, pkt.payload_len, pkt.src, pkt.dst);
        break;
    case NET_IP_PROTO_UDP:
        udp_receive(dev, pkt.payload, pkt.payload_len, pkt.src, pkt.dst);
        break;
    case NET_IP_PROTO_TCP:
        tcp_receive(dev, pkt.payload, pkt.payload_len, pkt.src, pkt.dst);
        break;
    default:
        dev->stats.rx_dropped++;
        break;
    }
}
