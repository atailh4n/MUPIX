// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/virtio_net/main.c - Standalone modular VirtIO-Net userspace driver
 * speaking NET_V2_IPC_PROTO (MUPIX 0.9-D).
 *
 * Publishes /services/net.<dev_name>, reports ready to /services/drvmgr,
 * serves Ethernet TX/RX over SHM capabilities with (dev_id, dev_gen, owner_gen)
 * identity enforcement, and cleanly resets & quiesces DMA on graceful stop.
 */
#include "virtio_net_core.h"

#include <errno.h>
#include <fsclient.h>
#include <ipc.h>
#include <mupix_driver.h>
#include <net_v2_ipc.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define VNET_CLIENT_WINDOW_SIZE (64u * 1024u)
#define VNET_RECV_SLICE_NS      (50ULL * 1000000ULL)

static void build_service_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = NET_V2_SVC_PREFIX;
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, VNET_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, VNET_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static int validate_shm_bounds(int cap_fd, uint64_t offset, uint32_t len)
{
    if (cap_fd < 0)
        return -EINVAL;
    if (len > VNET_CLIENT_WINDOW_SIZE)
        return -ERANGE;
    const int cap_sz = shm_size(cap_fd);
    if (cap_sz < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)cap_sz;
    if (offset > obj_sz || (uint64_t)len > obj_sz - offset)
        return -ERANGE;
    if (offset + (uint64_t)len > VNET_CLIENT_WINDOW_SIZE)
        return -ERANGE;
    return 0;
}

static void handle_request(vnet_dev_t *ndev, const mupix_drv_ctx_t *sdk,
                           void *client_window, const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, NET_V2_IPC_PROTO);

    if (req->proto != NET_V2_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = net_v2_req_op(req->words[0]);
    const uint32_t arg = net_v2_req_arg(req->words[0]);
    const uint32_t exp_owner = (uint32_t)req->words[3];

    if (exp_owner != 0 && exp_owner != sdk->owner_gen)
    {
        rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    switch (op)
    {
    case NET_V2_OP_QUERY:
    {
        const uint32_t flags = vnet_query_flags(ndev);
        rep.words[0] = 0;
        rep.words[1] = net_v2_pack_mac(ndev->mac);
        rep.words[2] = (uint64_t)NET_V2_DEFAULT_MTU | ((uint64_t)flags << 32);
        rep.words[3] = net_v2_pack_identity(sdk->dev_id, sdk->dev_gen,
                                            sdk->owner_gen);
        break;
    }
    case NET_V2_OP_SEND_FRAME:
    {
        const uint64_t offset = req->words[1];
        int rc = validate_shm_bounds(req->cap_fd, offset, arg);
        if (rc == 0 && !client_window)
            rc = -ENOMEM;
        if (rc == 0)
        {
            if (shm_map(req->cap_fd, client_window, 0u) < 0)
            {
                rc = errno ? -errno : -EACCES;
            }
            else
            {
                const uint8_t *buf =
                    (const uint8_t *)client_window + (size_t)offset;
                rc = vnet_send_frame(ndev, buf, arg);
                (void)shm_unmap(client_window);
            }
        }
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? (uint64_t)arg : 0u;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    case NET_V2_OP_RECV_FRAME:
    {
        const uint64_t offset = req->words[1];
        size_t rx_len = 0;
        int rc = validate_shm_bounds(req->cap_fd, offset, arg);
        if (rc == 0 && !client_window)
            rc = -ENOMEM;
        if (rc == 0)
        {
            if (shm_map(req->cap_fd, client_window, SHM_WRITABLE) < 0)
            {
                rc = errno ? -errno : -EACCES;
            }
            else
            {
                uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
                rc = vnet_recv_frame(ndev, buf, arg, &rx_len);
                (void)shm_unmap(client_window);
            }
        }
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? (uint64_t)rx_len : 0u;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    case NET_V2_OP_SET_PROMISC:
    {
        const int rc = vnet_set_promisc(ndev, arg != 0 ? 1 : 0);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    default:
        rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        break;
    }

    if (req->cap_fd >= 0)
        close(req->cap_fd);
    (void)ipc_reply_v2(&rep);
}

int main(int argc, char **argv)
{
    mupix_drv_ctx_t sdk;
    vnet_dev_t ndev;
    char svc_name[64];

    fs_libc_bypass(1);

    if (mupix_drv_init(&sdk, argc, argv) < 0)
        return 1;

    const int init_rc = vnet_init(&ndev, &sdk);
    if (init_rc < 0)
    {
        printf("drv_virtio_net: /devices/%s init failed (err %d)\n",
               sdk.info.name, init_rc);
        (void)mupix_drv_report_failed(&sdk, -init_rc);
        mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
        return 1;
    }

    /* Reserve client SHM window AFTER DMA allocations so top-down mmap cannot collide. */
    void *client_window = reserve_client_window();
    int ep = endpoint_create();
    if (ep < 0)
    {
        vnet_shutdown(&ndev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : ENOMEM);
        mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
        return 1;
    }

    build_service_name(svc_name, sizeof(svc_name), sdk.info.name);
    uint32_t registration = 0;
    if (service_publish(ep, svc_name, 1, &registration) < 0 || mupix_drv_report_ready(&sdk) < 0)
    {
        (void)service_unpublish(svc_name, registration);
        close(ep);
        vnet_shutdown(&ndev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : EIO);
        mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
        return 1;
    }

    printf("drv_virtio_net: /devices/%s (%s) mac %02x:%02x:%02x:%02x:%02x:%02x -> /services/%s\n",
           sdk.info.name, vnet_transport_name(ndev.transport),
           (unsigned)ndev.mac[0], (unsigned)ndev.mac[1], (unsigned)ndev.mac[2],
           (unsigned)ndev.mac[3], (unsigned)ndev.mac[4], (unsigned)ndev.mac[5],
           svc_name);

    for (;;)
    {
        if (mupix_drv_should_stop(&sdk))
            break;
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.deadline_ns = VNET_RECV_SLICE_NS;
        errno = 0;
        if (ipc_recv_v2(ep, &req) == 0)
        {
            handle_request(&ndev, &sdk, client_window, &req);
            if (ndev.faulted)
                break;
            continue;
        }
        if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
        {
            if (!mupix_drv_is_alive(&sdk))
                break;
            continue;
        }
        break;
    }

    (void)service_unpublish(svc_name, registration);
    close(ep);
    vnet_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    return ndev.faulted ? 1 : 0;
}
