// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/netsrv/netsrv_core.c - Portable protocol/socket core for netsrv
 * (MUPIX 0.9-D, IPC v2: NET_SVC_IPC_PROTO).
 */
#include "netsrv_core.h"

#include <errno.h>
#include <string.h>

static uint32_t bump_u32_nonzero(uint32_t v)
{
    v++;
    return v == 0 ? 1u : v;
}

static uint16_t bump_sock_gen(uint16_t g)
{
    g = (uint16_t)((g + 1u) & 0x7FFFu);
    return g == 0 ? 1u : g;
}

static int nic_is_live(const netsrv_core_t *core)
{
    if (!core || !core->nic_attached || !net_first())
        return 0;
    if (core->nic_alive && !core->nic_alive(core->nic_alive_ctx))
        return 0;
    return 1;
}

void netsrv_core_init(netsrv_core_t *core, uint32_t initial_gen)
{
    if (!core)
        return;
    memset(core, 0, sizeof(*core));
    core->server_gen = initial_gen ? initial_gen : 1u;
    core->tcp_slot = -1;
    net_reset();
}

int netsrv_core_attach(netsrv_core_t *core, netdev_t *dev, uint32_t dev_id,
                       uint32_t info_flags)
{
    if (!core || !dev)
        return -EINVAL;
    if (core->nic_attached)
        netsrv_core_detach(core);

    net_reset();
    if (net_register(dev) != 0)
        return -EIO;

    core->nic_attached = 1;
    core->dev_id = dev_id;
    core->info_flags = info_flags | NET_INFO_FLAG_NIC_UP;
    core->ip = dev->ip;
    core->netmask = dev->netmask;
    core->gateway = dev->gateway;
    core->server_gen = bump_u32_nonzero(core->server_gen);
    return 0;
}

void netsrv_core_detach(netsrv_core_t *core)
{
    if (!core)
        return;

    if (core->tcp_slot >= 0)
    {
        tcp_reset();
        core->tcp_slot = -1;
    }

    for (int i = 0; i < NET_IPC_MAX_SOCKETS; i++)
    {
        if (core->socks[i].used && core->socks[i].port != 0)
            udp_unbind(core->socks[i].port);
        const uint16_t next_gen = bump_sock_gen(core->socks[i].gen);
        memset(&core->socks[i], 0, sizeof(core->socks[i]));
        core->socks[i].gen = next_gen;
    }

    net_reset();
    core->nic_attached = 0;
    core->dev_id = 0;
    core->info_flags = 0;
    core->server_gen = bump_u32_nonzero(core->server_gen);
}

static netsrv_sock_t *sock_get(netsrv_core_t *core, uint32_t handle,
                               uint32_t req_sgen, int *err_out)
{
    if (req_sgen != 0 && req_sgen != core->server_gen)
    {
        *err_out = -ENODEV;
        return NULL;
    }
    const uint32_t slot = net_ipc_handle_slot(handle);
    const uint32_t gen = net_ipc_handle_gen(handle);
    if (gen == 0 || slot >= NET_IPC_MAX_SOCKETS)
    {
        *err_out = -EBADF;
        return NULL;
    }
    netsrv_sock_t *s = &core->socks[slot];
    if (!s->used || s->gen != gen)
    {
        *err_out = -EBADF;
        return NULL;
    }
    *err_out = 0;
    return s;
}

static int sock_alloc(netsrv_core_t *core, uint8_t type, uint32_t *handle_out)
{
    for (uint32_t i = 0; i < NET_IPC_MAX_SOCKETS; i++)
    {
        if (!core->socks[i].used)
        {
            const uint16_t next_gen = bump_sock_gen(core->socks[i].gen);
            memset(&core->socks[i], 0, sizeof(core->socks[i]));
            core->socks[i].used = 1;
            core->socks[i].type = type;
            core->socks[i].gen = next_gen;
            *handle_out = net_ipc_make_handle(i, next_gen);
            return 0;
        }
    }
    return -EMFILE;
}

static void udp_rx_cb(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                      const uint8_t *data, size_t len, void *ctx)
{
    netsrv_sock_t *s = (netsrv_sock_t *)ctx;

    (void)dst_port;
    if (!s || !s->used || s->head - s->tail >= NETSRV_DQ_DEPTH)
        return;
    if (len > NET_IPC_MAX_DATAGRAM)
        return;

    netsrv_dgram_t *d = &s->dq[s->head % NETSRV_DQ_DEPTH];
    d->len = (uint16_t)len;
    d->reserved = 0;
    d->ip = src_ip;
    d->port = src_port;
    d->port_reserved = 0;
    if (len)
        memcpy(d->data, data, len);
    s->head++;
}

static uint16_t alloc_udp_ephemeral(netsrv_core_t *core)
{
    core->udp_ephemeral = (uint16_t)((core->udp_ephemeral % 16384u) + 1u);
    return (uint16_t)(49152u + core->udp_ephemeral);
}

/* ------------------------------------------------------------------ */
/* Per-operation handlers                                              */
/* ------------------------------------------------------------------ */

static int op_info(netsrv_core_t *core, mupix_ipc_msg_t *rep)
{
    const uint32_t flags = nic_is_live(core) ? core->info_flags : 0u;
    const uint32_t did = nic_is_live(core) ? core->dev_id : 0u;

    rep->words[1] = (uint64_t)core->ip | ((uint64_t)core->netmask << 32);
    rep->words[2] = (uint64_t)core->gateway | ((uint64_t)core->server_gen << 32);
    rep->words[3] = (uint64_t)flags | ((uint64_t)did << 32);
    return 0;
}

static int op_socket(netsrv_core_t *core, const mupix_ipc_msg_t *req,
                     mupix_ipc_msg_t *rep)
{
    if (!nic_is_live(core))
        return -ENODEV;

    const uint32_t domain = (uint32_t)(req->words[1] & 0xFFFFFFFFu);
    const uint32_t type = (uint32_t)(req->words[1] >> 32);
    uint32_t handle = 0;

    if (domain != NET_AF_INET ||
        (type != NET_SOCK_STREAM && type != NET_SOCK_DGRAM))
        return -EINVAL;

    const int rc = sock_alloc(core, (uint8_t)type, &handle);
    if (rc < 0)
        return rc;

    rep->words[1] = (uint64_t)handle | ((uint64_t)core->server_gen << 32);
    return 0;
}

static int op_bind(netsrv_core_t *core, uint32_t handle,
                   const mupix_ipc_msg_t *req)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;
    if (!nic_is_live(core))
        return -ENODEV;
    if (req->words[1] > 65535u)
        return -EINVAL;

    const uint16_t port = (uint16_t)req->words[1];
    if (s->type == NET_SOCK_DGRAM)
    {
        if (s->port != 0)
        {
            udp_unbind(s->port);
            s->port = 0;
        }
        if (port != 0)
        {
            if (udp_bind(port, udp_rx_cb, s) < 0)
                return -EADDRINUSE;
            s->port = port;
        }
    }
    return 0;
}

static int op_connect(netsrv_core_t *core, uint32_t handle,
                      const mupix_ipc_msg_t *req)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;
    if (!nic_is_live(core))
        return -ENODEV;

    const uint32_t ip = net_ipc_unpack_ip(req->words[1]);
    const uint16_t port = net_ipc_unpack_port(req->words[1]);
    if (port == 0)
        return -EINVAL;

    if (s->type == NET_SOCK_STREAM)
    {
        const int slot = (int)net_ipc_handle_slot(handle);
        if (core->tcp_slot >= 0)
            return -EBUSY;
        const int rc = tcp_connect(ip, port, NET_TCP_CONNECT_TIMEOUT_TICKS);
        if (rc < 0)
            return nic_is_live(core) ? rc : -ENODEV;
        core->tcp_slot = slot;
        s->peer_valid = 1;
        s->peer_ip = ip;
        s->peer_port = port;
    }
    else
    {
        s->peer_valid = 1;
        s->peer_ip = ip;
        s->peer_port = port;
    }
    return 0;
}

static int op_send(netsrv_core_t *core, uint32_t handle,
                   const mupix_ipc_msg_t *req, const uint8_t *page,
                   size_t page_len, mupix_ipc_msg_t *rep)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;
    if (!nic_is_live(core))
        return -ENODEV;

    const uint64_t len = req->words[1];
    if (len > NET_IPC_MAX_DATA || (len > 0 && (!page || len > page_len)))
        return -EINVAL;

    if (s->type == NET_SOCK_STREAM)
    {
        if (core->tcp_slot != (int)net_ipc_handle_slot(handle))
            return -ENOTCONN;
        const int rc = tcp_send(page, (size_t)len);
        if (rc < 0)
            return nic_is_live(core) ? rc : -ENODEV;
        rep->words[1] = (uint64_t)(uint32_t)rc;
        return 0;
    }

    if (!s->peer_valid)
        return -ENOTCONN;
    if (len > NET_IPC_MAX_DATAGRAM)
        return -EINVAL;
    const uint16_t sport = s->port ? s->port : alloc_udp_ephemeral(core);
    const int rc = udp_send(s->peer_ip, sport, s->peer_port, page, (size_t)len);
    if (rc < 0)
        return nic_is_live(core) ? rc : -ENODEV;
    rep->words[1] = len;
    return 0;
}

static int op_recv(netsrv_core_t *core, uint32_t handle,
                   const mupix_ipc_msg_t *req, uint8_t *page,
                   size_t page_len, mupix_ipc_msg_t *rep)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;
    if (!nic_is_live(core))
        return -ENODEV;
    if (s->type != NET_SOCK_STREAM)
        return -EINVAL;
    if (core->tcp_slot != (int)net_ipc_handle_slot(handle))
        return -ENOTCONN;

    const uint32_t len = (uint32_t)(req->words[1] & 0xFFFFFFFFu);
    uint32_t timeout_ticks = (uint32_t)(req->words[1] >> 32);
    if (timeout_ticks == 0)
        timeout_ticks = 1000u;
    if (len > NET_IPC_MAX_DATA || !page || len > page_len)
        return -EINVAL;

    const int n = tcp_recv(page, len, timeout_ticks);
    if (n < 0)
        return nic_is_live(core) ? n : -ENODEV;
    rep->words[1] = (uint64_t)(uint32_t)n;
    return 0;
}

static int op_sendto(netsrv_core_t *core, uint32_t handle,
                     const mupix_ipc_msg_t *req, const uint8_t *page,
                     size_t page_len)
{
    if (!nic_is_live(core))
        return -ENODEV;

    const uint32_t ip = net_ipc_unpack_ip(req->words[1]);
    const uint16_t port = net_ipc_unpack_port(req->words[1]);
    const uint64_t len = req->words[2];
    uint16_t sport = 0;

    if (port == 0 || len > NET_IPC_MAX_DATAGRAM ||
        (len > 0 && (!page || len > page_len)))
        return -EINVAL;

    if (handle != 0)
    {
        int err = 0;
        netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
        if (!s)
            return err;
        if (s->type != NET_SOCK_DGRAM)
            return -EINVAL;
        sport = s->port;
    }
    if (sport == 0)
        sport = alloc_udp_ephemeral(core);

    const int rc = udp_send(ip, sport, port, page, (size_t)len);
    if (rc < 0)
        return nic_is_live(core) ? rc : -ENODEV;
    return 0;
}

static int op_recvfrom(netsrv_core_t *core, uint32_t handle,
                       const mupix_ipc_msg_t *req, uint8_t *page,
                       size_t page_len, mupix_ipc_msg_t *rep)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;
    if (!nic_is_live(core))
        return -ENODEV;
    if (s->type != NET_SOCK_DGRAM || s->port == 0)
        return -EINVAL;

    const uint32_t len = (uint32_t)(req->words[1] & 0xFFFFFFFFu);
    uint32_t timeout_ticks = (uint32_t)(req->words[1] >> 32);
    if (timeout_ticks == 0)
        timeout_ticks = 1000u;
    if (!page || len > NET_IPC_MAX_DATAGRAM || len > page_len)
        return -EINVAL;

    const uint64_t deadline = net_ticks() + timeout_ticks;
    for (uint32_t iters = 0; iters < NET_WAIT_ITERS; iters++)
    {
        if (s->head != s->tail)
        {
            const netsrv_dgram_t *d = &s->dq[s->tail % NETSRV_DQ_DEPTH];
            const size_t n = d->len < len ? d->len : len;
            if (n > 0)
                memcpy(page, d->data, n);
            if (page_len >= NET_IPC_ADDR_OFFSET + sizeof(net_addr_t))
            {
                net_addr_t *addr =
                    (net_addr_t *)(void *)(page + NET_IPC_ADDR_OFFSET);
                addr->ip = d->ip;
                addr->port = d->port;
                addr->reserved = 0;
            }
            rep->words[1] = (uint64_t)n;
            rep->words[2] = net_ipc_pack_ip_port(d->ip, d->port);
            s->tail++;
            return 0;
        }
        if (!nic_is_live(core))
            return -ENODEV;
        if (net_ticks() >= deadline)
            return -ETIMEDOUT;
        net_poll(net_first());
    }
    return -ETIMEDOUT;
}

static int op_close(netsrv_core_t *core, uint32_t handle,
                    const mupix_ipc_msg_t *req)
{
    int err = 0;
    netsrv_sock_t *s = sock_get(core, handle, (uint32_t)req->words[3], &err);
    if (!s)
        return err;

    const int slot = (int)net_ipc_handle_slot(handle);
    if (s->type == NET_SOCK_STREAM && core->tcp_slot == slot)
    {
        if (nic_is_live(core))
            tcp_close();
        else
            tcp_reset();
        core->tcp_slot = -1;
    }
    if (s->port != 0)
    {
        udp_unbind(s->port);
        s->port = 0;
    }
    const uint16_t saved_gen = s->gen;
    memset(s, 0, sizeof(*s));
    s->gen = saved_gen;
    return 0;
}

static int op_resolve(netsrv_core_t *core, const mupix_ipc_msg_t *req,
                      const uint8_t *page, size_t page_len,
                      mupix_ipc_msg_t *rep)
{
    if (!nic_is_live(core))
        return -ENODEV;

    const uint64_t len = req->words[1];
    if (!page || len < 2u || len > NET_IPC_MAX_DATA || len > page_len ||
        page[len - 1u] != '\0')
        return -EINVAL;

    const uint32_t dns_ip = net_ipc_unpack_ip(req->words[2]);
    const uint16_t dns_port = net_ipc_unpack_port(req->words[2]);
    uint32_t ip = 0;

    const int rc = dns_resolve_server((const char *)page, dns_ip, dns_port, &ip);
    if (rc < 0)
        return nic_is_live(core) ? rc : -ENODEV;

    rep->words[1] = (uint64_t)ip;
    return 0;
}

static int op_ping(netsrv_core_t *core, const mupix_ipc_msg_t *req,
                   mupix_ipc_msg_t *rep)
{
    if (!nic_is_live(core))
        return -ENODEV;

    const uint32_t ip = net_ipc_unpack_ip(req->words[1]);
    const uint16_t seq = net_ipc_unpack_port(req->words[1]);
    uint32_t rtt = 0;

    if (net_ping(ip, seq, &rtt) < 0)
        return nic_is_live(core) ? -ETIMEDOUT : -ENODEV;

    rep->words[1] = (uint64_t)rtt;
    return 0;
}

void netsrv_core_handle(netsrv_core_t *core, const mupix_ipc_msg_t *req,
                        uint8_t *page, size_t page_len, mupix_ipc_msg_t *rep)
{
    if (!rep)
        return;
    ipc_msg_init(rep, NET_SVC_IPC_PROTO);

    if (!core || !req || req->proto != NET_SVC_IPC_PROTO)
    {
        rep->words[0] = (uint64_t)(int64_t)(-EINVAL);
        return;
    }

    const uint32_t op = net_ipc_req_op(req->words[0]);
    const uint32_t handle = net_ipc_req_handle(req->words[0]);
    int rc;

    switch (op)
    {
    case NET_OP_SOCKET:
        rc = op_socket(core, req, rep);
        break;
    case NET_OP_BIND:
        rc = op_bind(core, handle, req);
        break;
    case NET_OP_CONNECT:
        rc = op_connect(core, handle, req);
        break;
    case NET_OP_SEND:
        rc = op_send(core, handle, req, page, page_len, rep);
        break;
    case NET_OP_RECV:
        rc = op_recv(core, handle, req, page, page_len, rep);
        break;
    case NET_OP_SENDTO:
        rc = op_sendto(core, handle, req, page, page_len);
        break;
    case NET_OP_RECVFROM:
        rc = op_recvfrom(core, handle, req, page, page_len, rep);
        break;
    case NET_OP_CLOSE:
        rc = op_close(core, handle, req);
        break;
    case NET_OP_RESOLVE:
        rc = op_resolve(core, req, page, page_len, rep);
        break;
    case NET_OP_PING:
        rc = op_ping(core, req, rep);
        break;
    case NET_OP_INFO:
        rc = op_info(core, rep);
        break;
    default:
        rc = -ENOSYS;
        break;
    }

    rep->words[0] = (uint64_t)(int64_t)rc;
}
