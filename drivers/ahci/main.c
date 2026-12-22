// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/ahci/main.c - Standalone modular AHCI / SATA userspace block driver
 * (MUPIX 0.8-D).
 *
 * Publishes /services/block.<dev_name> (BLOCK_V2_IPC_PROTO), reports ready to
 * /services/drvmgr, serves concurrent clients with zero-copy DMA or SHM bounce,
 * and flushes SATA cache + quiesces DMA on graceful stop.
 */
#include "ahci_core.h"

#include <block_ipc.h>
#include <errno.h>
#include <ipc.h>
#include <mupix_driver.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define AHCI_CLIENT_WINDOW_SIZE (1024u * 1024u)
#define AHCI_RECV_SLICE_NS      (50ULL * 1000000ULL)

static void build_service_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = BLOCK_V2_SVC_PREFIX;
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, AHCI_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, AHCI_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static int handle_io_v2(ahci_dev_t *adev, const mupix_drv_ctx_t *sdk,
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
    if (op == BLOCK_V2_OP_WRITE && adev->read_only)
        return -EROFS;
    if (lba > adev->sector_count || sectors > adev->sector_count - lba)
        return -ERANGE;

    const uint64_t len = (uint64_t)sectors << AHCI_SECTOR_SHIFT;
    if (len > BLOCK_IPC_MAX_BYTES)
        return -ERANGE;

    const int cap_sz = shm_size(cap_fd);
    if (cap_sz < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)cap_sz;
    if (offset > obj_sz || len > obj_sz - offset)
        return -ERANGE;

    errno = 0;
    const uintptr_t pa = dma_phys(cap_fd);
    if (pa != (uintptr_t)-1 && pa != 0 &&
        (adev->s64a || (uint64_t)pa + offset + len <= 0x100000000ULL))
    {
        const uint64_t data_pa = (uint64_t)pa + offset;
        const int rc = (op == BLOCK_V2_OP_READ)
                           ? ahci_read_phys(adev, lba, sectors, data_pa)
                           : ahci_write_phys(adev, lba, sectors, data_pa);
        if (rc < 0)
            return rc;
        *bytes_out = len;
        return 0;
    }

    if (!client_window)
        return -ENOMEM;
    const uint32_t mflags = (op == BLOCK_V2_OP_READ) ? SHM_WRITABLE : 0u;
    if (shm_map(cap_fd, client_window, mflags) < 0)
        return errno ? -errno : -EACCES;

    uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
    const int rc = (op == BLOCK_V2_OP_READ)
                       ? ahci_read(adev, lba, sectors, buf)
                       : ahci_write(adev, lba, sectors, buf);
    (void)shm_unmap(client_window);

    if (rc < 0)
        return rc;
    *bytes_out = len;
    return 0;
}

static void handle_request(ahci_dev_t *adev, const mupix_drv_ctx_t *sdk,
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
        if (adev->read_only)
            flags |= BLOCK_V2_FLAG_RO;
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)adev->sector_size | ((uint64_t)flags << 32);
        rep.words[2] = adev->sector_count;
        rep.words[3] = block_v2_pack_identity(sdk->dev_id, sdk->dev_gen,
                                              sdk->owner_gen);
        break;
    }
    case BLOCK_V2_OP_READ:
    case BLOCK_V2_OP_WRITE:
    {
        uint64_t bytes = 0;
        const int rc = handle_io_v2(adev, sdk, client_window, op,
                                    req->words[1], sectors, req->words[2],
                                    exp_owner, req->cap_fd, &bytes);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? bytes : 0;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    case BLOCK_V2_OP_FLUSH:
    {
        const int rc = (exp_owner != 0 && exp_owner != sdk->owner_gen)
                           ? -ENODEV
                           : ahci_flush(adev);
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
    ahci_dev_t adev;
    char svc_name[64];

    if (mupix_drv_init(&sdk, argc, argv) < 0)
        return 1;

    const int init_rc = ahci_init(&adev, &sdk);
    if (init_rc < 0)
    {
        printf("drv_ahci: /devices/%s init failed (err %d)\n", sdk.info.name, init_rc);
        (void)mupix_drv_report_failed(&sdk, -init_rc);
        mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
        return 1;
    }

    void *client_window = reserve_client_window();
    int ep = endpoint_create();
    if (ep < 0)
    {
        ahci_shutdown(&adev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : ENOMEM);
        mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
        return 1;
    }

    build_service_name(svc_name, sizeof(svc_name), sdk.info.name);
    uint32_t registration = 0;
    if (service_publish(ep, svc_name, 1, &registration) < 0 || mupix_drv_report_ready(&sdk) < 0)
    {
        (void)service_unpublish(svc_name, registration);
        close(ep);
        ahci_shutdown(&adev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : EIO);
        mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
        return 1;
    }

    printf("drv_ahci: /devices/%s port %u (%s) -> /services/%s (%u sectors)\n",
           sdk.info.name, (unsigned)adev.port,
           adev.model[0] ? adev.model : "SATA", svc_name,
           (unsigned)(uint32_t)adev.sector_count);

    for (;;)
    {
        if (mupix_drv_should_stop(&sdk))
            break;
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.deadline_ns = AHCI_RECV_SLICE_NS;
        errno = 0;
        if (ipc_recv_v2(ep, &req) == 0)
        {
            handle_request(&adev, &sdk, client_window, &req);
            if (adev.faulted)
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
    ahci_shutdown(&adev);
    mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
    return adev.faulted ? 1 : 0;
}
