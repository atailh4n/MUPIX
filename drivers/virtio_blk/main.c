// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/virtio_blk/main.c - Standalone modular VirtIO Block userspace driver
 * (MUPIX 0.7-H).
 *
 * Launched by drvmgr via PID 1 (SVC_OP_SPAWN_DRV):
 *   argv[1] = restricted exclusive claim capability fd (READ | WRITE)
 *   argv[2] = dev_id
 *   argv[3] = dev_gen
 *   argv[4] = owner_gen
 *   argv[5] = optional non-blocking graceful-stop pipe fd
 *
 * Initializes one VirtIO Block device via the Driver SDK (<mupix_driver.h>),
 * publishes its IPC v2 class endpoint at /services/block.<dev_name>, reports
 * bind readiness to /services/drvmgr, and serves concurrent clients cleanly
 * until gracefully stopped or revoked (resetting hardware and quiescing DMA
 * before releasing memory so no device is unnecessarily quarantined).
 */
#include "virtio_blk_core.h"

#include <block_ipc.h>
#include <errno.h>
#include <ipc.h>
#include <mupix_driver.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define VBLK_CLIENT_WINDOW_SIZE (1024u * 1024u) /* SHM_MAX_SIZE */
#define VBLK_RECV_SLICE_NS      (50ULL * 1000000ULL)

static void build_service_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = BLOCK_V2_SVC_PREFIX;
    size_t pos = 0;

    if (!dst || cap == 0)
        return;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    if (dev_name)
    {
        for (size_t i = 0; dev_name[i] && pos + 1 < cap; i++)
            dst[pos++] = dev_name[i];
    }
    dst[pos] = '\0';
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, VBLK_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, VBLK_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static int handle_io_v2(vblk_dev_t *vdev, const mupix_drv_ctx_t *sdk,
                        void *client_window, uint32_t op, uint64_t lba,
                        uint32_t sectors, uint64_t offset, uint32_t exp_owner,
                        int cap_fd, uint64_t *bytes_out)
{
    if (exp_owner != 0 && exp_owner != sdk->owner_gen)
        return -ENODEV;
    if (sectors == 0)
    {
        *bytes_out = 0;
        return 0;
    }
    if (cap_fd < 0)
        return -EINVAL;
    if (op == BLOCK_V2_OP_WRITE && vdev->read_only)
        return -EROFS;
    if (lba > vdev->sector_count || sectors > vdev->sector_count - lba)
        return -ERANGE;

    const uint64_t len = (uint64_t)sectors << 9;
    if (len > BLOCK_IPC_MAX_BYTES)
        return -ERANGE;

    /* Overflow-safe bounds check against the transferred buffer's actual size. */
    const int cap_sz = shm_size(cap_fd);
    if (cap_sz < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)cap_sz;
    if (offset > obj_sz || len > obj_sz - offset)
        return -ERANGE;

    /* Fast path: client supplied a contiguous DMA capability -> zero-copy DMA. */
    errno = 0;
    const uintptr_t pa = dma_phys(cap_fd);
    if (pa != (uintptr_t)-1 && pa != 0)
    {
        const uint64_t data_pa = (uint64_t)pa + offset;
        const int rc = (op == BLOCK_V2_OP_READ)
                           ? vblk_read_phys(vdev, lba, sectors, data_pa)
                           : vblk_write_phys(vdev, lba, sectors, data_pa);
        if (rc < 0)
            return rc;
        *bytes_out = len;
        return 0;
    }

    /* Portable path: plain SHM capability -> bounce through driver's SDK DMA buffer. */
    if (!client_window)
        return -ENOMEM;
    const uint32_t map_flags = (op == BLOCK_V2_OP_READ) ? SHM_WRITABLE : 0u;
    if (shm_map(cap_fd, client_window, map_flags) < 0)
        return errno ? -errno : -EACCES;

    uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
    const int rc = (op == BLOCK_V2_OP_READ)
                       ? vblk_read(vdev, lba, sectors, buf)
                       : vblk_write(vdev, lba, sectors, buf);
    (void)shm_unmap(client_window);

    if (rc < 0)
        return rc;
    *bytes_out = len;
    return 0;
}

static void handle_request(vblk_dev_t *vdev, const mupix_drv_ctx_t *sdk,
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
        uint32_t flags = 0;
        if (vdev->read_only)
            flags |= BLOCK_V2_FLAG_RO;
        if (vdev->has_flush)
            flags |= BLOCK_V2_FLAG_FLUSH;

        rep.words[0] = 0;
        rep.words[1] = (uint64_t)vdev->sector_size | ((uint64_t)flags << 32);
        rep.words[2] = vdev->sector_count;
        rep.words[3] = block_v2_pack_identity(sdk->dev_id, sdk->dev_gen,
                                              sdk->owner_gen);
        break;
    }

    case BLOCK_V2_OP_READ:
    case BLOCK_V2_OP_WRITE:
    {
        uint64_t bytes = 0;
        const int rc = handle_io_v2(vdev, sdk, client_window, op,
                                    req->words[1], sectors, req->words[2],
                                    exp_owner, req->cap_fd, &bytes);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? bytes : 0;
        rep.words[2] = (uint64_t)sdk->owner_gen;
        break;
    }

    case BLOCK_V2_OP_FLUSH:
    {
        int rc = (exp_owner != 0 && exp_owner != sdk->owner_gen)
                     ? -ENODEV
                     : vblk_flush(vdev);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[2] = (uint64_t)sdk->owner_gen;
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
    vblk_dev_t vdev;
    char svc_name[64];
    void *client_window = 0;
    int ep = -1;

    if (mupix_drv_init(&sdk, argc, argv) < 0)
    {
        printf("drv_virtio_blk: SDK init failed (errno %d)\n", errno);
        return 1;
    }

    const int init_rc = vblk_init(&vdev, &sdk);
    if (init_rc < 0)
    {
        printf("drv_virtio_blk: /devices/%s init failed (err %d)\n",
               sdk.info.name, init_rc);
        (void)mupix_drv_report_failed(&sdk, -init_rc);
        mupix_drv_shutdown(&sdk, vdev.dma_quiesced_ok);
        return 1;
    }

    client_window = reserve_client_window();
    ep = endpoint_create();
    if (ep < 0)
    {
        const int err = errno ? errno : ENOMEM;
        vblk_shutdown(&vdev);
        (void)mupix_drv_report_failed(&sdk, err);
        mupix_drv_shutdown(&sdk, vdev.dma_quiesced_ok);
        return 1;
    }

    build_service_name(svc_name, sizeof(svc_name), sdk.info.name);
    uint32_t registration = 0;
    if (service_publish(ep, svc_name, 1, &registration) < 0)
    {
        const int err = errno ? errno : EEXIST;
        printf("drv_virtio_blk: cannot publish /services/%s (errno %d)\n",
               svc_name, err);
        close(ep);
        vblk_shutdown(&vdev);
        (void)mupix_drv_report_failed(&sdk, err);
        mupix_drv_shutdown(&sdk, vdev.dma_quiesced_ok);
        return 1;
    }

    if (mupix_drv_report_ready(&sdk) < 0)
    {
        (void)service_unpublish(svc_name, registration);
        close(ep);
        vblk_shutdown(&vdev);
        mupix_drv_shutdown(&sdk, vdev.dma_quiesced_ok);
        return 1;
    }

    printf("drv_virtio_blk: /devices/%s (%s) -> /services/%s (%u sectors%s)\n",
           sdk.info.name, vblk_transport_name(vdev.transport), svc_name,
           (unsigned)(uint32_t)vdev.sector_count,
           vdev.read_only ? ", ro" : "");

    for (;;)
    {
        if (mupix_drv_should_stop(&sdk))
            break;

        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.deadline_ns = VBLK_RECV_SLICE_NS;

        errno = 0;
        const int rc = ipc_recv_v2(ep, &req);
        if (rc == 0)
        {
            handle_request(&vdev, &sdk, client_window, &req);
            if (vdev.faulted)
                break; /* Stop serving after timeout/ring fault; let drvmgr recover or quarantine. */
            continue;
        }
        if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
        {
            if (!mupix_drv_is_alive(&sdk))
                break; /* Device was revoked or unplugged. */
            continue;
        }
        break;
    }

    (void)service_unpublish(svc_name, registration);
    close(ep);
    vblk_shutdown(&vdev);
    mupix_drv_shutdown(&sdk, vdev.dma_quiesced_ok);
    return vdev.faulted ? 1 : 0;
}
