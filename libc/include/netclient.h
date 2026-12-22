// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/netclient.h
#ifndef NETCLIENT_H
#define NETCLIENT_H

#include <stddef.h>
#include <stdint.h>

/*
 * Client library for the userspace network server (libc/include/net_ipc.h).
 *
 * Uses IPC v2 (NET_SVC_IPC_PROTO) over /services/net with bounded deadlines
 * and one reusable shared page per client.  All networking in MUPIX (DNS,
 * ICMP, UDP, TCP) runs through this interface — kernel network syscalls
 * 70..75 were retired in MUPIX 0.9-D.
 *
 * On failure every function returns -1 with errno set (ENODEV when netsrv
 * or a NIC is absent, EPIPE when netsrv disconnects/crashes, ETIMEDOUT on
 * deadline expiry, EBADF on stale socket handle).
 */

/* Is a network server reachable (/services/net opens)?  Caches the fd. */
int netsrv_available(void);

/* Drop cached endpoint/page state (e.g. after server crash or in tests). */
void netsrv_reset(void);

/* Query active IPv4 configuration and NIC status from netsrv. */
int netsrv_info(uint32_t *ip, uint32_t *netmask, uint32_t *gateway,
                uint32_t *dev_id, uint32_t *flags);

/* Create a server socket (NET_AF_INET, NET_SOCK_STREAM/DGRAM). */
int netsrv_socket(int domain, int type);

/* UDP: bind a local port for RECVFROM / SENDTO.  TCP: accepted, no-op. */
int netsrv_bind(int fd, uint16_t port);

/* TCP: open the connection (the stack has one at a time).
 * UDP: remember the peer for netsrv_send. */
int netsrv_connect(int fd, uint32_t ip, uint16_t port);

/* Send @len bytes on @fd.  Returns bytes sent or -1. */
int netsrv_send(int fd, const void *buf, size_t len);

/* Receive up to @len bytes from @fd.  Returns bytes, 0 on orderly close, or -1. */
int netsrv_recv(int fd, void *buf, size_t len);
int netsrv_recv_timeout(int fd, void *buf, size_t len, uint32_t timeout_ticks);

/* Send one datagram from an ephemeral port (or from a bound UDP socket @fd). */
int netsrv_sendto(uint32_t ip, uint16_t port, const void *buf, size_t len);
int netsrv_sendto_fd(int fd, uint32_t ip, uint16_t port, const void *buf,
                     size_t len);

/* Receive one datagram on a bound socket; fills the sender address. */
int netsrv_recvfrom(int fd, void *buf, size_t len, uint32_t *ip,
                    uint16_t *port);
int netsrv_recvfrom_timeout(int fd, void *buf, size_t len,
                            uint32_t timeout_ticks, uint32_t *ip,
                            uint16_t *port);

/* Close a server socket. */
int netsrv_close(int fd);

/* Resolve @name with the server's DNS resolver (or an explicit DNS server). */
int netsrv_resolve(const char *name, uint32_t *ip);
int netsrv_resolve_at(const char *name, uint32_t dns_ip, uint16_t dns_port,
                      uint32_t *ip);

/* ICMP echo through the server; @rtt_ns receives the round trip in ns. */
int netsrv_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns);

#endif /* NETCLIENT_H */
