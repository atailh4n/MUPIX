// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/errno.h>
#include <kernel/net.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * UDP (RFC 768) over IPv4, with a fixed table of listening ports.
 *
 * There are no sockets yet: a consumer (the DNS resolver is the first)
 * binds a port with a callback, sends datagrams with udp_send() and
 * unbinds when it is done.  The callback runs synchronously in the
 * receive path, which is exactly what a polled driver gives us.
 *
 * The checksum covers the IPv4 pseudo-header, so both the sender and the
 * receiver need the IPv4 addresses; the receive path gets them from the
 * IPv4 header (ipv4_receive passes them down).
 *
 * Everything is big-endian on the wire and converted explicitly.
 */

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

typedef struct udp_slot
{
    uint16_t port;
    udp_handler_t handler;
    void *ctx;
} udp_slot_t;

static udp_slot_t udp_slots[NET_UDP_PORTS];
static int udp_lock;

static void udp_lock_acquire(void)
{
    while (__atomic_exchange_n(&udp_lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("" ::: "memory");
}

static void udp_lock_release(void)
{
    __atomic_store_n(&udp_lock, 0, __ATOMIC_RELEASE);
}

void udp_reset(void)
{
    udp_lock_acquire();
    memset(udp_slots, 0, sizeof(udp_slots));
    udp_lock_release();
}

int udp_bind(uint16_t port, udp_handler_t handler, void *ctx)
{
    udp_slot_t *free_slot = NULL;

    if (port == 0 || !handler)
        return -1;

    udp_lock_acquire();
    for (int i = 0; i < NET_UDP_PORTS; i++)
    {
        if (udp_slots[i].handler && udp_slots[i].port == port)
        {
            udp_lock_release();
            return -1;
        }
        if (!udp_slots[i].handler && !free_slot)
            free_slot = &udp_slots[i];
    }
    if (!free_slot)
    {
        udp_lock_release();
        return -1;
    }

    free_slot->port = port;
    free_slot->handler = handler;
    free_slot->ctx = ctx;
    udp_lock_release();
    return 0;
}

void udp_unbind(uint16_t port)
{
    /*
     * Acquiring udp_lock synchronizes with udp_receive(): unbind cannot
     * return (and the caller cannot free its stack ctx, e.g. dns_wait_t)
     * while another CPU is still running the registered callback.
     */
    udp_lock_acquire();
    for (int i = 0; i < NET_UDP_PORTS; i++)
    {
        if (udp_slots[i].handler && udp_slots[i].port == port)
        {
            memset(&udp_slots[i], 0, sizeof(udp_slots[i]));
            udp_lock_release();
            return;
        }
    }
    udp_lock_release();
}

/* One's complement sum of big-endian 16-bit words (odd tail padded). */
static uint32_t sum16(uint32_t sum, const uint8_t *p, size_t len)
{
    size_t i = 0;

    while (i + 1 < len)
    {
        sum += ((uint32_t)p[i] << 8) | (uint32_t)p[i + 1];
        i += 2;
    }
    if (i < len)
        sum += (uint32_t)p[i] << 8;
    return sum;
}

uint16_t udp_checksum(uint32_t src, uint32_t dst, const uint8_t *udp,
                     size_t len)
{
    uint32_t sum = 0;

    if (!udp || len < NET_UDP_HLEN || len > 0xffffu)
        return 0;

    /* Pseudo-header: src, dst, zero, protocol, UDP length.  The address is
     * a host-order 32-bit value, so its two big-endian 16-bit words are
     * simply the high and low halves. */
    sum += (src >> 16) & 0xffffu;
    sum += src & 0xffffu;
    sum += (dst >> 16) & 0xffffu;
    sum += dst & 0xffffu;
    sum += NET_IP_PROTO_UDP;
    sum += (uint32_t)(uint16_t)len;

    sum = sum16(sum, udp, len);
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

int udp_send(uint32_t dst, uint16_t src_port, uint16_t dst_port,
             const void *data, size_t len)
{
    netdev_t *dev = net_first();
    uint8_t pkt[NET_MTU - 20]; /* largest UDP datagram an IPv4 packet carries */
    uint16_t csum;

    if (!dev)
        return -ENODEV;
    if ((!data && len) || len > sizeof(pkt) - NET_UDP_HLEN || len > 0xffffu - NET_UDP_HLEN)
        return -EINVAL;

    put_be16(pkt + 0, src_port);
    put_be16(pkt + 2, dst_port);
    put_be16(pkt + 4, (uint16_t)(NET_UDP_HLEN + len));
    put_be16(pkt + 6, 0);
    if (len)
        memcpy(pkt + NET_UDP_HLEN, data, len);

    csum = udp_checksum(dev->ip, dst, pkt, NET_UDP_HLEN + len);
    /* RFC 768: a computed zero is sent as all ones because zero means
     * "no checksum" in IPv4. */
    if (csum == 0)
        csum = 0xffffu;
    put_be16(pkt + 6, csum);

    if (ipv4_send(dev, dst, NET_IP_PROTO_UDP, pkt, NET_UDP_HLEN + len) != 0)
        return -EIO;

    dev->stats.udp_tx++;
    return 0;
}

void udp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                 uint32_t dst)
{
    uint16_t udp_len, src_port, dst_port, csum;

    if (!dev || !pkt)
        return;

    /* The IPv4 payload length is the real bound: a UDP length field is
     * only trustworthy after it has been checked against it. */
    if (len < NET_UDP_HLEN)
    {
        dev->stats.udp_bad_length++;
        return;
    }

    udp_len = get_be16(pkt + 4);
    if (udp_len < NET_UDP_HLEN || udp_len > len)
    {
        dev->stats.udp_bad_length++;
        return;
    }

    /* A zero checksum means the sender did not compute one (allowed in
     * IPv4); anything else must verify. */
    csum = get_be16(pkt + 6);
    if (csum != 0 && udp_checksum(src, dst, pkt, udp_len) != 0)
    {
        dev->stats.bad_checksum++;
        return;
    }

    src_port = get_be16(pkt + 0);
    dst_port = get_be16(pkt + 2);

    udp_lock_acquire();
    for (int i = 0; i < NET_UDP_PORTS; i++)
    {
        if (!udp_slots[i].handler || udp_slots[i].port != dst_port)
            continue;

        dev->stats.udp_rx++;
        udp_slots[i].handler(src, src_port, dst_port,
                             pkt + NET_UDP_HLEN, udp_len - NET_UDP_HLEN,
                             udp_slots[i].ctx);
        udp_lock_release();
        return;
    }
    udp_lock_release();

    dev->stats.udp_dropped++;
}
