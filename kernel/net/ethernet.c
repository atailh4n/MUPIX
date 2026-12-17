// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/net.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * Ethernet II framing.  The header is copied field by field: the frame
 * may arrive at any alignment and every length is checked against the
 * real frame length before a byte is read.
 */

int eth_parse(const uint8_t *frame, size_t len, eth_hdr_t *out)
{
    if (!frame || !out || len < NET_ETH_HLEN)
        return -1;

    memcpy(out->dst, frame, NET_MAC_LEN);
    memcpy(out->src, frame + 6, NET_MAC_LEN);
    out->type = (uint16_t)(((uint16_t)frame[12] << 8) | frame[13]);
    return 0;
}

size_t eth_build(uint8_t *buf, size_t cap, const uint8_t dst[NET_MAC_LEN],
                 const uint8_t src[NET_MAC_LEN], uint16_t type)
{
    if (!buf || !dst || !src || cap < NET_ETH_HLEN)
        return 0;

    memcpy(buf, dst, NET_MAC_LEN);
    memcpy(buf + 6, src, NET_MAC_LEN);
    buf[12] = (uint8_t)(type >> 8);
    buf[13] = (uint8_t)type;
    return NET_ETH_HLEN;
}

int ethernet_send(netdev_t *dev, const uint8_t dst[NET_MAC_LEN],
                  uint16_t type, const void *payload, size_t len)
{
    uint8_t frame[NET_MAX_FRAME];
    size_t hlen, total;

    if (!dev || !dst || !payload)
        return -1;

    hlen = eth_build(frame, sizeof(frame), dst, dev->mac, type);
    if (hlen == 0 || len > sizeof(frame) - hlen)
        return -1;

    memcpy(frame + hlen, payload, len);
    total = hlen + len;
    return net_send_frame(dev, frame, total);
}

static int mac_is_broadcast(const uint8_t mac[NET_MAC_LEN])
{
    for (int i = 0; i < NET_MAC_LEN; i++)
        if (mac[i] != 0xff)
            return 0;
    return 1;
}

static int mac_equals(const uint8_t a[NET_MAC_LEN], const uint8_t b[NET_MAC_LEN])
{
    return memcmp(a, b, NET_MAC_LEN) == 0;
}

void ethernet_receive(netdev_t *dev, const uint8_t *frame, size_t len)
{
    eth_hdr_t hdr;

    if (!dev || eth_parse(frame, len, &hdr) != 0)
    {
        if (dev)
            dev->stats.rx_dropped++;
        return;
    }

    /* Unicast to us or broadcast; multicast is not subscribed. */
    if (!mac_equals(hdr.dst, dev->mac) && !mac_is_broadcast(hdr.dst))
        return;

    switch (hdr.type)
    {
    case NET_ETH_TYPE_ARP:
        arp_receive(dev, frame, len);
        break;
    case NET_ETH_TYPE_IPV4:
        ipv4_receive(dev, frame, len);
        break;
    default:
        /* Not our protocol: ignore quietly. */
        break;
    }
}
