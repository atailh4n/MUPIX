// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/usb_msc/main.c - Standalone USB Mass Storage (BBB/SCSI) IPC v2
 * block server (MUPIX 0.8-C).
 *
 * Connects to an active xHCI USB host controller (/services/usb.<dev>),
 * binds the first attached USB Mass Storage BBB device (08:06:50), and
 * publishes /services/block.usb.<slot> over BLOCK_V2_IPC_PROTO so blktest,
 * blksrv, and fssrv can access USB flash drives directly.
 *
 * Usage: drv_usb_msc [usb.<dev_name>]
 */
#include "usb_msc_core.h"

#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <usb_core.h>

#define MSC_CLIENT_WINDOW_SIZE (1024u * 1024u)

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!dst || cap == 0)
        return;
    for (; src && src[i] && i + 1 < cap; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static void build_usb_svc(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = USB_V2_SVC_PREFIX;
    size_t pos = 0;

    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

static void build_block_usb_svc(char *dst, size_t cap, uint8_t slot_id)
{
    static const char prefix[] = "block.usb.";
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];

    char digits[4];
    int n = 0;
    unsigned v = slot_id;
    do
    {
        digits[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v > 0 && n < 4);
    while (n > 0 && pos + 1 < cap)
        dst[pos++] = digits[--n];
    dst[pos] = '\0';
}

static int ipc_ctrl_xfer(void *ctx, uint8_t slot_id,
                         const usb_setup_packet_t *setup,
                         void *data, uint32_t len)
{
    const int rc = usb_client_control_xfer((usb_client_t *)ctx, slot_id,
                                           setup, data, len);
    return rc < 0 ? (errno ? -errno : -EIO) : rc;
}

static int ipc_bulk_xfer(void *ctx, uint8_t slot_id, uint8_t ep_addr,
                         void *data, uint32_t len)
{
    const int rc = usb_client_ep_xfer((usb_client_t *)ctx, slot_id,
                                      ep_addr, data, len);
    return rc < 0 ? (errno ? -errno : -EIO) : rc;
}

static int ipc_reset_ep(void *ctx, uint8_t slot_id, uint8_t ep_addr)
{
    const int rc = usb_client_reset_ep((usb_client_t *)ctx, slot_id, ep_addr);
    return rc < 0 ? (errno ? -errno : -EIO) : 0;
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, MSC_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, MSC_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static int open_first_usb_controller(usb_client_t *cli, const char *explicit_svc,
                                     char svc_out[64])
{
    if (explicit_svc && explicit_svc[0])
    {
        copy_str(svc_out, 64, explicit_svc);
        return usb_client_open(cli, svc_out);
    }

    static mupix_device_info_t devs[DEVICE_MAX];
    const int n = device_list(devs, DEVICE_MAX, NULL);
    for (int i = 0; i < n; i++)
    {
        if (devs[i].kind != DEVICE_KIND_USB)
            continue;
        build_usb_svc(svc_out, 64, devs[i].name);
        if (usb_client_open(cli, svc_out) == 0)
            return 0;
    }
    return -1;
}

static int handle_io_v2(usb_msc_dev_t *mdev, const usb_client_t *cli,
                        void *client_window, uint32_t op, uint64_t lba,
                        uint32_t sectors, uint64_t offset, uint32_t exp_owner,
                        int cap_fd, uint64_t *bytes_out)
{
    if (exp_owner != 0 && exp_owner != cli->owner_gen)
        return -ENODEV;
    if (sectors == 0)
    {
        *bytes_out = 0;
        return 0;
    }
    if (cap_fd < 0)
        return -EINVAL;
    if (op == BLOCK_V2_OP_WRITE && mdev->read_only)
        return -EROFS;
    if (lba > mdev->sector_count || sectors > mdev->sector_count - lba)
        return -ERANGE;

    const uint64_t len = (uint64_t)sectors << mdev->lba_shift;
    if (len > BLOCK_IPC_MAX_BYTES)
        return -ERANGE;

    const int cap_sz = shm_size(cap_fd);
    if (cap_sz < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)cap_sz;
    if (offset > obj_sz || len > obj_sz - offset)
        return -ERANGE;

    if (!client_window)
        return -ENOMEM;

    const uint32_t mflags = (op == BLOCK_V2_OP_READ) ? SHM_WRITABLE : 0u;
    if (shm_map(cap_fd, client_window, mflags) < 0)
        return errno ? -errno : -EACCES;

    uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
    const int rc = (op == BLOCK_V2_OP_READ)
                       ? usb_msc_read(mdev, lba, sectors, buf)
                       : usb_msc_write(mdev, lba, sectors, buf);
    (void)shm_unmap(client_window);

    if (rc < 0)
        return rc;
    *bytes_out = len;
    return 0;
}

static void handle_request(usb_msc_dev_t *mdev, const usb_client_t *cli,
                           void *client_window, const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, BLOCK_V2_IPC_PROTO);

    if (req->proto != BLOCK_V2_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = block_v2_req_op(req->words[0]);
    const uint32_t sectors = block_v2_req_sectors(req->words[0]);
    const uint32_t exp_owner = (uint32_t)req->words[3];

    switch (op)
    {
    case BLOCK_V2_OP_QUERY:
    {
        uint32_t flags = BLOCK_V2_FLAG_FLUSH;
        if (mdev->read_only)
            flags |= BLOCK_V2_FLAG_RO;
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)mdev->sector_size | ((uint64_t)flags << 32);
        rep.words[2] = mdev->sector_count;
        rep.words[3] = block_v2_pack_identity(cli->dev_id, cli->dev_gen,
                                              cli->owner_gen);
        break;
    }

    case BLOCK_V2_OP_READ:
    case BLOCK_V2_OP_WRITE:
    {
        uint64_t bytes = 0;
        const int rc = handle_io_v2(mdev, cli, client_window, op,
                                    req->words[1], sectors, req->words[2],
                                    exp_owner, req->cap_fd, &bytes);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? bytes : 0;
        rep.words[2] = cli->owner_gen;
        break;
    }

    case BLOCK_V2_OP_FLUSH:
    {
        const int rc = (exp_owner != 0 && exp_owner != cli->owner_gen)
                           ? -ENODEV
                           : usb_msc_flush(mdev);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[2] = cli->owner_gen;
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
    const char *explicit_svc = (argc >= 2) ? argv[1] : NULL;
    char usb_svc[64];
    usb_client_t cli;

    if (open_first_usb_controller(&cli, explicit_svc, usb_svc) < 0)
    {
        printf("drv_usb_msc: no active USB host controller found\n");
        return 1;
    }

    static mupix_usb_dev_info_t udevs[16];
    const int ucnt = usb_client_list_devs(&cli, udevs, 16u);

    const usb_msc_transport_t tr = {
        .control_xfer = ipc_ctrl_xfer,
        .bulk_xfer    = ipc_bulk_xfer,
        .reset_ep     = ipc_reset_ep,
    };

    usb_msc_dev_t mdev;
    int bound = 0;
    for (int i = 0; i < ucnt; i++)
    {
        uint8_t ep_in = 0, ep_out = 0;
        if (usb_msc_is_bbb_device(&udevs[i], &ep_in, &ep_out))
        {
            if (usb_msc_init(&mdev, &tr, &cli, (uint8_t)udevs[i].slot_id,
                             udevs[i].iface_number, ep_in, ep_out) == 0)
            {
                bound = 1;
                break;
            }
        }
    }

    if (!bound)
    {
        printf("drv_usb_msc: no USB Mass Storage BBB drive on /services/%s\n",
               usb_svc);
        usb_client_close(&cli);
        return 1;
    }

    void *client_window = reserve_client_window();
    int ep = endpoint_create();
    if (ep < 0)
    {
        usb_client_close(&cli);
        return 1;
    }

    char blk_svc[64];
    build_block_usb_svc(blk_svc, sizeof(blk_svc), mdev.slot_id);
    uint32_t registration = 0;
    if (service_publish(ep, blk_svc, 1, &registration) < 0)
    {
        printf("drv_usb_msc: cannot publish /services/%s (errno %d)\n",
               blk_svc, errno);
        close(ep);
        usb_client_close(&cli);
        return 1;
    }

    printf("drv_usb_msc: /services/%s slot=%u (%s %s, %uB) -> /services/%s (%u sectors%s)\n",
           usb_svc, (unsigned)mdev.slot_id, mdev.vendor, mdev.product,
           (unsigned)mdev.sector_size, blk_svc,
           (unsigned)(uint32_t)mdev.sector_count,
           mdev.read_only ? ", ro" : "");

    for (;;)
    {
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        if (ipc_recv_v2(ep, &req) != 0)
        {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            break;
        }
        handle_request(&mdev, &cli, client_window, &req);
    }

    (void)service_unpublish(blk_svc, registration);
    close(ep);
    usb_client_close(&cli);
    return 0;
}
