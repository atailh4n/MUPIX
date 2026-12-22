// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libc/include/net_v2_ipc.h - Modular IPC v2 Ethernet driver protocol
 * (MUPIX 0.8-D, interface "net.v2").
 *
 * Published per NIC instance as /services/net.<dev_name> (e.g.
 * /services/net.pci-00.03.0).  Clients pass an SHM/DMA capability containing
 * the raw Ethernet II frame (14..1518 bytes) and receive frames non-blockingly
 * via NET_V2_OP_RECV_FRAME (-EAGAIN when the RX ring is empty).
 */
#ifndef _NET_V2_IPC_H
#define _NET_V2_IPC_H

#include <stdint.h>

#define NET_V2_IPC_PROTO         0x4E455432u /* "NET2" */
#define NET_V2_SVC_PREFIX        "net."

#define NET_V2_OP_QUERY          1u
#define NET_V2_OP_SEND_FRAME     2u
#define NET_V2_OP_RECV_FRAME     3u
#define NET_V2_OP_SET_PROMISC    4u

#define NET_V2_FLAG_LINK_UP      (1u << 0)
#define NET_V2_FLAG_FULL_DUPLEX  (1u << 1)
#define NET_V2_FLAG_100MBPS      (1u << 2)
#define NET_V2_FLAG_1000MBPS     (1u << 3)
#define NET_V2_FLAG_PROMISC      (1u << 4)

#define NET_V2_DEFAULT_MTU       1500u
#define NET_V2_MIN_FRAME_BYTES   14u
#define NET_V2_MAX_FRAME_BYTES   1518u

static inline uint64_t net_v2_pack_req0(uint32_t op, uint32_t arg)
{
    return (uint64_t)op | ((uint64_t)arg << 32);
}

static inline uint32_t net_v2_req_op(uint64_t word0)
{
    return (uint32_t)(word0 & 0xFFFFFFFFu);
}

static inline uint32_t net_v2_req_arg(uint64_t word0)
{
    return (uint32_t)(word0 >> 32);
}

static inline uint64_t net_v2_pack_mac(const uint8_t mac[6])
{
    return (uint64_t)mac[0] |
           ((uint64_t)mac[1] << 8) |
           ((uint64_t)mac[2] << 16) |
           ((uint64_t)mac[3] << 24) |
           ((uint64_t)mac[4] << 32) |
           ((uint64_t)mac[5] << 40);
}

static inline void net_v2_unpack_mac(uint64_t word, uint8_t mac[6])
{
    mac[0] = (uint8_t)(word & 0xFFu);
    mac[1] = (uint8_t)((word >> 8) & 0xFFu);
    mac[2] = (uint8_t)((word >> 16) & 0xFFu);
    mac[3] = (uint8_t)((word >> 24) & 0xFFu);
    mac[4] = (uint8_t)((word >> 32) & 0xFFu);
    mac[5] = (uint8_t)((word >> 40) & 0xFFu);
}

static inline uint64_t net_v2_pack_identity(uint32_t dev_id,
                                            uint32_t dev_gen,
                                            uint32_t owner_gen)
{
    return (uint64_t)(dev_id & 0xFFFFu) |
           ((uint64_t)(dev_gen & 0xFFFFu) << 16) |
           ((uint64_t)owner_gen << 32);
}

#endif /* _NET_V2_IPC_H */
