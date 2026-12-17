/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/net_ipc.h
#ifndef NET_IPC_H
#define NET_IPC_H

#include <stdint.h>

/*
 * Network-server protocol (user/netsrv, user/nettest; sdk/ABI.md 6.9).
 *
 * EXPERIMENTAL: the first user-space network stack and the message layout
 * may change without notice.
 *
 * netsrv is a normal user process that owns a virtio-net device capability
 * (on riscv64; see user/netsrv/netsrv.c for the i386 limitation), runs the
 * generic IPv4 stack (the kernel/net sources) and serves socket-like
 * operations to clients over one IPC endpoint.  The shell starts it like
 * the console, block and filesystem servers (fork/exec); the server
 * publishes its endpoint as /services/net and clients discover it with
 * service_open("net", ...) (netclient.h does this).  The old fixed
 * descriptor is gone: nothing is inherited.
 *
 * MESSAGE PAIR
 *   request  client -> server, send(ep, op, arg0, arg1, arg2, cap)
 *   reply    server -> client, send(ep, status, value0, value1, 0, -1)
 *
 * send/recv (not call/reply) are used because call() cannot carry a
 * capability.  The endpoint is a rendezvous: one request is served at a
 * time, so replies from several clients cannot interleave (but clients
 * sharing the endpoint must not run concurrently: nothing tags a reply
 * with its requester).
 *
 * BUFFER CONVENTION
 *   One shared page (NET_IPC_BUF_SIZE) carries request data (names, bytes
 *   to send) and reply data (received bytes).  The client allocates it
 *   once (shm_create), maps it and reuses it; the handle travels as the
 *   request capability.  The server maps it for the duration of one
 *   request, uses it, unmaps it and closes its copy.  Data always starts
 *   at offset 0; the sender address of a RECVFROM is written at
 *   NET_IPC_ADDR_OFFSET, after the datagram.
 *
 * ERRORS (reply status)
 *   A negative errno with Linux numbers, e.g. -ENODEV (no network device),
 *   -EINVAL, -EBADF, -EMFILE (server table full), -EBUSY (another TCP
 *   connection is open - the stack has one), -ETIMEDOUT, -ECONNREFUSED,
 *   -ECONNRESET, -ENOTCONN.
 */

/* One shared page per client. */
#define NET_IPC_BUF_SIZE 4096u

/* Largest payload the server accepts in the shared page. */
#define NET_IPC_MAX_DATA NET_IPC_BUF_SIZE

/* Largest UDP datagram the stack can deliver (MTU - IPv4 - UDP). */
#define NET_IPC_MAX_DATAGRAM 1472u

/* The sender address of a RECVFROM is stored here as a net_addr_t. */
#define NET_IPC_ADDR_OFFSET 2048u

/* Server socket table size. */
#define NET_IPC_MAX_SOCKETS 8

/* Address family and socket types (the familiar Linux numbers). */
#define NET_AF_INET 2
#define NET_SOCK_STREAM 1
#define NET_SOCK_DGRAM 2

/* Operations (request word 0). */
#define NET_OP_SOCKET 1
#define NET_OP_BIND 2
#define NET_OP_CONNECT 3
#define NET_OP_SEND 4
#define NET_OP_RECV 5
#define NET_OP_SENDTO 6
#define NET_OP_RECVFROM 7
#define NET_OP_CLOSE 8
#define NET_OP_RESOLVE 9
#define NET_OP_PING 10

/* Request word indices. */
#define NET_REQ_OP 0
#define NET_REQ_ARG0 1
#define NET_REQ_ARG1 2
#define NET_REQ_ARG2 3

/* Reply word indices. */
#define NET_REP_STATUS 0
#define NET_REP_VALUE0 1
#define NET_REP_VALUE1 2

/*
 * Operation arguments, all words uintptr-sized:
 *
 *   op           arg0        arg1          arg2         cap     value0
 *   SOCKET       domain      type          -            -       server fd
 *   BIND         fd          port          -            -       -
 *   CONNECT      fd          ip            port         -       -
 *   SEND         fd          length        -            data    bytes sent
 *   RECV         fd          len           -            data    bytes (0=close)
 *   SENDTO       ip          port          length       data    -
 *   RECVFROM     fd          len           -            data    bytes, value1=ip
 *   CLOSE        fd          -             -            -       -
 *   RESOLVE      name length -             -            name    ip
 *   PING         ip          sequence      -            -       rtt in ns
 *
 * RECVFROM requires the socket to be bound first (BIND); the sender's
 * address is in the net_addr_t at NET_IPC_ADDR_OFFSET of the shared page
 * (and its ip also in value1).
 */
typedef struct net_addr
{
    uint32_t ip;   /* host order, like every IPv4 value in this ABI */
    uint16_t port;
    uint16_t reserved;
} net_addr_t;

#endif /* NET_IPC_H */
