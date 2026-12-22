// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/net_ipc.h
#ifndef NET_IPC_H
#define NET_IPC_H

#include <stdint.h>

/*
 * Network-server protocol (MUPIX 0.9-D, IPC v2: NET_SVC_IPC_PROTO).
 *
 * netsrv is a userspace protocol/socket server published at /services/net.
 * It links the userspace build of libnet (Ethernet, ARP, IPv4, ICMP, UDP,
 * TCP, DNS) and talks to a modular NIC driver (/services/net.<dev> over
 * net.v2) or claims an unbound VirtIO-Net device directly when modular
 * drivers are not packed in the profile.
 *
 * All client/server exchanges use IPC v2 (ipc_call_v2 / ipc_recv_v2 /
 * ipc_reply_v2) with proto == NET_SVC_IPC_PROTO ("NSV2") and bounded
 * deadlines so concurrent clients never interleave replies and a stalled
 * or crashed server yields -ETIMEDOUT / -EPIPE cleanly.
 *
 * SOCKET HANDLES & GENERATIONS
 *   A socket handle packs (slot_id | (sock_gen << 16)) with sock_gen in
 *   1..0x7FFF (always > 0).  Every request targeting an existing socket
 *   also carries the server_gen received when the socket was created (in
 *   words[3]); if netsrv restarts or detaches its NIC, server_gen bumps and
 *   stale handles fail with -ENODEV / -EBADF rather than silently hitting a
 *   reused socket or new NIC generation.
 *
 * BUFFER CONVENTION
 *   One shared page (NET_IPC_BUF_SIZE = 4096) carries payload bytes at
 *   offset 0.  The server validates shm_size(cap_fd) before mapping.
 *   For RECVFROM, the sender address is returned both in reply words[2]
 *   (ip | (port << 32)) and as a net_addr_t at NET_IPC_ADDR_OFFSET.
 */

#define NET_SVC_IPC_PROTO    0x4E535632u /* "NSV2" */

/* One shared page per client. */
#define NET_IPC_BUF_SIZE     4096u

/* Largest payload the server accepts in the shared page. */
#define NET_IPC_MAX_DATA     NET_IPC_BUF_SIZE

/* Largest UDP datagram the stack can deliver (MTU - IPv4 - UDP). */
#define NET_IPC_MAX_DATAGRAM 1472u

/* The sender address of a RECVFROM is also written here as a net_addr_t. */
#define NET_IPC_ADDR_OFFSET  2048u

/* Server socket table size. */
#define NET_IPC_MAX_SOCKETS  8

/* Address family and socket types (Linux numbers). */
#define NET_AF_INET          2
#define NET_SOCK_STREAM      1
#define NET_SOCK_DGRAM       2

/* Operations (low 32 bits of request words[0]). */
#define NET_OP_SOCKET        1u
#define NET_OP_BIND          2u
#define NET_OP_CONNECT       3u
#define NET_OP_SEND          4u
#define NET_OP_RECV          5u
#define NET_OP_SENDTO        6u
#define NET_OP_RECVFROM      7u
#define NET_OP_CLOSE         8u
#define NET_OP_RESOLVE       9u
#define NET_OP_PING          10u
#define NET_OP_INFO          11u

/* Info flags returned in NET_OP_INFO reply words[3] low 32 bits. */
#define NET_INFO_FLAG_NIC_UP (1u << 0)
#define NET_INFO_FLAG_NET_V2 (1u << 1) /* backed by standalone net.v2 driver */

typedef struct net_addr
{
    uint32_t ip;   /* host order, like every IPv4 value in this ABI */
    uint16_t port;
    uint16_t reserved;
} net_addr_t;

static inline uint64_t net_ipc_pack_w0(uint32_t op, uint32_t handle)
{
    return (uint64_t)op | ((uint64_t)handle << 32);
}

static inline uint32_t net_ipc_req_op(uint64_t w0)
{
    return (uint32_t)(w0 & 0xFFFFFFFFu);
}

static inline uint32_t net_ipc_req_handle(uint64_t w0)
{
    return (uint32_t)(w0 >> 32);
}

static inline uint64_t net_ipc_pack_ip_port(uint32_t ip, uint16_t port)
{
    return (uint64_t)ip | ((uint64_t)port << 32);
}

static inline uint32_t net_ipc_unpack_ip(uint64_t w)
{
    return (uint32_t)(w & 0xFFFFFFFFu);
}

static inline uint16_t net_ipc_unpack_port(uint64_t w)
{
    return (uint16_t)((w >> 32) & 0xFFFFu);
}

static inline uint32_t net_ipc_make_handle(uint32_t slot, uint32_t sock_gen)
{
    return (slot & 0xFFFFu) | ((sock_gen & 0x7FFFu) << 16);
}

static inline uint32_t net_ipc_handle_slot(uint32_t handle)
{
    return handle & 0xFFFFu;
}

static inline uint32_t net_ipc_handle_gen(uint32_t handle)
{
    return (handle >> 16) & 0x7FFFu;
}

#endif /* NET_IPC_H */
