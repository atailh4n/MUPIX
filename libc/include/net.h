/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef LIBC_NET_H
#define LIBC_NET_H

#include <stdint.h>

/*
 * Minimal network interface for userland.
 *
 * IPv4 addresses are host-order 32-bit values: 10.0.2.15 is 0x0a00020f
 * (the kernel's NET_IP4 convention), so they can be compared and passed
 * straight to net_ping().
 *
 * net_resolve() and net_ping() are syscalls 70 and 71, a temporary
 * interface until MUPIX grows a socket API (see sdk/ABI.md).  Like every
 * libc wrapper they return -1 and set errno on failure:
 *
 *   net_resolve: ENOENT (name does not exist), ETIMEDOUT (DNS timeout),
 *                ENODEV (no network device), EINVAL (bad name)
 *   net_ping:    ETIMEDOUT (no reply), ENODEV (no network device)
 */

/* Parse "a.b.c.d" into @ip_out.  Returns 0 or -1 (malformed / not full). */
int net_aton(const char *s, uint32_t *ip_out);

/* Format @ip as "a.b.c.d" into @buf (at least 16 bytes); returns @buf. */
const char *net_ntoa(uint32_t ip, char *buf);

/* Resolve @name with DNS and store the A record in @ip_out.  0 or -1. */
int net_resolve(const char *name, uint32_t *ip_out);

/*
 * Send one ICMP echo request to @ip and wait for the reply.  @seq is
 * truncated to 16 bits; @rtt_ns_out (may be NULL) receives the round
 * trip in 100 Hz kernel ticks.  Returns 0 or -1.
 */
int net_ping(uint32_t ip, uint32_t seq, uint32_t *rtt_ns_out);

/*
 * Experimental TCP client (syscalls 72..75, one kernel-global
 * connection).  Temporary until a socket API exists, like net_resolve/
 * net_ping.  All return -1 with errno set on failure:
 *
 *   net_connect(ip, port)          0; ECONNREFUSED, ETIMEDOUT, ENODEV
 *   net_send(buf, len)             bytes sent; ECONNRESET, ENOTCONN, EPIPE
 *   net_recv(buf, max, timeout)     bytes, 0 on an orderly close;
 *                                  ECONNRESET, ETIMEDOUT, ENOTCONN
 *   net_disconnect()               0
 *
 * @port is 1..65535 and @timeout is in 100 Hz ticks.
 */
int net_connect(uint32_t ip, uint32_t port);
int net_send(const void *buf, uint32_t len);
int net_recv(void *buf, uint32_t max, uint32_t timeout_ticks);
int net_disconnect(void);

#endif /* LIBC_NET_H */
