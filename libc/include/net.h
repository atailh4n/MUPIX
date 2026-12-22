// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef LIBC_NET_H
#define LIBC_NET_H

#include <stdint.h>

/*
 * Minimal network interface for userland (MUPIX 0.9-D).
 *
 * IPv4 addresses are host-order 32-bit values: 10.0.2.15 is 0x0a00020f.
 * All operations route over IPC v2 to the userspace network server
 * (/services/net via netclient.h).  Legacy kernel syscalls 70..75 were
 * retired in MUPIX 0.9-D.
 *
 * Like every libc wrapper these return -1 and set errno on failure:
 *   net_resolve: ENOENT, ETIMEDOUT, ENODEV, EPIPE, EINVAL
 *   net_ping:    ETIMEDOUT, ENODEV, EPIPE
 *   net_connect: ECONNREFUSED, ETIMEDOUT, ENODEV, EPIPE, EBUSY
 *   net_send:    ECONNRESET, ENOTCONN, EPIPE, ENODEV
 *   net_recv:    ECONNRESET, ETIMEDOUT, ENOTCONN, EPIPE, ENODEV
 */

/* Parse "a.b.c.d" into @ip_out.  Returns 0 or -1 (malformed / not full). */
int net_aton(const char *s, uint32_t *ip_out);

/* Format @ip as "a.b.c.d" into @buf (at least 16 bytes); returns @buf. */
const char *net_ntoa(uint32_t ip, char *buf);

/* Resolve @name with DNS and store the A record in @ip_out.  0 or -1. */
int net_resolve(const char *name, uint32_t *ip_out);

/* Send one ICMP echo request to @ip and wait for the reply.  0 or -1. */
int net_ping(uint32_t ip, uint32_t seq, uint32_t *rtt_ns_out);

/* Simple single-connection TCP client wrappers backed by netsrv sockets. */
int net_connect(uint32_t ip, uint32_t port);
int net_send(const void *buf, uint32_t len);
int net_recv(void *buf, uint32_t max, uint32_t timeout_ticks);
int net_disconnect(void);

#endif /* LIBC_NET_H */
