/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/netclient.h
#ifndef NETCLIENT_H
#define NETCLIENT_H

#include <stddef.h>
#include <stdint.h>

/*
 * Client library for the network server (libc/include/net_ipc.h).
 *
 * The wrappers are lazy: the first call opens the network service by name
 * (/services/net), allocates one shared page (shm_create), maps it and
 * reuses both for every request.  The endpoint stays open for the process
 * lifetime.  On failure they follow the libc convention: -1 with errno set.
 * Byte counts and server fds are returned directly.
 *
 * These are not the kernel's temporary net_*() syscalls (libc/include/
 * net.h): with a net server running, the same work happens in ring 3.
 * netsrv_available() opens the service (caching it); the server's own
 * replies report whether it has a usable network device.
 *
 * The endpoint has no request tag, so one process at a time may use it
 * (the shell runs programs sequentially).  Not thread-safe.
 */

/* Is a network server reachable (/services/net opens)?  Caches the fd. */
int netsrv_available(void);

/* Create a server socket (NET_AF_INET, NET_SOCK_STREAM/DGRAM). */
int netsrv_socket(int domain, int type);

/* UDP: bind a local port for RECVFROM.  TCP: accepted, no-op. */
int netsrv_bind(int fd, uint16_t port);

/* TCP: open the connection (the stack has one at a time).
 * UDP: remember the peer for netsrv_send. */
int netsrv_connect(int fd, uint32_t ip, uint16_t port);

/* Send @len bytes on @fd.  Returns bytes sent or -1. */
int netsrv_send(int fd, const void *buf, size_t len);

/* Receive up to @len bytes from @fd.  Returns bytes, 0 on an orderly
 * close, or -1. */
int netsrv_recv(int fd, void *buf, size_t len);

/* Send one datagram from an ephemeral port. */
int netsrv_sendto(uint32_t ip, uint16_t port, const void *buf, size_t len);

/* Receive one datagram on a bound socket; fills the sender address. */
int netsrv_recvfrom(int fd, void *buf, size_t len, uint32_t *ip,
                    uint16_t *port);

/* Close a server socket. */
int netsrv_close(int fd);

/* Resolve @name with the server's DNS resolver. */
int netsrv_resolve(const char *name, uint32_t *ip);

/* ICMP echo through the server; @rtt_ns receives the round trip. */
int netsrv_ping(uint32_t ip, uint16_t seq, uint32_t *rtt_ns);

#endif /* NETCLIENT_H */
