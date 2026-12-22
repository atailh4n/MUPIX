// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libnet/net.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * Registry, byte-order helpers, the internet checksum and the small text
 * parsers.  Everything here is pure C: no arch headers, no kernel symbols
 * beyond this file (the tick source is a hook), so the host test suite
 * compiles the real code.
 */

static netdev_t *net_head;
static unsigned net_count;
static int net_rx_depth;
static int net_reg_lock;
static int net_poll_lock;
static int net_tx_lock;

static uint64_t (*net_tick_source)(void);
static void (*net_yield_hook)(void);

static void net_lock(int *lk)
{
    while (__atomic_exchange_n(lk, 1, __ATOMIC_ACQUIRE))
        net_cpu_relax();
}

static void net_unlock(int *lk)
{
    __atomic_store_n(lk, 0, __ATOMIC_RELEASE);
}

int net_register(netdev_t *dev)
{
    netdev_t *tail;

    if (!dev || !dev->name || !dev->send)
        return -1;

    net_lock(&net_reg_lock);
    if (net_count >= NET_MAX_DEVS)
    {
        net_unlock(&net_reg_lock);
        return -1;
    }

    for (netdev_t *it = net_head; it; it = it->next)
        if (it == dev || strcmp(it->name, dev->name) == 0)
        {
            net_unlock(&net_reg_lock);
            return -1;
        }

    arp_cache_init(&dev->arp);
    dev->next = NULL;

    if (!net_head)
    {
        net_head = dev;
    }
    else
    {
        for (tail = net_head; tail->next; tail = tail->next)
            ;
        tail->next = dev;
    }
    net_count++;
    net_unlock(&net_reg_lock);
    return 0;
}

netdev_t *net_first(void)
{
    return __atomic_load_n(&net_head, __ATOMIC_ACQUIRE);
}

netdev_t *net_find_ip(uint32_t ip)
{
    netdev_t *found = NULL;

    net_lock(&net_reg_lock);
    for (netdev_t *it = net_head; it; it = it->next)
    {
        if (it->ip == ip)
        {
            found = it;
            break;
        }
    }
    net_unlock(&net_reg_lock);
    return found;
}

void net_reset(void)
{
    net_lock(&net_reg_lock);
    net_head = NULL;
    net_count = 0;
    net_unlock(&net_reg_lock);
    net_tick_source = NULL;
    net_yield_hook = NULL;
    __atomic_store_n(&net_rx_depth, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&net_poll_lock, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&net_tx_lock, 0, __ATOMIC_RELEASE);
    icmp_reset();
    udp_reset();
    tcp_reset();
}

int net_in_rx(void)
{
    return __atomic_load_n(&net_rx_depth, __ATOMIC_ACQUIRE) > 0;
}

void net_receive(netdev_t *dev, const void *frame, size_t len)
{
    if (!dev || !frame || len == 0)
        return;

    /*
     * Bound receive re-entrancy so a crafted packet flood triggering TX
     * paths (ICMP echo / TCP ACK -> ARP -> net_poll -> net_receive) can
     * never overflow the call stack.
     */
    const int depth = __atomic_add_fetch(&net_rx_depth, 1, __ATOMIC_ACQ_REL);
    if (depth > 2)
    {
        __atomic_sub_fetch(&net_rx_depth, 1, __ATOMIC_ACQ_REL);
        dev->stats.rx_dropped++;
        return;
    }

    dev->stats.rx_frames++;
    ethernet_receive(dev, (const uint8_t *)frame, len);
    __atomic_sub_fetch(&net_rx_depth, 1, __ATOMIC_ACQ_REL);
}

int net_poll(netdev_t *dev)
{
    if (!dev)
        return -1;
    if (!dev->poll)
        return 0;
    /* Non-reentrant trylock: prevents concurrent RX-ring corruption and
     * re-entrant deadlock when a received frame triggers ARP -> net_poll(). */
    if (__atomic_exchange_n(&net_poll_lock, 1, __ATOMIC_ACQUIRE))
        return 0;
    const int rc = dev->poll(dev);
    __atomic_store_n(&net_poll_lock, 0, __ATOMIC_RELEASE);
    return rc;
}

int net_send_frame(netdev_t *dev, const void *frame, size_t len)
{
    int rc;

    if (!dev || !dev->send || !frame || len == 0)
        return -1;

    net_lock(&net_tx_lock);
    rc = dev->send(dev, frame, len);
    if (rc == 0)
        dev->stats.tx_frames++;
    else
        dev->stats.tx_dropped++;
    net_unlock(&net_tx_lock);
    return rc;
}

uint64_t net_ticks(void)
{
    return net_tick_source ? net_tick_source() : 0;
}

void net_set_tick_source(uint64_t (*fn)(void))
{
    net_tick_source = fn;
}

void net_set_yield_hook(void (*fn)(void))
{
    net_yield_hook = fn;
}

void net_yield(void)
{
    if (net_yield_hook)
        net_yield_hook();
    else
        net_cpu_relax();
}

uint16_t net_htons(uint16_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return (uint16_t)((v >> 8) | (v << 8));
#else
    return v;
#endif
}

uint16_t net_ntohs(uint16_t v)
{
    return net_htons(v);
}

uint32_t net_htonl(uint32_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) |
           ((v & 0x00ff0000u) >> 8) | ((v & 0xff000000u) >> 24);
#else
    return v;
#endif
}

uint32_t net_ntohl(uint32_t v)
{
    return net_htonl(v);
}

/*
 * One's complement sum of big-endian 16-bit words, returned in host numeric
 * order: callers store it with put_be16()/net_htons().  A header that
 * already carries a correct checksum sums to 0, so verification is
 * `net_checksum(hdr, len) == 0` on every host.
 */
uint16_t net_checksum(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
    size_t i = 0;

    while (i + 1 < len)
    {
        sum += ((uint32_t)p[i] << 8) | (uint32_t)p[i + 1];
        i += 2;
        if (sum > 0xffffu)
            sum = (sum & 0xffffu) + (sum >> 16);
    }
    if (i < len)
        sum += (uint32_t)p[i] << 8;

    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);

    return (uint16_t)~sum;
}

int net_parse_ipv4(const char *s, size_t len, uint32_t *ip, size_t *consumed)
{
    uint32_t octet[4];
    size_t i = 0;

    if (!s || !ip)
        return -1;

    for (int n = 0; n < 4; n++)
    {
        uint32_t v = 0;
        int digits = 0;

        while (i < len && s[i] >= '0' && s[i] <= '9')
        {
            v = v * 10 + (uint32_t)(s[i] - '0');
            if (v > 255 || ++digits > 3)
                return -1;
            i++;
        }
        if (digits == 0)
            return -1;
        octet[n] = v;

        if (n < 3)
        {
            if (i >= len || s[i] != '.')
                return -1;
            i++;
        }
    }

    *ip = NET_IP4(octet[0], octet[1], octet[2], octet[3]);
    if (consumed)
        *consumed = i;
    return 0;
}

int net_parse_cidr(const char *s, size_t len, uint32_t *ip, unsigned *prefix)
{
    size_t used = 0, i;
    unsigned p = 0;
    int digits = 0;

    if (!s || !ip || !prefix)
        return -1;
    if (net_parse_ipv4(s, len, ip, &used) != 0)
        return -1;
    if (used >= len || s[used] != '/')
        return -1;

    for (i = used + 1; i < len && s[i] >= '0' && s[i] <= '9'; i++)
    {
        p = p * 10 + (unsigned)(s[i] - '0');
        if (p > 32 || ++digits > 2)
            return -1;
    }
    if (digits == 0)
        return -1;

    *prefix = p;
    return 0;
}

uint32_t net_prefix_mask(unsigned prefix)
{
    if (prefix == 0)
        return 0;
    if (prefix >= 32)
        return 0xffffffffu;
    return 0xffffffffu << (32 - prefix);
}
