// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_NET_H
#define MUPIX_NET_H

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
#define NET_IP_PROTO_TCP  6
#define NET_IP_PROTO_UDP  17

#define NET_MTU       1500
#define NET_MAX_FRAME (NET_ETH_HLEN + NET_MTU)

#define NET_MAX_DEVS 4

/* Host-order IPv4 address from four octets: NET_IP4(10, 0, 2, 15). */
#define NET_IP4(a, b, c, d)                                                     \
    ((((uint32_t)(a) & 0xffu) << 24) | (((uint32_t)(b) & 0xffu) << 16) |        \
     (((uint32_t)(c) & 0xffu) << 8) | ((uint32_t)(d) & 0xffu))

/* ARP cache: 8 entries, one minute at the 100 Hz tick. */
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
    uint32_t udp_rx;
    uint32_t udp_tx;
    uint32_t udp_bad_length;
    uint32_t udp_dropped; /* no registered port for the datagram */
    uint32_t tcp_rx;
    uint32_t tcp_tx;
    uint32_t tcp_retransmits;
    uint32_t tcp_dropped; /* no connection, bad header or out of order */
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
 * must live for the lifetime of the stack.  Returns 0 or -1. */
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

/* Optional scheduler yield hook so long-held net locks yield instead of
 * spinning for seconds under SMP contention; host tests leave it NULL. */
void net_set_yield_hook(void (*fn)(void));
void net_yield(void);

static inline void net_cpu_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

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

/* Non-zero while executing inside net_receive() (prevents RX->ARP->poll recursion). */
int net_in_rx(void);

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
 * @rtt_ns (may be NULL) receives the round-trip time in nanoseconds from
 * the monotonic clock - sub-tick on riscv64 (rdtime), one tick (10 ms) on
 * i386 where no calibrated sub-tick source exists.
 * Returns 0 on a reply, -1 on send failure or timeout.
 */
int net_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns);

/* ------------------------------------------------------------------ */
/* UDP                                                                 */
/* ------------------------------------------------------------------ */

#define NET_UDP_HLEN  8
#define NET_UDP_PORTS 16

/*
 * A received-datagram handler.  It runs synchronously in the receive path
 * (inside net_poll()) and @data is only valid for the duration of the
 * call.  @ctx is whatever udp_bind() stored.
 */
typedef void (*udp_handler_t)(uint32_t src_ip, uint16_t src_port,
                              uint16_t dst_port, const uint8_t *data,
                              size_t len, void *ctx);

/* Clear every registered port (net_reset / tests). */
void udp_reset(void);

/* Register @port (1..65535) for @handler.  Returns 0, or -1 when the port
 * is taken or the table is full. */
int udp_bind(uint16_t port, udp_handler_t handler, void *ctx);

/* Drop the registration for @port (no-op when it is not bound). */
void udp_unbind(uint16_t port);

/*
 * Internet checksum of a UDP datagram: the IPv4 pseudo-header (@src, @dst,
 * protocol 17, @len) followed by the 8-byte header and the data.  @udp is
 * the complete datagram.  Returns the value to store in the checksum
 * field.  RFC 768: a computed zero must be transmitted as 0xFFFF (zero
 * means "no checksum" in IPv4) and a zero field on input means the sender
 * did not compute one.
 */
uint16_t udp_checksum(uint32_t src, uint32_t dst, const uint8_t *udp,
                     size_t len);

/* Send a datagram through the first net device.  Returns 0 or a negative
 * errno (-ENODEV without a device, -EINVAL when it does not fit). */
int udp_send(uint32_t dst, uint16_t src_port, uint16_t dst_port,
             const void *data, size_t len);

/* IPv4 payload dispatcher. */
void udp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                 uint32_t dst);

/* ------------------------------------------------------------------ */
/* TCP                                                                 */
/* ------------------------------------------------------------------ */

#define NET_TCP_HLEN 20

/* Flag bits (byte 13 of the header). */
#define NET_TCP_FIN 0x01
#define NET_TCP_SYN 0x02
#define NET_TCP_RST 0x04
#define NET_TCP_PSH 0x08
#define NET_TCP_ACK 0x10
#define NET_TCP_URG 0x20

/* Default peer MSS when the SYN-ACK carries no MSS option (RFC 1122). */
#define NET_TCP_MSS_DEFAULT 536
/* Largest segment we can send: 1500 MTU - 20 IPv4 - 20 TCP. */
#define NET_TCP_MSS_LOCAL 1460
/* Receive ring the API drains; also the largest window we advertise. */
#define NET_TCP_RX_SIZE 8192
/* Retransmission timeout and the retry budget (100 Hz ticks). */
#define NET_TCP_RTO_TICKS 100
#define NET_TCP_MAX_RETRIES 3
/* Default connect timeout used by the syscall wrapper. */
#define NET_TCP_CONNECT_TIMEOUT_TICKS 300
/* How long close() waits for the FIN handshake to finish. */
#define NET_TCP_CLOSE_TIMEOUT_TICKS 300
/* How long send() waits on a zero window before giving up. */
#define NET_TCP_ZERO_WINDOW_TIMEOUT_TICKS 1000

/* Connection states; the API reports them through tcp_state(). */
#define NET_TCP_CLOSED      0
#define NET_TCP_SYN_SENT    1
#define NET_TCP_ESTABLISHED 2
#define NET_TCP_FIN_WAIT_1  3
#define NET_TCP_FIN_WAIT_2  4
#define NET_TCP_TIME_WAIT   5

typedef struct tcp_hdr
{
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
    const uint8_t *options;
    size_t options_len;
    const uint8_t *data;
    size_t data_len;
} tcp_hdr_t;

/*
 * Pure header helpers (host-tested: tests/test_net.c).
 *
 * tcp_build_header writes a header (with an optional options area padded to
 * a 4-byte boundary) and returns its length, or 0 when it does not fit.
 * tcp_parse_header validates the data offset against the real segment
 * length and splits out options and data.  tcp_checksum is the internet
 * checksum over the IPv4 pseudo-header (protocol 6) plus the segment.
 * tcp_seq_lt/tcp_seq_le compare sequence numbers with signed-difference
 * arithmetic, so they stay correct across the 32-bit wrap.
 * tcp_segment_len is the amount of data one segment may carry: the
 * smallest of the peer window, the MSS and the remaining data.
 */
size_t tcp_build_header(uint8_t *buf, size_t cap, uint16_t src_port,
                        uint16_t dst_port, uint32_t seq, uint32_t ack,
                        uint8_t flags, uint16_t window,
                        const uint8_t *options, size_t options_len);
int tcp_parse_header(const uint8_t *pkt, size_t len, tcp_hdr_t *out);
uint16_t tcp_checksum(uint32_t src, uint32_t dst, const uint8_t *tcp,
                      size_t len);
int tcp_seq_lt(uint32_t a, uint32_t b);
int tcp_seq_le(uint32_t a, uint32_t b);
uint32_t tcp_segment_len(uint32_t peer_window, uint32_t mss,
                         uint32_t remaining);

/*
 * Minimal TCP client, one connection at a time (a stack-global
 * connection, no sockets yet).
 *
 *   tcp_connect(ip, port, timeout_ticks)  active open; 0 or -errno
 *                                        (-ETIMEDOUT, -ECONNREFUSED,
 *                                         -ENODEV)
 *   tcp_send(buf, len)                   send all bytes; len or -errno
 *   tcp_recv(buf, max, timeout_ticks)     bytes, 0 on an orderly close,
 *                                        -ECONNRESET after a RST,
 *                                        -ETIMEDOUT
 *   tcp_close()                          FIN handshake (bounded)
 *   tcp_state()                          NET_TCP_* for diagnostics
 *   tcp_reset()                          drop the connection (net_reset)
 *
 * The calls are synchronous: they pump net_poll() in a bounded loop, so a
 * reply is only seen while one of them runs.  There are no threads and no
 * background timer; the retransmission timeout is checked inside those
 * loops.  Incoming data is buffered in an 8 KiB ring (no reassembly: an
 * out-of-order segment is dropped and re-ACKed).  A peer FIN in
 * ESTABLISHED is a half-close: buffered data stays readable and
 * tcp_close() later completes the handshake.
 */
int tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ticks);
int tcp_send(const void *buf, size_t len);
int tcp_recv(void *buf, size_t max, uint32_t timeout_ticks);
void tcp_close(void);
int tcp_state(void);
void tcp_reset(void);

/* IPv4 payload dispatcher. */
void tcp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                 uint32_t dst);

/* ------------------------------------------------------------------ */
/* DNS resolver                                                        */
/* ------------------------------------------------------------------ */

#define NET_DNS_PORT          53
#define NET_DNS_MAX_MSG       512
#define NET_DNS_MAX_NAME      256
#define NET_DNS_MAX_JUMPS     16
#define NET_DNS_RETRIES       2
#define NET_DNS_TIMEOUT_TICKS 100

/*
 * Server used by dns_resolve().  QEMU user-mode networking answers on
 * 10.0.2.3; the riscv64 bootargs can override it with dns=a.b.c.d.
 * dns_set_server(0) restores the default.
 */
void dns_set_server(uint32_t ip);
uint32_t dns_server(void);
void dns_set_server_port(uint16_t port);
uint16_t dns_server_port(void);

/*
 * Build a standard recursive query for @name (one question, type A,
 * class IN) into @buf.  Returns the message length, or -1 for an invalid
 * name or a buffer that is too small.  Pure: no kernel state.
 */
int dns_build_query(const char *name, uint16_t id, uint8_t *buf, size_t cap);

/*
 * Parse a response for @id/@name.  The id, the QR bit, the question echo
 * and the A/CNAME answer chain are checked; compression pointers are
 * followed with a bounded jump count and must always point backwards and
 * stay inside the message.  On success stores the address in @ip_out and
 * returns 0.  Errors: -ENOENT (NXDOMAIN or no A record), -EIO (other
 * RCODE), -EINVAL (malformed or not the reply we asked for).
 * Pure: no kernel state.
 */
int dns_parse_response(const uint8_t *msg, size_t len, uint16_t id,
                       const char *name, uint32_t *ip_out);

/*
 * Resolve @name over UDP with a bounded retry (NET_DNS_RETRIES attempts,
 * NET_DNS_TIMEOUT_TICKS each).  Returns 0, or -ENODEV (no net device),
 * -EINVAL (bad name), -ENOENT (NXDOMAIN), -ETIMEDOUT (no answer).
 */
int dns_resolve(const char *name, uint32_t *ip_out);
int dns_resolve_server(const char *name, uint32_t server_ip,
                       uint16_t server_port, uint32_t *ip_out);

#endif /* MUPIX_NET_H */
