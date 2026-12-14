/**
 * Host-side tests for the minimal IPv4 stack (kernel/net/*.c).
 *
 * The real stack is compiled and driven with synthetic Ethernet frames: a
 * fake netdev captures everything the stack sends and a poll hook injects
 * frames back.  Every parser is fed valid, truncated and corrupted input;
 * a wrong length field must never make it read past the real frame.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/net.h>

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
    CHECK(rtt == 5, "RTT is measured in ticks");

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
    test_icmp_bad_checksum();
    test_ping();
    test_ipv4_send_oversized();
    test_foreign_frames_ignored();
    test_registry();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
