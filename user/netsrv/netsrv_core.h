// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/netsrv/netsrv_core.h - Portable protocol/socket core for netsrv
 * (MUPIX 0.9-D, IPC v2: NET_SVC_IPC_PROTO).
 *
 * Pure protocol state machine over libnet (ARP/IPv4/ICMP/UDP/TCP/DNS) with
 * zero direct hardware or OS service-discovery dependencies so host tests can
 * drive the real server logic with ASan/UBSan over a synthetic netdev_t.
 */
#ifndef _MUPIX_NETSRV_CORE_H
#define _MUPIX_NETSRV_CORE_H

#include <ipc.h>
#include <libnet/net.h>
#include <net_ipc.h>
#include <stddef.h>
#include <stdint.h>

#define NETSRV_DQ_DEPTH 4u

typedef struct netsrv_dgram
{
    uint16_t len;
    uint16_t reserved;
    uint32_t ip;
    uint16_t port;
    uint16_t port_reserved;
    uint8_t  data[NET_IPC_MAX_DATAGRAM];
} netsrv_dgram_t;

typedef struct netsrv_sock
{
    uint8_t        used;
    uint8_t        type;
    uint16_t       gen;       /* 1..0x7FFF, bumped on every slot reuse */
    uint16_t       port;      /* bound UDP port, 0 when unbound */
    uint8_t        peer_valid;
    uint32_t       peer_ip;
    uint16_t       peer_port;
    netsrv_dgram_t dq[NETSRV_DQ_DEPTH];
    uint32_t       head;
    uint32_t       tail;
} netsrv_sock_t;

typedef struct netsrv_core
{
    netsrv_sock_t socks[NET_IPC_MAX_SOCKETS];
    uint32_t      server_gen;   /* bumped on init and NIC detach */
    int           tcp_slot;     /* active TCP slot index, or -1 */
    uint16_t      udp_ephemeral;
    uint8_t       nic_attached;
    uint32_t      dev_id;
    uint32_t      info_flags;   /* NET_INFO_FLAG_* */
    uint32_t      ip;
    uint32_t      netmask;
    uint32_t      gateway;

    /* Optional callback returning 0 if the underlying NIC driver died. */
    int (*nic_alive)(void *ctx);
    void *nic_alive_ctx;
} netsrv_core_t;

/* Initialize server core (resets libnet state and sets initial server_gen). */
void netsrv_core_init(netsrv_core_t *core, uint32_t initial_gen);

/* Attach an initialized netdev_t (already populated with ip/netmask/gateway). */
int netsrv_core_attach(netsrv_core_t *core, netdev_t *dev, uint32_t dev_id,
                       uint32_t info_flags);

/* Detach the active NIC, close/reset TCP & UDP state, and bump server_gen. */
void netsrv_core_detach(netsrv_core_t *core);

/*
 * Handle one IPC v2 request in @req using optional mapped shared page @page
 * (of validated byte length @page_len; NULL / 0 when no capability attached).
 * Populates @rep (with proto == NET_SVC_IPC_PROTO and status in words[0]).
 */
void netsrv_core_handle(netsrv_core_t *core, const mupix_ipc_msg_t *req,
                        uint8_t *page, size_t page_len, mupix_ipc_msg_t *rep);

#endif /* _MUPIX_NETSRV_CORE_H */
