// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <libnet/net.h>
#include <libnet/platform.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * TCP (RFC 793), client side only and one connection at a time.
 *
 * There are no sockets yet: one connection per stack is driven by
 * the synchronous API in libnet/net.h.  Every call pumps net_poll() in a
 * bounded loop, so the stack is reachable exactly while an API call runs;
 * the retransmission timeout is therefore checked inside those loops
 * instead of from a timer interrupt (no threads, no timer hook).
 *
 * Sequence space:
 *   - the initial send sequence number (ISS) comes from net_random_u32();
 *   - every comparison uses signed-difference arithmetic (tcp_seq_lt), so
 *     the numbers stay ordered across the 32-bit wrap;
 *   - one data segment is outstanding at a time: snd_una..snd_nxt.
 *
 * Receive:
 *   - the header is validated (data offset >= 5, checksum over the IPv4
 *     pseudo-header) before anything is used;
 *   - only in-order data is accepted.  There is no reassembly in this
 *     first version: an out-of-order segment is dropped and re-ACKed, so
 *     the peer retransmits it;
 *   - accepted data goes into an 8 KiB ring that tcp_recv() drains; the
 *     advertised window is the ring's free space.
 *
 * Simplified model (documented, deliberate):
 *   - no TIME_WAIT linger: the state is kept until the next connect;
 *   - no window scaling, no SACK, no timestamps, no urgent data;
 *   - a peer FIN in ESTABLISHED is a half-close: buffered data stays
 *     readable and sending is still allowed until tcp_close();
 *   - RST is accepted when its sequence is plausible; the connection is
 *     then reported as -ECONNRESET (or -ECONNREFUSED during connect).
 */

#define TCP_EPHEMERAL_FIRST 49152u
#define TCP_EPHEMERAL_COUNT 16384u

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

/* ------------------------------------------------------------------ */
/* Pure helpers (host-tested)                                          */
/* ------------------------------------------------------------------ */

int tcp_seq_lt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

int tcp_seq_le(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

uint32_t tcp_segment_len(uint32_t peer_window, uint32_t mss,
                         uint32_t remaining)
{
    uint32_t n = remaining;

    if (mss != 0 && n > mss)
        n = mss;
    if (n > peer_window)
        n = peer_window;
    return n;
}

size_t tcp_build_header(uint8_t *buf, size_t cap, uint16_t src_port,
                        uint16_t dst_port, uint32_t seq, uint32_t ack,
                        uint8_t flags, uint16_t window,
                        const uint8_t *options, size_t options_len)
{
    const size_t opt_words = (options_len + 3) / 4;
    const size_t hlen = NET_TCP_HLEN + opt_words * 4;

    if (!buf || (options_len != 0 && !options) || options_len > 40)
        return 0;
    if (cap < hlen)
        return 0;

    memset(buf, 0, hlen);
    put_be16(buf + 0, src_port);
    put_be16(buf + 2, dst_port);
    put_be32(buf + 4, seq);
    put_be32(buf + 8, ack);
    buf[12] = (uint8_t)((hlen / 4) << 4); /* data offset, reserved zero */
    buf[13] = flags;
    put_be16(buf + 14, window);
    put_be16(buf + 16, 0); /* checksum filled by the caller */
    put_be16(buf + 18, 0); /* urgent pointer */
    if (options_len)
        memcpy(buf + NET_TCP_HLEN, options, options_len);
    return hlen;
}

int tcp_parse_header(const uint8_t *pkt, size_t len, tcp_hdr_t *out)
{
    size_t doff;

    if (!pkt || !out || len < NET_TCP_HLEN)
        return -1;

    doff = (size_t)(pkt[12] >> 4) * 4;
    if (doff < NET_TCP_HLEN || doff > len)
        return -1;

    out->src_port = get_be16(pkt + 0);
    out->dst_port = get_be16(pkt + 2);
    out->seq = get_be32(pkt + 4);
    out->ack = get_be32(pkt + 8);
    out->flags = pkt[13];
    out->window = get_be16(pkt + 14);
    out->checksum = get_be16(pkt + 16);
    out->urgent = get_be16(pkt + 18);
    out->options = pkt + NET_TCP_HLEN;
    out->options_len = doff - NET_TCP_HLEN;
    out->data = pkt + doff;
    out->data_len = len - doff;
    return 0;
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

uint16_t tcp_checksum(uint32_t src, uint32_t dst, const uint8_t *tcp,
                      size_t len)
{
    uint32_t sum = 0;

    if (!tcp || len < NET_TCP_HLEN || len > 0xffffu)
        return 0;

    /* Pseudo-header: src, dst, zero, protocol, TCP length.  Addresses are
     * host-order, so their big-endian words are the high/low halves. */
    sum += (src >> 16) & 0xffffu;
    sum += src & 0xffffu;
    sum += (dst >> 16) & 0xffffu;
    sum += dst & 0xffffu;
    sum += NET_IP_PROTO_TCP;
    sum += (uint32_t)(uint16_t)len;

    sum = sum16(sum, tcp, len);
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

/* MSS option (kind 2, length 4), or the RFC 1122 default. */
static uint32_t tcp_option_mss(const uint8_t *opt, size_t len)
{
    size_t i = 0;

    while (i < len)
    {
        const uint8_t kind = opt[i];

        if (kind == 0) /* end of options */
            break;
        if (kind == 1) /* no-op */
        {
            i++;
            continue;
        }
        if (i + 1 >= len)
            break;
        const uint8_t olen = opt[i + 1];

        if (olen < 2 || i + olen > len)
            break;
        if (kind == 2 && olen == 4)
        {
            const uint32_t mss = get_be16(opt + i + 2);

            if (mss != 0)
                return mss;
            break;
        }
        i += olen;
    }
    return NET_TCP_MSS_DEFAULT;
}

/* ------------------------------------------------------------------ */
/* Connection state                                                    */
/* ------------------------------------------------------------------ */

typedef struct tcp_conn
{
    int state;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint16_t local_port;

    /* Send side: iss is the SYN's sequence number; snd_una..snd_nxt is the
     * single outstanding segment (or the FIN). */
    uint32_t iss;
    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t snd_wnd;  /* peer's advertised window */
    uint32_t mss_peer; /* peer's MSS, clamped to what we can transmit */

    /* Receive side. */
    uint32_t irs;
    uint32_t rcv_nxt;
    uint32_t rcv_wnd_adv; /* window we last advertised */

    uint32_t rx_head; /* written by the receive path */
    uint32_t rx_tail; /* drained by tcp_recv() */
    uint8_t rx_buf[NET_TCP_RX_SIZE];

    uint8_t peer_closed; /* FIN received */
    uint8_t reset;       /* RST received */
    uint8_t fin_sent;
    uint32_t retries; /* handshake/FIN retransmissions */
} tcp_conn_t;

static tcp_conn_t conn;
static int tcp_in_receive; /* recursion guard: receive may send */
static int tcp_api_lock;   /* portable atomic lock serializing TCP API calls */

static void tcp_lock_acquire(void)
{
    unsigned spins = 0;
    while (__atomic_exchange_n(&tcp_api_lock, 1, __ATOMIC_ACQUIRE))
    {
        if (++spins >= 64u)
        {
            spins = 0;
            net_yield();
        }
        else
        {
            net_cpu_relax();
        }
    }
}

static void tcp_lock_release(void)
{
    __atomic_store_n(&tcp_api_lock, 0, __ATOMIC_RELEASE);
}

int tcp_state(void)
{
    return __atomic_load_n(&conn.state, __ATOMIC_ACQUIRE);
}

static void tcp_reset_locked(void)
{
    memset(&conn, 0, sizeof(conn));
    conn.state = NET_TCP_CLOSED;
}

void tcp_reset(void)
{
    tcp_lock_acquire();
    tcp_reset_locked();
    __atomic_store_n(&tcp_in_receive, 0, __ATOMIC_RELEASE);
    tcp_lock_release();
}

static uint32_t tcp_rx_used(void)
{
    return conn.rx_head - conn.rx_tail;
}

static uint32_t tcp_rx_free(void)
{
    return (uint32_t)NET_TCP_RX_SIZE - tcp_rx_used();
}

static uint16_t tcp_advertised_window(void)
{
    const uint32_t free_space = tcp_rx_free();

    return (uint16_t)(free_space > 0xffffu ? 0xffffu : free_space);
}

static size_t tcp_rx_push(const uint8_t *data, size_t len)
{
    const uint32_t mask = NET_TCP_RX_SIZE - 1;
    size_t n = len;
    const uint32_t free_space = tcp_rx_free();

    if (n > free_space)
        n = free_space;
    for (size_t i = 0; i < n; i++)
    {
        conn.rx_buf[conn.rx_head & mask] = data[i];
        conn.rx_head++;
    }
    return n;
}

static size_t tcp_rx_pop(void *buf, size_t max)
{
    const uint32_t mask = NET_TCP_RX_SIZE - 1;
    uint8_t *out = buf;
    size_t n = max;
    const uint32_t used = tcp_rx_used();

    if (n > used)
        n = used;
    for (size_t i = 0; i < n; i++)
    {
        out[i] = conn.rx_buf[conn.rx_tail & mask];
        conn.rx_tail++;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Transmit                                                            */
/* ------------------------------------------------------------------ */

static int tcp_send_seg(uint8_t flags, uint32_t seq, uint32_t ack,
                        const void *data, size_t len,
                        const uint8_t *options, size_t options_len)
{
    netdev_t *dev = net_first();
    uint8_t seg[NET_MTU - 20]; /* largest TCP segment an IPv4 packet carries */
    size_t hlen, total;
    uint16_t csum;

    if (!dev)
        return -ENODEV;
    if ((!data && len) || len > sizeof(seg) - NET_TCP_HLEN - options_len)
        return -EINVAL;

    hlen = tcp_build_header(seg, sizeof(seg), conn.local_port,
                            conn.remote_port, seq, ack, flags,
                            tcp_advertised_window(), options, options_len);
    if (hlen == 0)
        return -EINVAL;
    if (len)
        memcpy(seg + hlen, data, len);
    total = hlen + len;

    csum = tcp_checksum(dev->ip, conn.remote_ip, seg, total);
    put_be16(seg + 16, csum);

    if (ipv4_send(dev, conn.remote_ip, NET_IP_PROTO_TCP, seg, total) != 0)
        return -EIO;

    dev->stats.tcp_tx++;
    conn.rcv_wnd_adv = tcp_advertised_window();
    return 0;
}

static int tcp_send_ack(void)
{
    return tcp_send_seg(NET_TCP_ACK, conn.snd_nxt, conn.rcv_nxt, NULL, 0,
                        NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Receive                                                             */
/* ------------------------------------------------------------------ */

/*
 * Validate and process one TCP segment.  Runs in the net_poll() receive
 * path, so it must never block; it may send (ACKs), which is why a
 * recursion guard drops frames that arrive while a send resolves ARP.
 */
void tcp_receive(netdev_t *dev, const uint8_t *pkt, size_t len, uint32_t src,
                 uint32_t dst)
{
    tcp_hdr_t h;
    int need_ack = 0;

    if (!dev || !pkt)
        return;
    if (__atomic_exchange_n(&tcp_in_receive, 1, __ATOMIC_ACQ_REL))
    {
        dev->stats.tcp_dropped++;
        return;
    }
    if (tcp_parse_header(pkt, len, &h) != 0)
    {
        dev->stats.tcp_dropped++;
        goto out;
    }
    if (tcp_checksum(src, dst, pkt, len) != 0)
    {
        dev->stats.bad_checksum++;
        goto out;
    }
    if (conn.state == NET_TCP_CLOSED || src != conn.remote_ip ||
        h.src_port != conn.remote_port || h.dst_port != conn.local_port)
        goto out;

    dev->stats.tcp_rx++;

    /*
     * RFC 793 section 3.4: in SYN-SENT a RST is acceptable ONLY if ACK is
     * set and acknowledges our SYN (h.ack == conn.snd_nxt).  In synced
     * states require h.seq to lie inside our receive window.
     */
    if (h.flags & NET_TCP_RST)
    {
        int plausible;

        if (conn.state == NET_TCP_SYN_SENT)
        {
            plausible = (h.flags & NET_TCP_ACK) != 0 && h.ack == conn.snd_nxt;
        }
        else
        {
            plausible = !tcp_seq_lt(h.seq, conn.rcv_nxt) &&
                        tcp_seq_le(h.seq,
                                   conn.rcv_nxt + tcp_advertised_window());
        }

        if (plausible)
        {
            conn.reset = 1;
            conn.state = NET_TCP_CLOSED;
        }
        goto out;
    }

    if (conn.state == NET_TCP_SYN_SENT)
    {
        if ((h.flags & (NET_TCP_SYN | NET_TCP_ACK)) ==
                (NET_TCP_SYN | NET_TCP_ACK) &&
            h.ack == conn.snd_nxt)
        {
            conn.irs = h.seq;
            conn.rcv_nxt = h.seq + 1;
            conn.snd_una = h.ack;
            conn.snd_wnd = h.window;
            conn.mss_peer = tcp_option_mss(h.options, h.options_len);
            if (conn.mss_peer > NET_TCP_MSS_LOCAL)
                conn.mss_peer = NET_TCP_MSS_LOCAL;
            conn.state = NET_TCP_ESTABLISHED;
            tcp_send_ack();
        }
        goto out;
    }

    /* ACK processing.  An ACK beyond snd_nxt is invalid: answer with the
     * current state and ignore the segment (RFC 793).  Ignore stale ACKs
     * when updating snd_wnd so reordered old packets cannot shrink/poison it. */
    if (h.flags & NET_TCP_ACK)
    {
        if (tcp_seq_lt(conn.snd_nxt, h.ack))
        {
            tcp_send_ack();
            goto out;
        }
        if (!tcp_seq_lt(h.ack, conn.snd_una))
        {
            if (tcp_seq_lt(conn.snd_una, h.ack))
                conn.snd_una = h.ack;
            conn.snd_wnd = h.window;
        }

        if (conn.state == NET_TCP_FIN_WAIT_1 && conn.snd_una == conn.snd_nxt)
            conn.state = conn.peer_closed ? NET_TCP_TIME_WAIT
                                          : NET_TCP_FIN_WAIT_2;
    }

    /* In-order data only: no reassembly.  A partial fit is accepted (the
     * ACK covers it) and the rest is retransmitted by the peer. */
    if (h.data_len != 0)
    {
        if (h.seq == conn.rcv_nxt)
        {
            const size_t n = tcp_rx_push(h.data, h.data_len);

            conn.rcv_nxt += (uint32_t)n;
        }
        need_ack = 1;
    }

    if (h.flags & NET_TCP_FIN)
    {
        const uint32_t fin_seq = h.seq + (uint32_t)h.data_len;

        if (fin_seq == conn.rcv_nxt && !conn.peer_closed)
        {
            conn.rcv_nxt++;
            conn.peer_closed = 1;
            need_ack = 1;
            if (conn.state == NET_TCP_FIN_WAIT_1 &&
                conn.snd_una == conn.snd_nxt)
                conn.state = NET_TCP_TIME_WAIT;
            else if (conn.state == NET_TCP_FIN_WAIT_2)
                conn.state = NET_TCP_TIME_WAIT;
        }
        else
        {
            /* Duplicate or out of order FIN: re-ACK what we have. */
            need_ack = 1;
        }
    }

    if (need_ack)
        tcp_send_ack();

out:
    __atomic_store_n(&tcp_in_receive, 0, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

int tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ticks)
{
    netdev_t *dev = net_first();
    uint8_t mss_opt[4] = { 2, 4, 0, 0 };
    uint64_t deadline, rto;
    int rc = -ETIMEDOUT;

    if (!dev)
        return -ENODEV;
    if (port == 0)
        return -EINVAL;

    tcp_lock_acquire();

    /* One connection at a time: a new connect drops whatever is left. */
    tcp_reset_locked();

    conn.remote_ip = ip;
    conn.remote_port = port;
    conn.local_port = (uint16_t)(TCP_EPHEMERAL_FIRST +
                                net_random_u32() % TCP_EPHEMERAL_COUNT);
    conn.iss = net_random_u32();
    conn.snd_una = conn.iss;
    conn.snd_nxt = conn.iss + 1;
    conn.mss_peer = NET_TCP_MSS_DEFAULT;
    conn.snd_wnd = 0;
    conn.rcv_nxt = 0;
    conn.state = NET_TCP_SYN_SENT;

    put_be16(mss_opt + 2, (uint16_t)NET_TCP_MSS_LOCAL);
    if (tcp_send_seg(NET_TCP_SYN, conn.iss, 0, NULL, 0, mss_opt,
                     sizeof(mss_opt)) < 0)
    {
        tcp_reset_locked();
        tcp_lock_release();
        return -EIO;
    }

    deadline = net_ticks() + timeout_ticks;
    rto = net_ticks() + NET_TCP_RTO_TICKS;

    for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
    {
        const uint64_t now = net_ticks();

        net_poll(dev);
        if (conn.state == NET_TCP_ESTABLISHED)
        {
            tcp_lock_release();
            return 0;
        }
        if (conn.reset)
        {
            tcp_reset_locked();
            tcp_lock_release();
            return -ECONNREFUSED;
        }
        if (now >= deadline)
            break;
        if (now >= rto)
        {
            if (++conn.retries > NET_TCP_MAX_RETRIES)
                break;
            dev->stats.tcp_retransmits++;
            tcp_send_seg(NET_TCP_SYN, conn.iss, 0, NULL, 0, mss_opt,
                         sizeof(mss_opt));
            rto = now + NET_TCP_RTO_TICKS;
        }
    }

    tcp_reset_locked();
    tcp_lock_release();
    return rc;
}

int tcp_send(const void *buf, size_t len)
{
    netdev_t *dev = net_first();
    const uint8_t *data = buf;
    size_t done = 0;
    int rc = 0;

    if (!dev)
        return -ENODEV;
    if (!data && len)
        return -EINVAL;

    tcp_lock_acquire();
    if (conn.state != NET_TCP_ESTABLISHED)
    {
        rc = conn.reset ? -ECONNRESET : -ENOTCONN;
        goto out;
    }

    while (done < len)
    {
        uint32_t seg;

        if (conn.reset)
        {
            rc = -ECONNRESET;
            goto out;
        }
        if (conn.state != NET_TCP_ESTABLISHED)
        {
            rc = -ENOTCONN;
            goto out;
        }
        if (conn.peer_closed && conn.snd_una == conn.snd_nxt &&
            conn.snd_wnd == 0)
        {
            /* The peer is gone for good: nothing can be delivered. */
            rc = -EPIPE;
            goto out;
        }

        seg = tcp_segment_len(conn.snd_wnd, conn.mss_peer,
                              (uint32_t)(len - done));
        if (seg == 0)
        {
            /* Zero window: wait for an update, probing after each RTO. */
            const uint64_t deadline = net_ticks() +
                NET_TCP_ZERO_WINDOW_TIMEOUT_TICKS;
            uint64_t probe = net_ticks() + NET_TCP_RTO_TICKS;
            int opened = 0;

            for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
            {
                const uint64_t now = net_ticks();

                net_poll(dev);
                if (conn.reset)
                {
                    rc = -ECONNRESET;
                    goto out;
                }
                if (conn.snd_wnd != 0)
                {
                    opened = 1;
                    break;
                }
                if (now >= deadline)
                {
                    rc = -ETIMEDOUT;
                    goto out;
                }
                if (now >= probe)
                {
                    /* Window probe: a pure ACK makes the peer re-announce
                     * its window. */
                    tcp_send_ack();
                    probe = now + NET_TCP_RTO_TICKS;
                }
            }
            if (!opened)
            {
                rc = -ETIMEDOUT;
                goto out;
            }
            continue;
        }

        conn.snd_nxt = conn.snd_una + seg;

        if (tcp_send_seg(NET_TCP_ACK | NET_TCP_PSH, conn.snd_una,
                         conn.rcv_nxt, data + done, seg, NULL, 0) < 0)
        {
            rc = -EIO;
            goto out;
        }

        {
            const uint32_t seq0 = conn.snd_una;
            uint64_t rto = net_ticks() + NET_TCP_RTO_TICKS;
            uint32_t retries = 0;

            for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
            {
                const uint64_t now = net_ticks();

                net_poll(dev);
                if (conn.reset)
                {
                    rc = -ECONNRESET;
                    goto out;
                }
                if (conn.state != NET_TCP_ESTABLISHED)
                {
                    rc = -ENOTCONN;
                    goto out;
                }
                if (conn.snd_una == conn.snd_nxt)
                    break;
                if (now >= rto)
                {
                    const uint32_t acked = conn.snd_una - seq0;
                    const uint32_t left = conn.snd_nxt - conn.snd_una;

                    if (++retries > NET_TCP_MAX_RETRIES)
                    {
                        tcp_reset_locked();
                        rc = -ETIMEDOUT;
                        goto out;
                    }
                    /* Defensive bounds check against corrupted sequence state. */
                    if (acked > seg || left == 0 || left > seg - acked)
                    {
                        tcp_reset_locked();
                        rc = -ECONNRESET;
                        goto out;
                    }
                    dev->stats.tcp_retransmits++;
                    tcp_send_seg(NET_TCP_ACK | NET_TCP_PSH, conn.snd_una,
                                 conn.rcv_nxt, data + done + acked, left,
                                 NULL, 0);
                    rto = now + NET_TCP_RTO_TICKS;
                }
            }
            if (conn.snd_una != conn.snd_nxt)
            {
                tcp_reset_locked();
                rc = -ETIMEDOUT;
                goto out;
            }
        }

        done += seg;
    }

    rc = (int)len;
out:
    tcp_lock_release();
    return rc;
}

static int tcp_should_send_window_update(void)
{
    const uint32_t free_now = tcp_rx_free();

    if (conn.rcv_wnd_adv == 0 && free_now != 0)
        return 1;
    if (free_now > conn.rcv_wnd_adv &&
        free_now - conn.rcv_wnd_adv >= NET_TCP_MSS_LOCAL)
        return 1;
    return 0;
}

int tcp_recv(void *buf, size_t max, uint32_t timeout_ticks)
{
    netdev_t *dev = net_first();
    uint64_t deadline;
    size_t n;
    int rc = -ETIMEDOUT;

    if (!dev)
        return -ENODEV;
    if (!buf && max)
        return -EINVAL;

    tcp_lock_acquire();

    n = tcp_rx_pop(buf, max);
    if (n != 0)
    {
        if (tcp_should_send_window_update())
            tcp_send_ack(); /* window update */
        rc = (int)n;
        goto out;
    }
    if (conn.reset)
    {
        rc = -ECONNRESET;
        goto out;
    }
    if (conn.peer_closed)
    {
        rc = 0;
        goto out;
    }
    if (conn.state != NET_TCP_ESTABLISHED &&
        conn.state != NET_TCP_FIN_WAIT_1 && conn.state != NET_TCP_FIN_WAIT_2)
    {
        rc = -ENOTCONN;
        goto out;
    }

    deadline = net_ticks() + timeout_ticks;
    for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
    {
        net_poll(dev);

        n = tcp_rx_pop(buf, max);
        if (n != 0)
        {
            if (tcp_should_send_window_update())
                tcp_send_ack();
            rc = (int)n;
            goto out;
        }
        if (conn.reset)
        {
            rc = -ECONNRESET;
            goto out;
        }
        if (conn.peer_closed)
        {
            rc = 0;
            goto out;
        }
        if (net_ticks() >= deadline)
            break;
    }

out:
    tcp_lock_release();
    return rc;
}

void tcp_close(void)
{
    netdev_t *dev = net_first();
    uint64_t deadline, rto;

    tcp_lock_acquire();

    if (!dev || conn.state == NET_TCP_CLOSED)
    {
        tcp_reset_locked();
        tcp_lock_release();
        return;
    }

    if (conn.state == NET_TCP_ESTABLISHED)
    {
        conn.fin_sent = 1;
        conn.retries = 0;
        if (tcp_send_seg(NET_TCP_FIN | NET_TCP_ACK, conn.snd_nxt,
                         conn.rcv_nxt, NULL, 0, NULL, 0) < 0)
        {
            tcp_reset_locked();
            tcp_lock_release();
            return;
        }
        conn.snd_nxt++;
        conn.state = NET_TCP_FIN_WAIT_1;
    }
    else if (conn.state == NET_TCP_FIN_WAIT_2 && conn.peer_closed)
    {
        conn.state = NET_TCP_TIME_WAIT;
    }

    deadline = net_ticks() + NET_TCP_CLOSE_TIMEOUT_TICKS;
    rto = net_ticks() + NET_TCP_RTO_TICKS;

    for (uint32_t i = 0; i < NET_WAIT_ITERS; i++)
    {
        const uint64_t now = net_ticks();

        net_poll(dev);
        if (conn.state == NET_TCP_TIME_WAIT || conn.reset)
            break;
        if (now >= deadline)
            break;
        if (conn.fin_sent && conn.snd_una != conn.snd_nxt && now >= rto)
        {
            if (conn.retries >= NET_TCP_MAX_RETRIES)
                break;
            conn.retries++;
            dev->stats.tcp_retransmits++;
            tcp_send_seg(NET_TCP_FIN | NET_TCP_ACK, conn.snd_una,
                         conn.rcv_nxt, NULL, 0, NULL, 0);
            rto = now + NET_TCP_RTO_TICKS;
        }
    }

    /*
     * TIME_WAIT is kept (duplicate FINs are still ACKed) until the next
     * connect resets the connection.  Any other outcome means the peer
     * stopped answering: drop the connection.
     */
    if (conn.state != NET_TCP_TIME_WAIT)
        tcp_reset_locked();
    else
        conn.fin_sent = 0;

    tcp_lock_release();
}
