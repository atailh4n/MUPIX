// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libnet/net.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * ARP (RFC 826) with a tiny bounded cache.
 *
 * Only Ethernet/IPv4 ARP is understood (hardware type 1, protocol 0x0800,
 * 6-byte MAC, 4-byte address); anything else is ignored.  The cache is
 * per device, 8 entries, one minute old at the 100 Hz tick.
 */

#define ARP_HTYPE_ETHERNET 1
#define ARP_PTYPE_IPV4     0x0800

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

int arp_parse(const uint8_t *payload, size_t len, arp_pkt_t *out)
{
    if (!payload || !out || len < NET_ARP_PKT_LEN)
        return -1;
    if (get_be16(payload) != ARP_HTYPE_ETHERNET)
        return -1;
    if (get_be16(payload + 2) != ARP_PTYPE_IPV4)
        return -1;
    if (payload[4] != NET_MAC_LEN || payload[5] != NET_IPV4_LEN)
        return -1;

    out->op = get_be16(payload + 6);
    memcpy(out->sha, payload + 8, NET_MAC_LEN);
    out->spa = get_be32(payload + 14);
    memcpy(out->tha, payload + 18, NET_MAC_LEN);
    out->tpa = get_be32(payload + 24);
    return 0;
}

size_t arp_build(uint8_t *buf, size_t cap, uint16_t op,
                 const uint8_t sha[NET_MAC_LEN], uint32_t spa,
                 const uint8_t tha[NET_MAC_LEN], uint32_t tpa)
{
    if (!buf || !sha || !tha || cap < NET_ARP_PKT_LEN)
        return 0;

    put_be16(buf, ARP_HTYPE_ETHERNET);
    put_be16(buf + 2, ARP_PTYPE_IPV4);
    buf[4] = NET_MAC_LEN;
    buf[5] = NET_IPV4_LEN;
    put_be16(buf + 6, op);
    memcpy(buf + 8, sha, NET_MAC_LEN);
    put_be32(buf + 14, spa);
    memcpy(buf + 18, tha, NET_MAC_LEN);
    put_be32(buf + 24, tpa);
    return NET_ARP_PKT_LEN;
}

static int arp_cache_lock;

static void arp_lock_acquire(void)
{
    while (__atomic_exchange_n(&arp_cache_lock, 1, __ATOMIC_ACQUIRE))
        net_cpu_relax();
}

static void arp_lock_release(void)
{
    __atomic_store_n(&arp_cache_lock, 0, __ATOMIC_RELEASE);
}

void arp_cache_init(arp_cache_t *cache)
{
    if (!cache)
        return;
    arp_lock_acquire();
    memset(cache, 0, sizeof(*cache));
    arp_lock_release();
}

int arp_cache_lookup(const arp_cache_t *cache, uint32_t ip,
                     uint8_t mac[NET_MAC_LEN], uint64_t now)
{
    int found = 0;

    if (!cache || !mac)
        return 0;

    arp_lock_acquire();
    for (int i = 0; i < NET_ARP_CACHE_SIZE; i++)
    {
        const arp_entry_t *e = &cache->entries[i];

        if (e->valid && e->ip == ip && now < e->expires)
        {
            memcpy(mac, e->mac, NET_MAC_LEN);
            found = 1;
            break;
        }
    }
    arp_lock_release();
    return found;
}

void arp_cache_insert(arp_cache_t *cache, uint32_t ip,
                      const uint8_t mac[NET_MAC_LEN], uint64_t now)
{
    arp_entry_t *slot = NULL;

    if (!cache || !mac)
        return;

    arp_lock_acquire();

    /* Refresh an existing entry first. */
    for (int i = 0; i < NET_ARP_CACHE_SIZE; i++)
        if (cache->entries[i].valid && cache->entries[i].ip == ip)
            slot = &cache->entries[i];

    /* Then an empty or expired one, then the oldest. */
    if (!slot)
        for (int i = 0; i < NET_ARP_CACHE_SIZE; i++)
            if (!cache->entries[i].valid || now >= cache->entries[i].expires)
            {
                slot = &cache->entries[i];
                break;
            }
    if (!slot)
    {
        slot = &cache->entries[0];
        for (int i = 1; i < NET_ARP_CACHE_SIZE; i++)
            if (cache->entries[i].expires < slot->expires)
                slot = &cache->entries[i];
    }

    slot->ip = ip;
    memcpy(slot->mac, mac, NET_MAC_LEN);
    slot->expires = now + NET_ARP_TTL_TICKS;
    slot->valid = 1;
    arp_lock_release();
}

void arp_request(netdev_t *dev, uint32_t ip)
{
    static const uint8_t broadcast[NET_MAC_LEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };
    static const uint8_t zero[NET_MAC_LEN] = { 0 };
    uint8_t pkt[NET_ARP_PKT_LEN];

    if (!dev)
        return;
    if (arp_build(pkt, sizeof(pkt), NET_ARP_OP_REQUEST, dev->mac, dev->ip,
                  zero, ip) == 0)
        return;

    dev->stats.arp_requests++;
    ethernet_send(dev, broadcast, NET_ETH_TYPE_ARP, pkt, sizeof(pkt));
}

int arp_resolve(netdev_t *dev, uint32_t ip, uint8_t mac[NET_MAC_LEN])
{
    const uint64_t start = net_ticks();
    const uint64_t deadline = start + NET_ARP_TIMEOUT_TICKS;

    if (!dev || !mac)
        return -1;
    if (arp_cache_lookup(&dev->arp, ip, mac, start))
        return 0;

    arp_request(dev, ip);

    /*
     * Never spin-poll net_poll() from inside net_receive() (e.g. an ICMP
     * echo reply or TCP ACK for an uncached peer): doing so allows a
     * crafted packet flood from uncached IPs to recurse infinitely and
     * exhaust the call stack.  Send the ARP probe and let the caller drop
     * this reply; the peer's next packet will hit the populated cache.
     */
    if (net_in_rx())
        return -1;

    for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
    {
        net_poll(dev);
        if (arp_cache_lookup(&dev->arp, ip, mac, net_ticks()))
            return 0;
        if (net_ticks() >= deadline)
            break;
    }
    return -1;
}

void arp_receive(netdev_t *dev, const uint8_t *frame, size_t len)
{
    arp_pkt_t pkt;

    if (!dev || len < NET_ETH_HLEN)
        return;
    if (arp_parse(frame + NET_ETH_HLEN, len - NET_ETH_HLEN, &pkt) != 0)
    {
        dev->stats.rx_dropped++;
        return;
    }

    if (pkt.op == NET_ARP_OP_REQUEST)
    {
        if (pkt.tpa != dev->ip)
            return;
        dev->stats.arp_requests++;
        arp_cache_insert(&dev->arp, pkt.spa, pkt.sha, net_ticks());
        {
            uint8_t reply[NET_ARP_PKT_LEN];

            if (arp_build(reply, sizeof(reply), NET_ARP_OP_REPLY, dev->mac,
                          dev->ip, pkt.sha, pkt.spa) != 0)
                ethernet_send(dev, pkt.sha, NET_ETH_TYPE_ARP, reply,
                              sizeof(reply));
        }
    }
    else if (pkt.op == NET_ARP_OP_REPLY)
    {
        if (pkt.tpa != dev->ip)
            return;
        dev->stats.arp_replies++;
        arp_cache_insert(&dev->arp, pkt.spa, pkt.sha, net_ticks());
    }
}
