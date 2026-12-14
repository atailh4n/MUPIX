#ifndef KERNEL_NET_H
#define KERNEL_NET_H

#include <stddef.h>
#include <stdint.h>

/*
 * Minimal IPv4 network stack.
 *
 * Layering:
 *
 *   driver --net_receive()--> ethernet --+--> arp
 *                                        +--> ipv4 --> icmp
 *
 * A driver fills a netdev_t (MAC, send/poll callbacks), registers it with
 * net_register() and hands every received Ethernet frame to
 * net_receive().  The stack never blocks the driver: waiting for an ARP
 * reply or an ICMP echo reply is a bounded loop that keeps calling
 * net_poll() (-> the driver's poll callback) until the answer arrives or
 * the deadline passes.
 *
 * IPv4 addresses are host-order 32-bit values built with NET_IP4(), so
 * 10.0.2.15 is 0x0a00020f.  On the wire they are big-endian; every packet
 * accessor converts explicitly and never relies on the host endianness.
 *
 * Nothing here trusts a length field: every parser takes the real frame
 * length and checks each header field against it before dereferencing.
 */

#define NET_MAC_LEN   6
#define NET_IPV4_LEN  4

#define NET_ETH_HLEN      14
#define NET_ETH_TYPE_IPV4 0x0800
#define NET_ETH_TYPE_ARP  0x0806

#define NET_IP_PROTO_ICMP 1

#define NET_MTU       1500
#define NET_MAX_FRAME (NET_ETH_HLEN + NET_MTU)

#define NET_MAX_DEVS 4

/* Host-order IPv4 address from four octets: NET_IP4(10, 0, 2, 15). */
#define NET_IP4(a, b, c, d)                                                     \
    ((((uint32_t)(a) & 0xffu) << 24) | (((uint32_t)(b) & 0xffu) << 16) |        \
     (((uint32_t)(c) & 0xffu) << 8) | ((uint32_t)(d) & 0xffu))

/* ARP cache: 8 entries, one minute at the 100 Hz kernel tick. */
#define NET_ARP_CACHE_SIZE 8
#define NET_ARP_TTL_TICKS  6000
#define NET_ARP_TIMEOUT_TICKS 100

/* Bounded waits: a tick deadline and a hard iteration budget, so a wait
 * still terminates when no timer is running (early boot) or the device
 * never answers. */
#define NET_WAIT_ITERS         10000000u
#define NET_PING_TIMEOUT_TICKS 100

typedef struct net_stats
{
    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t rx_dropped;
    uint32_t tx_dropped;
    uint32_t bad_checksum;
    uint32_t arp_requests;
    uint32_t arp_replies;
    uint32_t icmp_requests;
    uint32_t icmp_replies;
} net_stats_t;

typedef struct arp_entry
{
    uint32_t ip;
    uint8_t mac[NET_MAC_LEN];
    uint64_t expires; /* in net_ticks() units */
    uint8_t valid;
} arp_entry_t;

typedef struct arp_cache
{
    arp_entry_t entries[NET_ARP_CACHE_SIZE];
} arp_cache_t;

typedef struct netdev netdev_t;

struct netdev
{
    const char *name;
    uint8_t mac[NET_MAC_LEN];
    uint32_t ip;      /* host order */
    uint32_t netmask; /* host order */
    uint32_t gateway; /* host order */

    /* Send one complete Ethernet frame.  Returns 0 or a negative error. */
    int (*send)(netdev_t *dev, const void *frame, size_t len);
    /* Drain received frames once (non-blocking).  Returns the number of
     * frames delivered or a negative error.  May be NULL. */
    int (*poll)(netdev_t *dev);

    void *driver_data;
    arp_cache_t arp;
    net_stats_t stats;
    netdev_t *next;
};

/* ------------------------------------------------------------------ */
/* Registry and dispatcher                                             */
/* ------------------------------------------------------------------ */

/* Register a device; its ARP cache is initialised here.  The descriptor
 * must live for the lifetime of the kernel.  Returns 0 or -1. */
int net_register(netdev_t *dev);

/* First registered device, or NULL. */
netdev_t *net_first(void);

/* Device owning @ip (host order), or NULL. */
netdev_t *net_find_ip(uint32_t ip);

/* Forget every registered device (tests / re-initialisation). */
void net_reset(void);

/* Hand one received Ethernet frame to the stack. */
void net_receive(netdev_t *dev, const void *frame, size_t len);

/* Call the driver's poll callback once.  Returns its result, 0 when the
 * driver has no poll callback, or -1 without a device. */
int net_poll(netdev_t *dev);

/* Send a raw frame through the driver, updating the statistics. */
int net_send_frame(netdev_t *dev, const void *frame, size_t len);

/* Kernel tick source used for cache and RTT bookkeeping (100 Hz on the
 * boot timer).  The boot code points it at the platform timer; host tests
 * at a fake.  Returns 0 until a source is installed. */
uint64_t net_ticks(void);
void net_set_tick_source(uint64_t (*fn)(void));

/* ------------------------------------------------------------------ */
/* Byte order / checksum helpers                                       */
/* ------------------------------------------------------------------ */

uint16_t net_htons(uint16_t v);
uint16_t net_ntohs(uint16_t v);
uint32_t net_htonl(uint32_t v);
uint32_t net_ntohl(uint32_t v);

/*
 * Internet checksum over @len bytes, returned in host numeric order (store
 * it with net_htons()/put_be16).  A header that already carries a correct
 * checksum sums to 0.
 */
uint16_t net_checksum(const void *data, size_t len);

/* Parse "a.b.c.d" (len bytes available), advancing *consumed.  Returns 0
 * on success, -1 on a malformed address. */
int net_parse_ipv4(const char *s, size_t len, uint32_t *ip, size_t *consumed);

/* Parse "a.b.c.d/prefix" (prefix 0..32). */
int net_parse_cidr(const char *s, size_t len, uint32_t *ip,
                   unsigned *prefix);

/* Netmask for a prefix length (0..32). */
uint32_t net_prefix_mask(unsigned prefix);

/* ------------------------------------------------------------------ */
/* Ethernet                                                            */
/* ------------------------------------------------------------------ */

typedef struct eth_hdr
{
    uint8_t dst[NET_MAC_LEN];
    uint8_t src[NET_MAC_LEN];
    uint16_t type; /* host order */
} eth_hdr_t;

/* Parse a 14-byte Ethernet header; @len is the real frame length. */
int eth_parse(const uint8_t *frame, size_t len, eth_hdr_t *out);

/* Write the 14-byte header into @buf (cap >= 14).  Returns 14 or 0. */
size_t eth_build(uint8_t *buf, size_t cap, const uint8_t dst[NET_MAC_LEN],
                 const uint8_t src[NET_MAC_LEN], uint16_t type);

/* Send an Ethernet payload (builds the header). */
int ethernet_send(netdev_t *dev, const uint8_t dst[NET_MAC_LEN],
                  uint16_t type, const void *payload, size_t len);

/* Frame dispatcher (called by net_receive). */
void ethernet_receive(netdev_t *dev, const uint8_t *frame, size_t len);

/* ------------------------------------------------------------------ */
/* ARP                                                                 */
/* ------------------------------------------------------------------ */

#define NET_ARP_OP_REQUEST 1
#define NET_ARP_OP_REPLY   2
#define NET_ARP_PKT_LEN    28

typedef struct arp_pkt
{
    uint16_t op;
    uint8_t sha[NET_MAC_LEN];
    uint32_t spa; /* host order */
    uint8_t tha[NET_MAC_LEN];
    uint32_t tpa; /* host order */
} arp_pkt_t;

int arp_parse(const uint8_t *payload, size_t len, arp_pkt_t *out);
size_t arp_build(uint8_t *buf, size_t cap, uint16_t op,
                 const uint8_t sha[NET_MAC_LEN], uint32_t spa,
                 const uint8_t tha[NET_MAC_LEN], uint32_t tpa);

void arp_cache_init(arp_cache_t *cache);
/* 1 and the MAC when @ip is cached and not expired at @now. */
int arp_cache_lookup(const arp_cache_t *cache, uint32_t ip, uint8_t mac[NET_MAC_LEN],
                     uint64_t now);
void arp_cache_insert(arp_cache_t *cache, uint32_t ip,
                      const uint8_t mac[NET_MAC_LEN], uint64_t now);

/* Send a request for @ip on the broadcast address. */
void arp_request(netdev_t *dev, uint32_t ip);

/* Resolve @ip to a MAC, bounded by NET_ARP_TIMEOUT_TICKS /
 * NET_WAIT_ITERS.  Returns 0 or -1. */
int arp_resolve(netdev_t *dev, uint32_t ip, uint8_t mac[NET_MAC_LEN]);

void arp_receive(netdev_t *dev, const uint8_t *frame, size_t len);

/* ------------------------------------------------------------------ */
/* IPv4                                                                */
/* ------------------------------------------------------------------ */

typedef struct ipv4_pkt
{
    uint8_t ihl;
    uint8_t proto;
    uint8_t ttl;
    uint16_t id;
    uint16_t total_len;
    uint32_t src; /* host order */
    uint32_t dst; /* host order */
    const uint8_t *payload;
    size_t payload_len;
} ipv4_pkt_t;

/*
 * Validate an IPv4 packet inside an Ethernet frame: version 4, IHL >= 5,
 * total length within the real frame and >= the header, header checksum,
 * and no fragments (MF or offset; there is no reassembly).
 */
int ipv4_parse(const uint8_t *frame, size_t len, ipv4_pkt_t *out);

/* Build a 20-byte IPv4 header + payload into @buf.  Returns the total
 * packet length or 0 when it does not fit / is too large. */
size_t ipv4_build(uint8_t *buf, size_t cap, uint32_t src, uint32_t dst,
                  uint8_t proto, uint8_t ttl, uint16_t id,
                  const void *payload, size_t payload_len);

/* Send an IPv4 packet, resolving the next hop through ARP. */
int ipv4_send(netdev_t *dev, uint32_t dst, uint8_t proto, const void *payload,
              size_t len);

void ipv4_receive(netdev_t *dev, const uint8_t *frame, size_t len);

/* ------------------------------------------------------------------ */
/* ICMP                                                                */
/* ------------------------------------------------------------------ */

#define NET_ICMP_ECHO_REPLY   0
#define NET_ICMP_ECHO_REQUEST 8

/* Process an ICMP message (the IPv4 payload).  Echo requests addressed to
 * @dst are answered, echo replies matching a pending net_ping() complete
 * it. */
void icmp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                  uint32_t dst);

/* Drop any pending ping state (tests / re-initialisation). */
void icmp_reset(void);

/*
 * Send an echo request to @ip and wait for the matching reply.
 * @rtt_ticks receives the net_ticks() delta (0 when no tick source is
 * installed).  Returns 0 on a reply, -1 on send failure or timeout.
 */
int net_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ticks);

#endif /* KERNEL_NET_H */
