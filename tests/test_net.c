// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the minimal IPv4 stack (kernel/net).
 *
 * The real stack is compiled and driven with synthetic Ethernet frames: a
 * fake netdev captures everything the stack sends and a poll hook injects
 * frames back.  Every parser is fed valid, truncated and corrupted input;
 * a wrong length field must never make it read past the real frame.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/errno.h>
#include <kernel/net.h>
#include <kernel/random.h>

static int tests_passed;
static int tests_failed;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                        \
            tests_passed++;                                                    \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                        \
            tests_failed++;                                                    \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ */
/* Fake device                                                         */
/* ------------------------------------------------------------------ */

static const uint8_t test_mac[NET_MAC_LEN] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t peer_mac[NET_MAC_LEN] = { 0x52, 0x54, 0x00, 0xaa, 0xbb, 0xcc };

static netdev_t dev;
static uint8_t tx_frame[2048];
static size_t tx_len;
static int tx_count;

static uint64_t now_ticks;
static uint64_t tick_step;

static int (*poll_hook)(netdev_t *dev);

static uint64_t fake_ticks(void)
{
    uint64_t v = now_ticks;

    now_ticks += tick_step;
    return v;
}

/*
 * The real ICMP code times the RTT with the monotonic clock.  The host test
 * does not link the timekeeper, so it provides the same fake tick source.
 */
uint64_t time_monotonic_ns(void)
{
    return fake_ticks() * 10000000ull;
}

static int fake_send(netdev_t *d, const void *frame, size_t len)
{
    (void)d;
    if (len > sizeof(tx_frame))
        return -1;
    memcpy(tx_frame, frame, len);
    tx_len = len;
    tx_count++;
    return 0;
}

static int fake_poll(netdev_t *d)
{
    return poll_hook ? poll_hook(d) : 0;
}

static void setup_dev(void)
{
    net_reset();
    memset(&dev, 0, sizeof(dev));
    dev.name = "test0";
    memcpy(dev.mac, test_mac, NET_MAC_LEN);
    dev.ip = NET_IP4(10, 0, 2, 15);
    dev.netmask = NET_IP4(255, 255, 255, 0);
    dev.gateway = NET_IP4(10, 0, 2, 2);
    dev.send = fake_send;
    dev.poll = fake_poll;

    tx_len = 0;
    tx_count = 0;
    now_ticks = 100;
    tick_step = 0;
    poll_hook = NULL;

    net_register(&dev);
    net_set_tick_source(fake_ticks);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* ------------------------------------------------------------------ */
/* Frame builders                                                      */
/* ------------------------------------------------------------------ */

static size_t build_arp_frame(uint8_t *frame, uint16_t op,
                              const uint8_t sha[NET_MAC_LEN], uint32_t spa,
                              const uint8_t tha[NET_MAC_LEN], uint32_t tpa)
{
    static const uint8_t broadcast[NET_MAC_LEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };
    size_t n;

    n = eth_build(frame, 2048,
                  op == NET_ARP_OP_REQUEST ? broadcast : tha,
                  sha, NET_ETH_TYPE_ARP);
    n += arp_build(frame + n, 2048 - n, op, sha, spa, tha, tpa);
    return n;
}

static size_t build_ipv4_frame(uint8_t *frame, const uint8_t dst_mac[NET_MAC_LEN],
                              uint32_t src, uint32_t dst, uint8_t proto,
                              const void *payload, size_t len)
{
    size_t n = eth_build(frame, 2048, dst_mac, peer_mac, NET_ETH_TYPE_IPV4);

    n += ipv4_build(frame + n, 2048 - n, src, dst, proto, 64, 1, payload, len);
    return n;
}

/* An ICMP echo message (8-byte header + 16-byte payload). */
static size_t build_icmp(uint8_t *icmp, uint8_t type, uint16_t id, uint16_t seq)
{
    const size_t len = 8 + 16;

    memset(icmp, 0, len);
    icmp[0] = type;
    put_be16(icmp + 4, id);
    put_be16(icmp + 6, seq);
    memcpy(icmp + 8, "MUPIX test ping", 15);
    put_be16(icmp + 2, net_checksum(icmp, len));
    return len;
}

/* ------------------------------------------------------------------ */
/* Checksum / byte order / parsers                                      */
/* ------------------------------------------------------------------ */

static void test_checksum(void)
{
    uint8_t buf[20] = { 0x45, 0x00, 0x00, 0x3c, 0x1c, 0x46, 0x40, 0x00,
                       0x40, 0x06, 0x00, 0x00, 0xac, 0x10, 0x0a, 0x63,
                       0xac, 0x10, 0x0a, 0x0c };
    uint16_t csum = net_checksum(buf, sizeof(buf));

    put_be16(buf + 10, csum);
    CHECK(net_checksum(buf, sizeof(buf)) == 0,
          "checksum inserted into the header verifies to zero");
    CHECK(csum == 0xb1e6, "checksum matches the RFC 1071 example value");

    /* Odd length: the last byte is padded with zero. */
    CHECK(net_checksum("abc", 3) == net_checksum("abc\x00", 4),
          "odd length pads the final byte");
}

static void test_byte_order(void)
{
    CHECK(net_htons(0x1234) == net_ntohs(0x1234), "htons/ntohs are inverses");
    CHECK(net_htonl(0x01020304) == net_ntohl(0x01020304), "htonl/ntohl are inverses");
    CHECK(net_ntohs(net_htons(0xabcd)) == 0xabcd, "16-bit round trip");
    CHECK(net_ntohl(net_htonl(0xdeadbeef)) == 0xdeadbeef, "32-bit round trip");
}

static void test_ip_text(void)
{
    uint32_t ip = 0, prefix = 0;
    size_t used = 0;

    CHECK(net_parse_ipv4("10.0.2.15", 9, &ip, &used) == 0 &&
              ip == NET_IP4(10, 0, 2, 15) && used == 9,
          "parse a dotted address");
    CHECK(net_parse_ipv4("255.255.255.0", 13, &ip, NULL) == 0 &&
              ip == NET_IP4(255, 255, 255, 0),
          "parse the broadcast mask");
    CHECK(net_parse_ipv4("10.0.2.256", 10, &ip, NULL) == -1,
          "reject an octet above 255");
    CHECK(net_parse_ipv4("10.0.2", 6, &ip, NULL) == -1,
          "reject a short address");
    CHECK(net_parse_ipv4("10..2.15", 8, &ip, NULL) == -1,
          "reject an empty octet");

    CHECK(net_parse_cidr("10.0.2.15/24", 12, &ip, &prefix) == 0 &&
              ip == NET_IP4(10, 0, 2, 15) && prefix == 24,
          "parse a CIDR address");
    CHECK(net_parse_cidr("10.0.2.15/33", 12, &ip, &prefix) == -1,
          "reject a prefix above 32");
    CHECK(net_prefix_mask(24) == NET_IP4(255, 255, 255, 0), "prefix 24 mask");
    CHECK(net_prefix_mask(0) == 0 && net_prefix_mask(32) == 0xffffffffu,
          "prefix 0 and 32 masks");
}

static void test_ethernet(void)
{
    uint8_t frame[64];
    eth_hdr_t hdr;

    CHECK(eth_build(frame, sizeof(frame), peer_mac, test_mac,
                    NET_ETH_TYPE_IPV4) == NET_ETH_HLEN,
          "build a 14-byte Ethernet header");
    CHECK(eth_parse(frame, NET_ETH_HLEN, &hdr) == 0,
          "parse it back");
    CHECK(memcmp(hdr.dst, peer_mac, NET_MAC_LEN) == 0 &&
              memcmp(hdr.src, test_mac, NET_MAC_LEN) == 0 &&
              hdr.type == NET_ETH_TYPE_IPV4,
          "header fields survive the round trip");
    CHECK(eth_parse(frame, NET_ETH_HLEN - 1, &hdr) == -1,
          "reject a truncated Ethernet header");
    CHECK(eth_build(frame, 4, peer_mac, test_mac, NET_ETH_TYPE_ARP) == 0,
          "refuse to build into a too-small buffer");
}

static void test_arp_parse_build(void)
{
    uint8_t pkt[NET_ARP_PKT_LEN];
    arp_pkt_t out;

    CHECK(arp_build(pkt, sizeof(pkt), NET_ARP_OP_REQUEST, test_mac,
                    NET_IP4(10, 0, 2, 15), peer_mac,
                    NET_IP4(10, 0, 2, 2)) == NET_ARP_PKT_LEN,
          "build an ARP request");
    CHECK(arp_parse(pkt, sizeof(pkt), &out) == 0 && out.op == NET_ARP_OP_REQUEST &&
              memcmp(out.sha, test_mac, NET_MAC_LEN) == 0 &&
              out.spa == NET_IP4(10, 0, 2, 15) &&
              out.tpa == NET_IP4(10, 0, 2, 2),
          "parse it back");
    CHECK(arp_parse(pkt, sizeof(pkt) - 1, &out) == -1,
          "reject a truncated ARP message");

    pkt[1] = 2; /* hardware type 2: not Ethernet */
    CHECK(arp_parse(pkt, sizeof(pkt), &out) == -1,
          "reject a non-Ethernet hardware type");
}

static void test_arp_cache(void)
{
    arp_cache_t cache;
    uint8_t mac[NET_MAC_LEN];

    arp_cache_init(&cache);
    CHECK(!arp_cache_lookup(&cache, NET_IP4(10, 0, 2, 2), mac, 0),
          "empty cache misses");
    arp_cache_insert(&cache, NET_IP4(10, 0, 2, 2), peer_mac, 0);
    CHECK(arp_cache_lookup(&cache, NET_IP4(10, 0, 2, 2), mac, 0) &&
              memcmp(mac, peer_mac, NET_MAC_LEN) == 0,
          "inserted entry hits with the right MAC");
    CHECK(!arp_cache_lookup(&cache, NET_IP4(10, 0, 2, 2), mac,
                            NET_ARP_TTL_TICKS),
          "entry expires after the TTL");

    /* Fill more entries than the cache holds: the oldest is evicted. */
    for (uint32_t i = 0; i < NET_ARP_CACHE_SIZE + 2; i++)
    {
        uint8_t m[NET_MAC_LEN] = { 0, 0, 0, 0, 0, (uint8_t)i };

        arp_cache_insert(&cache, NET_IP4(10, 0, 3, i), m, 10 + i);
    }
    CHECK(!arp_cache_lookup(&cache, NET_IP4(10, 0, 2, 2), mac, 20),
          "old entry evicted by newer ones");
    CHECK(arp_cache_lookup(&cache, NET_IP4(10, 0, 3, NET_ARP_CACHE_SIZE + 1),
                           mac, 20),
          "newest entry still cached");
}

static void test_arp_receive_request(void)
{
    uint8_t frame[64];
    size_t len;
    arp_pkt_t reply;
    uint8_t mac[NET_MAC_LEN];

    setup_dev();
    len = build_arp_frame(frame, NET_ARP_OP_REQUEST, peer_mac,
                          NET_IP4(10, 0, 2, 2), dev.mac, dev.ip);
    net_receive(&dev, frame, len);

    CHECK(tx_count == 1, "an ARP request for us is answered");
    CHECK(arp_parse(tx_frame + NET_ETH_HLEN, tx_len - NET_ETH_HLEN, &reply) == 0 &&
              reply.op == NET_ARP_OP_REPLY &&
              reply.spa == dev.ip && reply.tpa == NET_IP4(10, 0, 2, 2) &&
              memcmp(reply.tha, peer_mac, NET_MAC_LEN) == 0,
          "the reply carries our address and the requester's");
    CHECK(arp_cache_lookup(&dev.arp, NET_IP4(10, 0, 2, 2), mac, now_ticks),
          "the requester is learned");
}

static void test_arp_receive_reply(void)
{
    uint8_t frame[64];
    uint8_t mac[NET_MAC_LEN];
    size_t len;

    setup_dev();
    len = build_arp_frame(frame, NET_ARP_OP_REPLY, peer_mac,
                          NET_IP4(10, 0, 2, 2), dev.mac, dev.ip);
    net_receive(&dev, frame, len);
    CHECK(tx_count == 0, "a reply is not answered");
    CHECK(arp_cache_lookup(&dev.arp, NET_IP4(10, 0, 2, 2), mac, now_ticks) &&
              memcmp(mac, peer_mac, NET_MAC_LEN) == 0,
          "a reply fills the cache");
    CHECK(dev.stats.arp_replies == 1, "reply counter");
}

static void test_arp_resolve(void)
{
    uint8_t mac[NET_MAC_LEN];

    setup_dev();
    CHECK(arp_resolve(&dev, NET_IP4(10, 0, 2, 2), mac) == -1,
          "resolve times out without an answer");

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    CHECK(arp_resolve(&dev, NET_IP4(10, 0, 2, 2), mac) == 0 &&
              memcmp(mac, peer_mac, NET_MAC_LEN) == 0,
          "resolve hits the cache");
}

static void test_ipv4_parse(void)
{
    uint8_t payload[16];
    uint8_t frame[128];
    ipv4_pkt_t pkt;
    size_t len;

    for (int i = 0; i < 16; i++)
        payload[i] = (uint8_t)i;

    len = build_ipv4_frame(frame, test_mac, NET_IP4(10, 0, 2, 15),
                          NET_IP4(10, 0, 2, 2), NET_IP_PROTO_ICMP, payload,
                          sizeof(payload));
    CHECK(ipv4_parse(frame, len, &pkt) == 0, "parse a valid IPv4 packet");
    CHECK(pkt.ihl == 5 && pkt.proto == NET_IP_PROTO_ICMP && pkt.ttl == 64 &&
              pkt.src == NET_IP4(10, 0, 2, 15) &&
              pkt.dst == NET_IP4(10, 0, 2, 2) &&
              pkt.payload_len == sizeof(payload) &&
              memcmp(pkt.payload, payload, sizeof(payload)) == 0,
          "all header fields and the payload are right");

    CHECK(ipv4_parse(frame, NET_ETH_HLEN + 19, &pkt) == -1,
          "reject a packet shorter than the minimum header");

    frame[NET_ETH_HLEN] = 0x65; /* version 6 */
    CHECK(ipv4_parse(frame, len, &pkt) == -1, "reject a non-IPv4 version");

    frame[NET_ETH_HLEN] = 0x44; /* IHL 4 */
    CHECK(ipv4_parse(frame, len, &pkt) == -1, "reject IHL < 5");

    frame[NET_ETH_HLEN] = 0x45;
    put_be16(frame + NET_ETH_HLEN + 2, (uint16_t)(len + 100));
    CHECK(ipv4_parse(frame, len, &pkt) == -1,
          "reject a total length beyond the real frame");

    put_be16(frame + NET_ETH_HLEN + 2, 10);
    CHECK(ipv4_parse(frame, len, &pkt) == -1,
          "reject a total length below the header length");

    len = build_ipv4_frame(frame, test_mac, NET_IP4(10, 0, 2, 15),
                          NET_IP4(10, 0, 2, 2), NET_IP_PROTO_ICMP, payload,
                          sizeof(payload));
    frame[NET_ETH_HLEN + 1] ^= 0xff; /* TOS: covered by the header checksum */
    CHECK(ipv4_parse(frame, len, &pkt) == -1, "reject a bad header checksum");

    len = build_ipv4_frame(frame, test_mac, NET_IP4(10, 0, 2, 15),
                          NET_IP4(10, 0, 2, 2), NET_IP_PROTO_ICMP, payload,
                          sizeof(payload));
    frame[NET_ETH_HLEN + 6] |= 0x20; /* MF */
    put_be16(frame + NET_ETH_HLEN + 10, 0);
    put_be16(frame + NET_ETH_HLEN + 10,
             net_checksum(frame + NET_ETH_HLEN, 20));
    CHECK(ipv4_parse(frame, len, &pkt) == -1, "reject a fragmented packet (MF)");
}

static void test_icmp_echo_request(void)
{
    uint8_t icmp[32];
    uint8_t frame[128];
    size_t icmp_len, len;
    ipv4_pkt_t pkt;

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);

    icmp_len = build_icmp(icmp, NET_ICMP_ECHO_REQUEST, 0x1234, 7);
    len = build_ipv4_frame(frame, dev.mac, NET_IP4(10, 0, 2, 2), dev.ip,
                           NET_IP_PROTO_ICMP, icmp, icmp_len);
    net_receive(&dev, frame, len);

    CHECK(tx_count == 1, "an echo request addressed to us is answered");
    CHECK(ipv4_parse(tx_frame, tx_len, &pkt) == 0 &&
              pkt.src == dev.ip && pkt.dst == NET_IP4(10, 0, 2, 2) &&
              pkt.proto == NET_IP_PROTO_ICMP,
          "the answer is an IPv4/ICMP packet back to the sender");
    CHECK(pkt.payload_len == icmp_len && pkt.payload[0] == NET_ICMP_ECHO_REPLY &&
              get_be16(pkt.payload + 4) == 0x1234 &&
              get_be16(pkt.payload + 6) == 7 &&
              net_checksum(pkt.payload, pkt.payload_len) == 0,
          "echo reply keeps id/seq and has a valid checksum");
    CHECK(dev.stats.icmp_requests == 1, "request counter");
}

static void test_icmp_bad_checksum(void)
{
    uint8_t icmp[32];
    uint8_t frame[128];
    size_t icmp_len, len;

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);

    icmp_len = build_icmp(icmp, NET_ICMP_ECHO_REQUEST, 0x1234, 7);
    icmp[8] ^= 0xff; /* payload no longer matches the checksum */
    len = build_ipv4_frame(frame, dev.mac, NET_IP4(10, 0, 2, 2), dev.ip,
                           NET_IP_PROTO_ICMP, icmp, icmp_len);
    net_receive(&dev, frame, len);

    CHECK(tx_count == 0, "a corrupt echo request is not answered");
    CHECK(dev.stats.bad_checksum == 1, "bad checksum counter");
}

/* Echo reply built from the request the stack just sent. */
static int inject_ping_reply(netdev_t *d)
{
    static int injected;
    ipv4_pkt_t req;
    uint8_t icmp[64];
    uint8_t frame[128];
    size_t icmp_len, len;

    if (injected || tx_count == 0)
        return 0;
    injected = 1;

    if (ipv4_parse(tx_frame, tx_len, &req) != 0 ||
        req.proto != NET_IP_PROTO_ICMP || req.payload_len > sizeof(icmp))
        return 0;

    icmp_len = req.payload_len;
    memcpy(icmp, req.payload, icmp_len);
    icmp[0] = NET_ICMP_ECHO_REPLY;
    put_be16(icmp + 2, 0);
    put_be16(icmp + 2, net_checksum(icmp, icmp_len));

    len = build_ipv4_frame(frame, d->mac, NET_IP4(10, 0, 2, 2), d->ip,
                           NET_IP_PROTO_ICMP, icmp, icmp_len);
    now_ticks += 5;
    net_receive(d, frame, len);
    return 1;
}

static void test_ping(void)
{
    uint32_t rtt = 0xffffffffu;

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    poll_hook = inject_ping_reply;
    CHECK(net_ping(NET_IP4(10, 0, 2, 2), 9, &rtt) == 0,
          "ping gets the matching echo reply");
    CHECK(rtt == 5 * 10000000u, "RTT is measured in nanoseconds");

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    tick_step = 1; /* time advances: the deadline is reached quickly */
    CHECK(net_ping(NET_IP4(10, 0, 2, 2), 10, &rtt) == -1,
          "ping times out when no reply arrives");
}

static void test_ipv4_send_oversized(void)
{
    static uint8_t big[NET_MTU];
    uint32_t before;

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    before = dev.stats.tx_dropped;
    CHECK(ipv4_send(&dev, NET_IP4(10, 0, 2, 2), NET_IP_PROTO_ICMP, big,
                    sizeof(big)) == -1,
          "an oversized payload is refused");
    CHECK(dev.stats.tx_dropped == before + 1, "and counted");
}

static void test_foreign_frames_ignored(void)
{
    uint8_t frame[64];
    static const uint8_t other_mac[NET_MAC_LEN] = { 1, 2, 3, 4, 5, 6 };
    uint8_t icmp[32];
    size_t icmp_len, len;

    setup_dev();
    icmp_len = build_icmp(icmp, NET_ICMP_ECHO_REQUEST, 1, 1);
    len = build_ipv4_frame(frame, other_mac, NET_IP4(10, 0, 2, 2), dev.ip,
                           NET_IP_PROTO_ICMP, icmp, icmp_len);
    net_receive(&dev, frame, len);
    CHECK(tx_count == 0, "a frame for another MAC is ignored");

    /* For us, but another IP: no ICMP answer (not a router). */
    len = build_ipv4_frame(frame, dev.mac, NET_IP4(10, 0, 2, 2),
                           NET_IP4(10, 0, 2, 99), NET_IP_PROTO_ICMP, icmp,
                           icmp_len);
    net_receive(&dev, frame, len);
    CHECK(tx_count == 0, "an IPv4 packet for another address is dropped");
}

static void test_registry(void)
{
    netdev_t a, b;

    setup_dev();

    memset(&a, 0, sizeof(a));
    a.name = "test1";
    a.send = fake_send;
    CHECK(net_register(&a) == 0, "a second device registers");
    CHECK(net_first() == &dev, "first device is the head");
    CHECK(net_find_ip(dev.ip) == &dev, "lookup by address");
    CHECK(net_find_ip(NET_IP4(1, 2, 3, 4)) == NULL, "unknown address misses");

    memset(&b, 0, sizeof(b));
    b.name = "test2";
    CHECK(net_register(&b) == -1, "a device without send is rejected");

    memset(&b, 0, sizeof(b));
    b.name = "test1";
    b.send = fake_send;
    CHECK(net_register(&b) == -1, "duplicate names are rejected");
}

/* ------------------------------------------------------------------ */
/* UDP                                                                 */
/* ------------------------------------------------------------------ */

/* The kernel CSPRNG is not linked here: the DNS code only needs any id. */
uint32_t random_u32(void)
{
    return 0x1234u;
}

static int udp_hits;
static uint32_t udp_last_src_ip;
static uint16_t udp_last_src_port;
static uint16_t udp_last_dst_port;
static void *udp_last_ctx;
static uint8_t udp_last_data[64];
static size_t udp_last_len;

static void udp_test_handler(uint32_t src_ip, uint16_t src_port,
                             uint16_t dst_port, const uint8_t *data,
                             size_t len, void *ctx)
{
    udp_hits++;
    udp_last_src_ip = src_ip;
    udp_last_src_port = src_port;
    udp_last_dst_port = dst_port;
    udp_last_ctx = ctx;
    udp_last_len = len;
    if (len <= sizeof(udp_last_data))
        memcpy(udp_last_data, data, len);
}

/* An IPv4/UDP frame from @src to @dst; @with_checksum == 0 leaves the
 * checksum field zero ("not computed", legal in IPv4). */
static size_t build_udp_frame(uint8_t *frame, uint32_t src, uint32_t dst,
                              uint16_t sport, uint16_t dport, const void *data,
                              size_t len, int with_checksum)
{
    uint8_t udp[600];
    const size_t ulen = NET_UDP_HLEN + len;
    uint16_t csum;

    put_be16(udp, sport);
    put_be16(udp + 2, dport);
    put_be16(udp + 4, (uint16_t)ulen);
    put_be16(udp + 6, 0);
    if (len)
        memcpy(udp + NET_UDP_HLEN, data, len);

    csum = udp_checksum(src, dst, udp, ulen);
    if (with_checksum)
        put_be16(udp + 6, csum == 0 ? 0xffff : csum);

    return build_ipv4_frame(frame, test_mac, src, dst, NET_IP_PROTO_UDP, udp,
                            ulen);
}

static void test_udp_checksum(void)
{
    uint8_t udp[NET_UDP_HLEN + 8];
    const uint32_t src = NET_IP4(10, 0, 2, 15);
    const uint32_t dst = NET_IP4(10, 0, 2, 3);
    uint16_t csum;

    memset(udp, 0, sizeof(udp));
    put_be16(udp, 0x1234);
    put_be16(udp + 2, NET_DNS_PORT);
    put_be16(udp + 4, sizeof(udp));
    memcpy(udp + NET_UDP_HLEN, "mupix", 5);

    csum = udp_checksum(src, dst, udp, sizeof(udp));
    put_be16(udp + 6, csum == 0 ? 0xffff : csum);
    CHECK(udp_checksum(src, dst, udp, sizeof(udp)) == 0,
          "a valid UDP checksum verifies to zero");
    CHECK(udp_checksum(src, dst, udp, sizeof(udp) - 1) != 0 ||
              net_checksum(udp, sizeof(udp) - 1) != 0,
          "a truncated datagram does not verify");

    udp[NET_UDP_HLEN] ^= 0xff;
    CHECK(udp_checksum(src, dst, udp, sizeof(udp)) != 0,
          "a corrupted datagram no longer verifies");
}

static void test_udp_send_zero_checksum(void)
{
    uint8_t probe[NET_UDP_HLEN + 2];
    const uint32_t dst = NET_IP4(10, 0, 2, 3);
    const uint16_t port = 0xabcd;
    ipv4_pkt_t pkt;
    int found = 0;

    setup_dev();
    arp_cache_insert(&dev.arp, dst, peer_mac, now_ticks);

    /* Find a payload whose computed checksum is exactly zero: it must be
     * transmitted as 0xFFFF because a zero field means "no checksum". */
    memset(probe, 0, sizeof(probe));
    put_be16(probe, port);
    put_be16(probe + 2, NET_DNS_PORT);
    put_be16(probe + 4, sizeof(probe));
    for (uint32_t x = 0; x < 0x10000u && !found; x++)
    {
        probe[NET_UDP_HLEN] = (uint8_t)(x >> 8);
        probe[NET_UDP_HLEN + 1] = (uint8_t)x;
        if (udp_checksum(dev.ip, dst, probe, sizeof(probe)) == 0)
            found = 1;
    }
    CHECK(found, "found a datagram whose UDP checksum is zero");
    CHECK(udp_send(dst, port, NET_DNS_PORT, probe + NET_UDP_HLEN, 2) == 0,
          "udp_send succeeds");
    CHECK(ipv4_parse(tx_frame, tx_len, &pkt) == 0 &&
              pkt.proto == NET_IP_PROTO_UDP &&
              pkt.payload_len == sizeof(probe),
          "the sent frame is IPv4/UDP with the expected length");
    CHECK(get_be16(pkt.payload + 6) == 0xffff,
          "a zero checksum is transmitted as 0xFFFF");
}

static void test_udp_receive(void)
{
    uint8_t frame[256];
    size_t len;
    static uint8_t marker;
    uint32_t before;

    setup_dev();
    udp_hits = 0;
    udp_last_len = 0;
    CHECK(udp_bind(4242, udp_test_handler, &marker) == 0, "bind a UDP port");
    CHECK(udp_bind(4242, udp_test_handler, &marker) == -1,
          "a port cannot be bound twice");

    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 4242,
                          "hello", 5, 1);
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 1 && udp_last_src_ip == NET_IP4(10, 0, 2, 3) &&
              udp_last_src_port == 5353 && udp_last_dst_port == 4242 &&
              udp_last_ctx == &marker && udp_last_len == 5 &&
              memcmp(udp_last_data, "hello", 5) == 0,
          "a datagram reaches the bound port with ports and payload");
    CHECK(dev.stats.udp_rx == 1, "UDP RX counter");

    /* No listener: dropped and counted. */
    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 9999,
                          "x", 1, 1);
    before = dev.stats.udp_dropped;
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 1 && dev.stats.udp_dropped == before + 1,
          "a datagram for an unbound port is dropped");

    /* Bad checksum. */
    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 4242,
                          "hello", 5, 1);
    frame[NET_ETH_HLEN + 20 + NET_UDP_HLEN] ^= 0xff;
    before = dev.stats.bad_checksum;
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 1 && dev.stats.bad_checksum == before + 1,
          "a bad UDP checksum is dropped and counted");

    /* UDP length below the header size. */
    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 4242,
                          "hello", 5, 1);
    put_be16(frame + NET_ETH_HLEN + 20 + 4, 4);
    before = dev.stats.udp_bad_length;
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 1 && dev.stats.udp_bad_length == before + 1,
          "a UDP length below 8 is dropped and counted");

    /* UDP length beyond the IPv4 payload. */
    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 4242,
                          "hello", 5, 1);
    put_be16(frame + NET_ETH_HLEN + 20 + 4, 500);
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 1 && dev.stats.udp_bad_length == before + 2,
          "a UDP length beyond the IPv4 payload is dropped and counted");

    /* A zero checksum means the sender did not compute one: accepted. */
    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), dev.ip, 5353, 4242,
                          "raw", 3, 0);
    net_receive(&dev, frame, len);
    CHECK(udp_hits == 2 && udp_last_len == 3,
          "a zero checksum is accepted in IPv4");

    udp_unbind(4242);
    CHECK(udp_bind(4242, udp_test_handler, &marker) == 0,
          "the port is free again after unbind");
    udp_unbind(4242);
}

/* ------------------------------------------------------------------ */
/* TCP                                                                 */
/* ------------------------------------------------------------------ */

static void test_tcp_header(void)
{
    uint8_t seg[64];
    tcp_hdr_t h;
    const uint8_t opts[4] = { 2, 4, 0x05, 0xb4 };
    size_t hlen;

    memset(seg, 0, sizeof(seg));
    hlen = tcp_build_header(seg, sizeof(seg), 1234, 80, 0x11223344u,
                            0x55667788u, NET_TCP_SYN, 0x1234, opts,
                            sizeof(opts));
    CHECK(hlen == NET_TCP_HLEN + 4,
          "TCP header with the MSS option is 24 bytes");
    CHECK(seg[12] == (6 << 4), "data offset counts the option words");
    CHECK(tcp_parse_header(seg, hlen + 3, &h) == 0 && h.src_port == 1234 &&
              h.dst_port == 80 && h.seq == 0x11223344u &&
              h.ack == 0x55667788u && h.flags == NET_TCP_SYN &&
              h.window == 0x1234 && h.options_len == 4 &&
              h.options[2] == 0x05 && h.data_len == 3,
          "parse back ports, sequence numbers, flags, window, options and data");

    CHECK(tcp_parse_header(seg, NET_TCP_HLEN - 1, &h) == -1,
          "reject a segment shorter than the fixed header");
    seg[12] = 4 << 4;
    CHECK(tcp_parse_header(seg, hlen, &h) == -1, "reject data offset < 5");
    seg[12] = 15 << 4;
    CHECK(tcp_parse_header(seg, hlen, &h) == -1,
          "reject a data offset beyond the segment");
    CHECK(tcp_build_header(seg, 10, 1, 2, 0, 0, 0, 0, NULL, 0) == 0,
          "refuse to build into a too-small buffer");
    CHECK(tcp_build_header(seg, sizeof(seg), 1, 2, 0, 0, 0, 0, NULL, 41) == 0,
          "refuse more than 40 bytes of options");
}

static void test_tcp_checksum(void)
{
    uint8_t seg[NET_TCP_HLEN + 7]; /* odd data length */
    const uint32_t src = NET_IP4(10, 0, 2, 15);
    const uint32_t dst = NET_IP4(10, 0, 2, 2);
    uint16_t csum;

    memset(seg, 0, sizeof(seg));
    put_be16(seg, 40000);
    put_be16(seg + 2, 80);
    seg[4] = 0xde; seg[5] = 0xad; seg[6] = 0xbe; seg[7] = 0xef;
    seg[8] = 0x12; seg[9] = 0x34; seg[10] = 0x56; seg[11] = 0x78;
    seg[12] = 5 << 4;
    seg[13] = NET_TCP_ACK;
    put_be16(seg + 14, 4096);
    memcpy(seg + NET_TCP_HLEN, "payload", 7);

    csum = tcp_checksum(src, dst, seg, sizeof(seg));
    put_be16(seg + 16, csum);
    CHECK(tcp_checksum(src, dst, seg, sizeof(seg)) == 0,
          "a valid TCP checksum verifies to zero (odd data length)");
    seg[NET_TCP_HLEN] ^= 0x01;
    CHECK(tcp_checksum(src, dst, seg, sizeof(seg)) != 0,
          "a corrupted TCP segment no longer verifies");
    CHECK(tcp_checksum(src, dst, seg, NET_TCP_HLEN - 1) == 0,
          "a segment shorter than the header has no checksum");
}

static void test_tcp_seq(void)
{
    CHECK(tcp_seq_lt(0xfffffffeu, 1u), "0xfffffffe < 1 across the wrap");
    CHECK(tcp_seq_lt(0xffffffffu, 2u), "0xffffffff < 2 across the wrap");
    CHECK(!tcp_seq_lt(1u, 0xfffffffeu), "the order is not plain unsigned <");
    CHECK(tcp_seq_le(7u, 7u) && tcp_seq_lt(7u, 8u) && !tcp_seq_lt(8u, 7u),
          "plain ordering away from the wrap");
    CHECK(tcp_seq_le(0xffffffffu, 0u), "0xffffffff <= 0 across the wrap");
}

static void test_tcp_window(void)
{
    CHECK(tcp_segment_len(10000, 1460, 5000) == 1460,
          "MSS caps the segment");
    CHECK(tcp_segment_len(1000, 1460, 5000) == 1000,
          "peer window caps the segment");
    CHECK(tcp_segment_len(10000, 1460, 100) == 100,
          "remaining data caps the segment");
    CHECK(tcp_segment_len(0, 1460, 100) == 0,
          "a zero window sends nothing");
    CHECK(tcp_segment_len(0xffffffffu, 0, 100) == 100,
          "mss 0 means no MSS cap");
}

/* Answer the client's SYN, data and FIN from the poll hook, so the real
 * state machine runs on the host: connect, send one byte and close. */
static int tcp_auto_mode; /* bit 0 SYN-ACK, bit 1 data ACK, bit 2 FIN-ACK */
static uint32_t tcp_peer_seq;

static int inject_tcp_reply(netdev_t *d)
{
    ipv4_pkt_t req;
    tcp_hdr_t h;
    uint8_t seg[64];
    uint8_t frame[128];
    size_t slen, flen;
    uint16_t csum;

    if (!tcp_auto_mode || tx_count == 0)
        return 0;
    if (ipv4_parse(tx_frame, tx_len, &req) != 0 ||
        req.proto != NET_IP_PROTO_TCP)
        return 0;
    if (tcp_parse_header(req.payload, req.payload_len, &h) != 0)
        return 0;

    if ((tcp_auto_mode & 1) && (h.flags & NET_TCP_SYN) &&
        !(h.flags & NET_TCP_ACK)) {
        tcp_peer_seq = 1000;
        slen = tcp_build_header(seg, sizeof(seg), h.dst_port, h.src_port,
                                tcp_peer_seq, h.seq + 1,
                                NET_TCP_SYN | NET_TCP_ACK, 4096, NULL, 0);
        tcp_auto_mode &= ~1;
    } else if ((tcp_auto_mode & 2) && (h.flags & NET_TCP_PSH)) {
        slen = tcp_build_header(seg, sizeof(seg), h.dst_port, h.src_port,
                                tcp_peer_seq + 1,
                                h.seq + (uint32_t)h.data_len, NET_TCP_ACK,
                                4096, NULL, 0);
        tcp_auto_mode &= ~2;
    } else if ((tcp_auto_mode & 4) && (h.flags & NET_TCP_FIN)) {
        slen = tcp_build_header(seg, sizeof(seg), h.dst_port, h.src_port,
                                tcp_peer_seq + 1, h.seq + 1,
                                NET_TCP_FIN | NET_TCP_ACK, 4096, NULL, 0);
        tcp_auto_mode &= ~4;
    } else {
        return 0;
    }

    csum = tcp_checksum(d->ip, NET_IP4(10, 0, 2, 2), seg, slen);
    put_be16(seg + 16, csum);
    flen = build_ipv4_frame(frame, test_mac, NET_IP4(10, 0, 2, 2), d->ip,
                           NET_IP_PROTO_TCP, seg, slen);
    net_receive(d, frame, flen);
    return 1;
}

static void test_tcp_handshake(void)
{
    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    tcp_auto_mode = 1 | 2 | 4;
    poll_hook = inject_tcp_reply;

    CHECK(tcp_connect(NET_IP4(10, 0, 2, 2), 80, 100) == 0,
          "connect completes on a SYN-ACK");
    CHECK(tcp_state() == NET_TCP_ESTABLISHED, "the connection is established");
    CHECK(tcp_send("x", 1) == 1, "one byte is sent and acknowledged");

    tcp_close();
    CHECK(tcp_state() == NET_TCP_TIME_WAIT, "close reaches TIME_WAIT");
    tcp_reset();
    poll_hook = NULL;
}

/* ------------------------------------------------------------------ */
/* DNS                                                                 */
/* ------------------------------------------------------------------ */

static size_t t_put16(uint8_t *p, size_t off, uint16_t v)
{
    put_be16(p + off, v);
    return off + 2;
}

static size_t t_put32(uint8_t *p, size_t off, uint32_t v)
{
    p[off] = (uint8_t)(v >> 24);
    p[off + 1] = (uint8_t)(v >> 16);
    p[off + 2] = (uint8_t)(v >> 8);
    p[off + 3] = (uint8_t)v;
    return off + 4;
}

static size_t t_put_name(uint8_t *p, size_t off, const char *name)
{
    while (*name)
    {
        const char *dot = name;
        size_t n;

        while (*dot && *dot != '.')
            dot++;
        n = (size_t)(dot - name);
        p[off++] = (uint8_t)n;
        memcpy(p + off, name, n);
        off += n;
        name = *dot ? dot + 1 : dot;
    }
    p[off++] = 0;
    return off;
}

/* Header plus the echoed question; answers are appended by the caller at
 * the returned offset.  The question always starts at offset 12, so
 * 0xC00C is a valid compression pointer to it. */
static size_t dns_begin(uint8_t *msg, uint16_t id, uint16_t flags,
                        const char *qname, uint16_t ancount)
{
    size_t off = 0;

    memset(msg, 0, 512);
    off = t_put16(msg, off, id);
    off = t_put16(msg, off, flags);
    off = t_put16(msg, off, 1);
    off = t_put16(msg, off, ancount);
    off = t_put16(msg, off, 0);
    off = t_put16(msg, off, 0);
    off = t_put_name(msg, off, qname);
    off = t_put16(msg, off, 1);
    off = t_put16(msg, off, 1);
    return off;
}

static size_t dns_answer_a(uint8_t *p, size_t off, int compressed,
                           const char *owner, uint32_t ip)
{
    if (compressed)
    {
        p[off++] = 0xc0;
        p[off++] = 0x0c;
    }
    else
    {
        off = t_put_name(p, off, owner);
    }
    off = t_put16(p, off, 1);
    off = t_put16(p, off, 1);
    off = t_put32(p, off, 60);
    off = t_put16(p, off, 4);
    return t_put32(p, off, ip);
}

static size_t dns_answer_cname(uint8_t *p, size_t off, int compressed,
                               const char *owner, const char *target)
{
    size_t rdlen_at, rdata;

    if (compressed)
    {
        p[off++] = 0xc0;
        p[off++] = 0x0c;
    }
    else
    {
        off = t_put_name(p, off, owner);
    }
    off = t_put16(p, off, 5);
    off = t_put16(p, off, 1);
    off = t_put32(p, off, 60);
    rdlen_at = off;
    off = t_put16(p, off, 0);
    rdata = off;
    off = t_put_name(p, off, target);
    put_be16(p + rdlen_at, (uint16_t)(off - rdata));
    return off;
}

static size_t dns_answer_aaaa(uint8_t *p, size_t off, const char *owner)
{
    off = t_put_name(p, off, owner);
    off = t_put16(p, off, 28);
    off = t_put16(p, off, 1);
    off = t_put32(p, off, 60);
    off = t_put16(p, off, 16);
    for (int i = 0; i < 16; i++)
        p[off++] = (uint8_t)i;
    return off;
}

static void test_dns_build_query(void)
{
    uint8_t msg[NET_DNS_MAX_MSG];
    char long_label[65];
    int n = dns_build_query("example.com", 0xbeef, msg, sizeof(msg));

    CHECK(n == 12 + 13 + 4, "query length: header + name + qtype/qclass");
    CHECK(get_be16(msg) == 0xbeef && get_be16(msg + 2) == 0x0100 &&
              get_be16(msg + 4) == 1 && get_be16(msg + 6) == 0,
          "query header: id, RD set, one question");
    CHECK(msg[12] == 7 && memcmp(msg + 13, "example", 7) == 0 && msg[20] == 3 &&
              memcmp(msg + 21, "com", 3) == 0 && msg[24] == 0,
          "qname is length-prefixed labels plus the root");
    CHECK(get_be16(msg + 25) == 1 && get_be16(msg + 27) == 1,
          "qtype A, qclass IN");
    CHECK(dns_build_query("example.com.", 1, msg, sizeof(msg)) == n,
          "a trailing dot is accepted");

    CHECK(dns_build_query("", 1, msg, sizeof(msg)) == -1,
          "an empty name is rejected");
    CHECK(dns_build_query("a..b", 1, msg, sizeof(msg)) == -1,
          "an empty label is rejected");
    CHECK(dns_build_query("example.com", 1, msg, 12) == -1,
          "a too-small buffer is rejected");

    memset(long_label, 'a', sizeof(long_label) - 1);
    long_label[sizeof(long_label) - 1] = '\0';
    CHECK(dns_build_query(long_label, 1, msg, sizeof(msg)) == -1,
          "a label longer than 63 is rejected");
}

static void test_dns_parse_a(void)
{
    uint8_t msg[512];
    uint32_t ip = 0;
    size_t off = dns_begin(msg, 0x1234, 0x8180, "example.com", 1);

    off = dns_answer_a(msg, off, 1, NULL, NET_IP4(93, 184, 216, 34));
    CHECK(dns_parse_response(msg, off, 0x1234, "example.com", &ip) == 0 &&
              ip == NET_IP4(93, 184, 216, 34),
          "parse an A answer with a compressed owner name");
    CHECK(dns_parse_response(msg, off, 0x1235, "example.com", &ip) == -EINVAL,
          "a mismatched id is rejected");
    CHECK(dns_parse_response(msg, off, 0x1234, "other.example", &ip) == -EINVAL,
          "a mismatched question echo is rejected");
    CHECK(dns_parse_response(msg, off - 2, 0x1234, "example.com", &ip) ==
              -EINVAL,
          "a truncated answer is rejected");

    off = dns_begin(msg, 0x2222, 0x8183, "example.com", 0);
    CHECK(dns_parse_response(msg, off, 0x2222, "example.com", &ip) == -ENOENT,
          "NXDOMAIN is -ENOENT");

    off = dns_begin(msg, 0x3333, 0x8182, "example.com", 0);
    CHECK(dns_parse_response(msg, off, 0x3333, "example.com", &ip) == -EIO,
          "SERVFAIL is -EIO");
}

static void test_dns_parse_cname(void)
{
    uint8_t msg[512];
    uint32_t ip = 0;
    size_t off = dns_begin(msg, 7, 0x8180, "www.example.com", 3);

    off = dns_answer_cname(msg, off, 1, NULL, "example.com");
    off = dns_answer_aaaa(msg, off, "example.com"); /* must be ignored */
    off = dns_answer_a(msg, off, 0, "example.com", NET_IP4(1, 2, 3, 4));
    CHECK(dns_parse_response(msg, off, 7, "www.example.com", &ip) == 0 &&
              ip == NET_IP4(1, 2, 3, 4),
          "a CNAME chain is followed and AAAA records are ignored");

    /* An A record that does not belong to the chain is not accepted. */
    off = dns_begin(msg, 8, 0x8180, "www.example.com", 2);
    off = dns_answer_cname(msg, off, 1, NULL, "example.com");
    off = dns_answer_a(msg, off, 0, "unrelated.test", NET_IP4(9, 9, 9, 9));
    CHECK(dns_parse_response(msg, off, 8, "www.example.com", &ip) == -ENOENT,
          "an A record outside the CNAME chain is ignored");
}

static void test_dns_parse_pointer_abuse(void)
{
    uint8_t msg[512];
    uint32_t ip = 0;
    size_t off, answer;

    /* Owner name is a pointer to itself. */
    off = dns_begin(msg, 9, 0x8180, "example.com", 1);
    answer = off;
    msg[off++] = 0xc0;
    msg[off++] = (uint8_t)answer;
    off = t_put16(msg, off, 1);
    off = t_put16(msg, off, 1);
    off = t_put32(msg, off, 60);
    off = t_put16(msg, off, 4);
    off = t_put32(msg, off, NET_IP4(5, 5, 5, 5));
    CHECK(dns_parse_response(msg, off, 9, "example.com", &ip) == -EINVAL,
          "a self-referential compression pointer is rejected");

    /* Owner name points forward (also a loop risk). */
    off = dns_begin(msg, 10, 0x8180, "example.com", 1);
    answer = off;
    msg[off++] = 0xc0;
    msg[off++] = (uint8_t)(answer + 4);
    off = t_put16(msg, off, 1);
    off = t_put16(msg, off, 1);
    off = t_put32(msg, off, 60);
    off = t_put16(msg, off, 4);
    off = t_put32(msg, off, NET_IP4(5, 5, 5, 5));
    CHECK(dns_parse_response(msg, off, 10, "example.com", &ip) == -EINVAL,
          "a forward compression pointer is rejected");

    /* A pointer past the end of the message. */
    off = dns_begin(msg, 11, 0x8180, "example.com", 1);
    answer = off;
    msg[off++] = 0xc0;
    msg[off++] = (uint8_t)(sizeof(msg) - 1);
    off = t_put16(msg, off, 1);
    off = t_put16(msg, off, 1);
    off = t_put32(msg, off, 60);
    off = t_put16(msg, off, 4);
    off = t_put32(msg, off, NET_IP4(5, 5, 5, 5));
    CHECK(dns_parse_response(msg, off, 11, "example.com", &ip) == -EINVAL,
          "a pointer outside the message is rejected");
}

/* Live resolver against the fake device: the poll hook answers the DNS
 * query the stack just sent. */
static int dns_inject_mode; /* 0 A answer, 1 NXDOMAIN, 2 no answer */
static int dns_injected;

static int inject_dns_reply(netdev_t *d)
{
    ipv4_pkt_t req;
    uint8_t reply[512];
    uint8_t frame[512];
    uint16_t id, sport;
    size_t off, len;

    if (dns_injected || tx_count == 0)
        return 0;
    if (ipv4_parse(tx_frame, tx_len, &req) != 0 ||
        req.proto != NET_IP_PROTO_UDP || req.payload_len < NET_UDP_HLEN + 12)
        return 0;

    sport = get_be16(req.payload);
    if (get_be16(req.payload + 2) != NET_DNS_PORT)
        return 0;
    id = get_be16(req.payload + NET_UDP_HLEN);

    dns_injected = 1;
    if (dns_inject_mode == 2)
        return 0;
    if (dns_inject_mode == 1)
    {
        off = dns_begin(reply, id, 0x8183, "example.com", 0);
    }
    else
    {
        off = dns_begin(reply, id, 0x8180, "example.com", 1);
        off = dns_answer_a(reply, off, 1, NULL, NET_IP4(93, 184, 216, 34));
    }

    len = build_udp_frame(frame, NET_IP4(10, 0, 2, 3), d->ip, NET_DNS_PORT,
                          sport, reply, off, 1);
    net_receive(d, frame, len);
    return 1;
}

static void test_dns_resolve_live(void)
{
    uint32_t ip = 0;

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 3), peer_mac, now_ticks);
    dns_set_server(NET_IP4(10, 0, 2, 3));
    dns_inject_mode = 0;
    dns_injected = 0;
    poll_hook = inject_dns_reply;
    CHECK(dns_resolve("example.com", &ip) == 0 &&
              ip == NET_IP4(93, 184, 216, 34),
          "dns_resolve obtains the A record over UDP");

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 3), peer_mac, now_ticks);
    dns_inject_mode = 1;
    dns_injected = 0;
    poll_hook = inject_dns_reply;
    CHECK(dns_resolve("example.com", &ip) == -ENOENT,
          "dns_resolve reports NXDOMAIN");

    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 3), peer_mac, now_ticks);
    dns_inject_mode = 2;
    dns_injected = 0;
    tick_step = 1; /* the 100-tick deadline passes quickly */
    poll_hook = inject_dns_reply;
    CHECK(dns_resolve("example.com", &ip) == -ETIMEDOUT,
          "dns_resolve times out when no answer arrives");
    dns_set_server(0);
}

static int blind_rst_phase;

static int inject_blind_rst_then_synack(netdev_t *d)
{
    ipv4_pkt_t req;
    tcp_hdr_t h;
    uint8_t seg[64];
    uint8_t frame[128];
    size_t slen, flen;
    uint16_t csum;

    if (tx_count == 0)
        return 0;
    if (ipv4_parse(tx_frame, tx_len, &req) != 0 ||
        req.proto != NET_IP_PROTO_TCP)
        return 0;
    if (tcp_parse_header(req.payload, req.payload_len, &h) != 0)
        return 0;

    if (blind_rst_phase == 0 && (h.flags & NET_TCP_SYN))
    {
        /* Off-path attacker injects RST with wrong ACK (must be ignored). */
        blind_rst_phase = 1;
        slen = tcp_build_header(seg, sizeof(seg), h.dst_port, h.src_port,
                                9999, h.seq + 12345,
                                NET_TCP_RST | NET_TCP_ACK, 4096, NULL, 0);
    }
    else if (blind_rst_phase == 1 && (h.flags & NET_TCP_SYN))
    {
        /* Legitimate peer answers with valid SYN-ACK. */
        blind_rst_phase = 2;
        slen = tcp_build_header(seg, sizeof(seg), h.dst_port, h.src_port,
                                2000, h.seq + 1,
                                NET_TCP_SYN | NET_TCP_ACK, 4096, NULL, 0);
    }
    else
    {
        return 0;
    }

    csum = tcp_checksum(d->ip, NET_IP4(10, 0, 2, 2), seg, slen);
    put_be16(seg + 16, csum);
    flen = build_ipv4_frame(frame, test_mac, NET_IP4(10, 0, 2, 2), d->ip,
                           NET_IP_PROTO_TCP, seg, slen);
    net_receive(d, frame, flen);
    return 1;
}

static void test_icmp_no_arp_recursion(void)
{
    /*
     * An ICMP echo request from a sender NOT in our ARP cache must NOT recurse
     * into arp_resolve()'s polling loop (which used to smash the kernel stack).
     */
    uint8_t icmp[32];
    uint8_t frame[128];
    size_t icmp_len, frame_len;

    setup_dev();
    /* Deliberately leave ARP cache empty for 10.0.2.99. */
    icmp_len = build_icmp(icmp, NET_ICMP_ECHO_REQUEST, 0x1234, 1);
    frame_len = build_ipv4_frame(frame, dev.mac, NET_IP4(10, 0, 2, 99),
                                 dev.ip, NET_IP_PROTO_ICMP, icmp, icmp_len);
    net_receive(&dev, frame, frame_len);
    CHECK(tx_count == 1,
          "uncached ICMP reply emits single ARP request without polling");
    CHECK(tx_count == 1 && get_be16(tx_frame + 12) == NET_ETH_TYPE_ARP,
          "emitted frame is ARP request");
}

static void test_tcp_syn_sent_blind_rst(void)
{
    /*
     * RFC 793 §3.4: a blind RST in SYN_SENT whose ACK != snd_nxt must be
     * ignored so the legitimate SYN-ACK still establishes the connection.
     */
    setup_dev();
    arp_cache_insert(&dev.arp, NET_IP4(10, 0, 2, 2), peer_mac, now_ticks);
    blind_rst_phase = 0;
    poll_hook = inject_blind_rst_then_synack;

    CHECK(tcp_connect(NET_IP4(10, 0, 2, 2), 80, 100) == 0,
          "SYN_SENT ignores blind RST with wrong ACK and completes handshake");
    CHECK(blind_rst_phase == 2 && tcp_state() == NET_TCP_ESTABLISHED,
          "both blind RST and SYN-ACK processed and connection established");
    tcp_reset();
    poll_hook = NULL;
}

int main(void)
{
    printf("net stack tests\n");

    test_checksum();
    test_byte_order();
    test_ip_text();
    test_ethernet();
    test_arp_parse_build();
    test_arp_cache();
    test_arp_receive_request();
    test_arp_receive_reply();
    test_arp_resolve();
    test_ipv4_parse();
    test_icmp_echo_request();
    test_icmp_no_arp_recursion();
    test_icmp_bad_checksum();
    test_ping();
    test_ipv4_send_oversized();
    test_foreign_frames_ignored();
    test_registry();
    test_udp_checksum();
    test_udp_send_zero_checksum();
    test_udp_receive();
    test_tcp_header();
    test_tcp_checksum();
    test_tcp_seq();
    test_tcp_window();
    test_tcp_handshake();
    test_tcp_syn_sent_blind_rst();
    test_dns_build_query();
    test_dns_parse_a();
    test_dns_parse_cname();
    test_dns_parse_pointer_abuse();
    test_dns_resolve_live();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
