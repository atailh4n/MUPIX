// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/blksrv.c - the user-space block server (block.v2 / IPC v2).
 *
 * Owns one block device capability (/devices/hda... on ATA, /devices/vda...
 * on virtio-blk) or proxies one standalone modular block driver
 * (/services/block.<dev>) without racing drvmgr for hardware ownership.
 * Serves requests from concurrent clients over IPC v2 (BLOCK_V2_IPC_PROTO).
 *
 * USAGE: blksrv <endpoint-fd> [ready-fd] [--device <name>]
 *
 * With no claimable disk the server stays alive and answers QUERY/IO with
 * -ENODEV, so clients get a clean error instead of blocking forever.
 */
#include "dev.h"

#include <block_ipc.h>
#include <blockclient.h>
#include <device.h>
#include <devfs.h>
#include <errno.h>
#include <libblock/block.h>
#include <libblock/partition.h>
#include <log.h>
#include <log_service.h>
#include <fcntl.h>
#include <fsclient.h>
#include <ipc.h>
#include <mupix_ids.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BLKSRV_MAX_WINDOW (1024u * 1024u) /* SHM_MAX_SIZE */

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

#if defined(__i386__) || defined(__x86_64__)
static const char *backend_name = "ATA PIO";
#else
static const char *backend_name = "virtio-blk";
#endif

static const char *g_target_dev = 0;
static void *g_client_window = 0;
static log_service_t g_log;

static block_client_t g_v2client;
static char g_v2dev_name[DEVICE_NAME_MAX];
/* Keep the full registry identity across endpoint loss and driver restarts. */
static uint32_t g_v2dev_id, g_v2dev_gen;
static int g_v2proxy_active = 0;
static int g_v2proxy_mode = 0;

/*
 * One lock for every transfer into the block backend: the block.v2 server
 * loop and the /dev node thread both reach the same ATA/virtio device.
 */
static int g_blk_io_busy;

static void blk_io_lock(void)
{
    while (__atomic_test_and_set(&g_blk_io_busy, __ATOMIC_ACQUIRE))
        ;
}

static void blk_io_unlock(void)
{
    __atomic_clear(&g_blk_io_busy, __ATOMIC_RELEASE);
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, BLKSRV_MAX_WINDOW, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, BLKSRV_MAX_WINDOW) < 0)
        return 0;
    return hint;
}

static int v2proxy_read(blk_dev_t *d, uint64_t lba, uint32_t count,
                        uint8_t *buf, uintptr_t pa)
{
    (void)d;
    (void)pa;
    errno = 0;
    if (block_client_read(&g_v2client, lba, count, buf) < 0)
        return errno ? -errno : BLKSRV_ERR_IO;
    return BLKSRV_OK;
}

static int v2proxy_write(blk_dev_t *d, uint64_t lba, uint32_t count,
                         const uint8_t *buf, uintptr_t pa)
{
    (void)d;
    (void)pa;
    errno = 0;
    if (block_client_write(&g_v2client, lba, count, buf) < 0)
        return errno ? -errno : BLKSRV_ERR_IO;
    return BLKSRV_OK;
}

static int v2proxy_flush(blk_dev_t *d)
{
    (void)d;
    errno = 0;
    if (block_client_flush(&g_v2client) < 0)
        return errno ? -errno : BLKSRV_ERR_IO;
    return BLKSRV_OK;
}

static int is_virtio_blk_info(const mupix_device_info_t *info)
{
    if (!info || info->kind != DEVICE_KIND_BLOCK)
        return 0;
    if (info->owner_kind == DEVICE_OWNER_KERNEL)
        return 0;
    if (info->bus_type == DEVICE_BUS_VIRTIO_MMIO && info->device_id == 2u)
        return 1;
    if (info->bus_type == DEVICE_BUS_PCI && info->vendor_id == 0x1AF4u &&
        (info->device_id == 0x1001u || info->device_id == 0x1042u))
        return 1;
    return 0;
}

static int is_nvme_blk_info(const mupix_device_info_t *info)
{
    if (!info || info->kind != DEVICE_KIND_BLOCK)
        return 0;
    if (info->owner_kind == DEVICE_OWNER_KERNEL)
        return 0;
    return info->bus_type == DEVICE_BUS_PCI && info->class_code == 0x010802u;
}

static int is_ahci_blk_info(const mupix_device_info_t *info)
{
    if (!info || info->kind != DEVICE_KIND_BLOCK)
        return 0;
    if (info->owner_kind == DEVICE_OWNER_KERNEL)
        return 0;
    return info->bus_type == DEVICE_BUS_PCI && info->class_code == 0x010601u;
}

static int has_standalone_virtio_blk(void)
{
    struct mupix_stat st;
    return stat("/drv_virtio_blk", &st) == 0 || stat("drv_virtio_blk", &st) == 0;
}

static int has_standalone_nvme(void)
{
    struct mupix_stat st;
    return stat("/drv_nvme", &st) == 0 || stat("drv_nvme", &st) == 0;
}

static int has_standalone_ahci(void)
{
    struct mupix_stat st;
    return stat("/drv_ahci", &st) == 0 || stat("drv_ahci", &st) == 0;
}

static int is_standalone_blk_info(const mupix_device_info_t *info,
                                  int has_vblk, int has_nvme, int has_ahci)
{
    if (has_vblk && is_virtio_blk_info(info))
        return 1;
    if (has_nvme && is_nvme_blk_info(info))
        return 1;
    if (has_ahci && is_ahci_blk_info(info))
        return 1;
    return 0;
}

static int matches_target(const mupix_device_info_t *info)
{
    if (!g_target_dev || !g_target_dev[0])
        return 1;
    return strcmp(info->name, g_target_dev) == 0;
}

static void make_v2_svc_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = BLOCK_V2_SVC_PREFIX;
    size_t pos = 0;

    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

/*
 * Try to connect to one specific standalone block driver (/services/block.<name>).
 */
static int v2proxy_connect_one(blk_dev_t *dev, const mupix_device_info_t *info)
{
    char svc_name[64];
    const char *name = info->name;

    if (!name[0] || info->owner_kind != DEVICE_OWNER_USER)
        return BLKSRV_ERR_NODEV;

    make_v2_svc_name(svc_name, sizeof(svc_name), name);
    if (block_client_init_v2(&g_v2client, svc_name) != 0)
        return BLKSRV_ERR_NODEV;

    /* IPC v2 packs the low 16 bits of dev_gen. The full generation was
     * checked against the device list before opening the service. */
    if (g_v2client.dev_id != info->dev_id ||
        g_v2client.dev_gen != (info->dev_gen & 0xffffu) ||
        g_v2client.owner_gen != info->owner_gen ||
        (g_v2dev_id && (dev->sector_size != g_v2client.sector_size ||
                        dev->sector_count != g_v2client.sector_count)))
    {
        block_client_close(&g_v2client);
        return BLKSRV_ERR_NODEV;
    }
    g_v2dev_id = info->dev_id;
    g_v2dev_gen = info->dev_gen;
    size_t n = 0;
    while (name[n] && n + 1 < sizeof(g_v2dev_name))
    {
        g_v2dev_name[n] = name[n];
        n++;
    }
    g_v2dev_name[n] = '\0';

    dev->fd = g_v2client.ep;
    dev->name = g_v2dev_name;
    dev->dev_id = info->dev_id;
    dev->dev_gen = info->dev_gen;
    dev->owner_gen = g_v2client.owner_gen;
    dev->flags = g_v2client.flags;
    dev->sector_size = g_v2client.sector_size;
    dev->sector_count = g_v2client.sector_count;
    dev->read = v2proxy_read;
    dev->write = (g_v2client.flags & BLOCK_V2_FLAG_RO) ? 0 : v2proxy_write;
    dev->flush = v2proxy_flush;
    dev->priv = &g_v2client;
    g_v2proxy_active = 1;
    g_v2proxy_mode = 1;
    backend_name = is_nvme_blk_info(info)
                       ? "NVMe (IPC v2 drv_nvme)"
                       : is_ahci_blk_info(info)
                             ? "AHCI SATA (IPC v2 drv_ahci)"
                             : "virtio-blk (IPC v2 drv_virtio_blk)";
    return BLKSRV_OK;
}

/*
 * Connect to a standalone modular block driver (/services/block.<dev>) managed
 * by drvmgr instead of racing for raw hardware ownership (MUPIX 0.7-H / 0.8).
 * A mounted filesystem must only reconnect to its original disk. A driver
 * restart changes owner_gen, while removal changes the device generation.
 */
static int v2proxy_open(blk_dev_t *dev, int wait_iters)
{
    static mupix_device_info_t devices[DEVICE_MAX];
    const int has_vblk = has_standalone_virtio_blk();
    const int has_nvme = has_standalone_nvme();
    const int has_ahci = has_standalone_ahci();

    if (!has_vblk && !has_nvme && !has_ahci)
        return BLKSRV_ERR_NODEV;

    for (int iter = 0; iter <= wait_iters; iter++)
    {
        int count = device_list(devices, DEVICE_MAX, NULL);
        int saw_candidate = 0;

        for (int i = 0; i < count; ++i)
        {
            const mupix_device_info_t *info = &devices[i];
            if (!matches_target(info))
                continue;
            if (!is_standalone_blk_info(info, has_vblk, has_nvme, has_ahci))
                continue;
            if (g_v2dev_id && (info->dev_id != g_v2dev_id ||
                               info->dev_gen != g_v2dev_gen))
                continue;
            saw_candidate = 1;

            if (v2proxy_connect_one(dev, info) == BLKSRV_OK)
                return BLKSRV_OK;
            /* Give the first disk time to publish during concurrent boot. */
            if (iter < wait_iters)
                break;
        }

        if (!saw_candidate || iter == wait_iters)
            break;
        sleep(5);
    }

    return BLKSRV_ERR_NODEV;
}

static void v2proxy_refresh(blk_dev_t *dev, int *have_dev, int wait_iters)
{
    if (g_v2proxy_active)
    {
        block_client_close(&g_v2client);
        g_v2proxy_active = 0;
    }
    if (v2proxy_open(dev, wait_iters) == BLKSRV_OK)
    {
        *have_dev = 1;
    }
    else
    {
        *have_dev = 0;
        dev->fd = -1;
    }
}

static int blk_open(blk_dev_t *dev)
{
    static mupix_device_info_t devices[DEVICE_MAX];
    const int standalone = has_standalone_virtio_blk() ||
                           has_standalone_nvme() ||
                           has_standalone_ahci();

#if defined(__i386__) || defined(__x86_64__)
    int count = device_list(devices, DEVICE_MAX, NULL);
    for (int i = 0; i < count; ++i) {
        const mupix_device_info_t *info = &devices[i];
        if (!matches_target(info))
            continue;
        if (info->kind != DEVICE_KIND_BLOCK || info->state != DEVICE_STATE_UNBOUND)
            continue;
        if (ata_open(dev, info) == BLKSRV_OK)
            return BLKSRV_OK;
    }
    if (standalone) {
        g_v2proxy_mode = 1;
        return v2proxy_open(dev, 40);
    }
#else
    if (standalone) {
        g_v2proxy_mode = 1;
        return v2proxy_open(dev, 40);
    }
    int count = device_list(devices, DEVICE_MAX, NULL);
    for (int i = 0; i < count; ++i) {
        const mupix_device_info_t *info = &devices[i];
        if (!matches_target(info))
            continue;
        if (info->kind != DEVICE_KIND_BLOCK || info->state != DEVICE_STATE_UNBOUND)
            continue;
        if (virtio_blk_open(dev, info) == BLKSRV_OK) {
            g_v2proxy_mode = 0;
            return BLKSRV_OK;
        }
    }
#endif
    return BLKSRV_ERR_NODEV;
}

/*
 * Validate bounds against shm_size(cap), map the client's buffer capability,
 * run the transfer, and unmap.  The caller closes @cap.
 */
static int handle_io_v2(blk_dev_t *dev, uint32_t op, uint64_t lba,
                        uint32_t sectors, uint64_t offset, uint32_t exp_owner,
                        int cap, uint64_t *bytes_out)
{
    uint8_t *buf;
    uintptr_t pa = 0;
    uint64_t len;
    int rc;

    if (exp_owner != 0 && exp_owner != dev->owner_gen)
        return -ENODEV;
    if (sectors == 0) {
        *bytes_out = 0;
        return 0;
    }
    if (cap < 0)
        return -EINVAL;
    if (op == BLOCK_V2_OP_WRITE && !dev->write)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    len = (uint64_t)sectors * dev->sector_size;
    if (len > BLOCK_IPC_MAX_BYTES)
        return -ERANGE;

    const int cap_size = shm_size(cap);
    if (cap_size < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)cap_size;
    if (offset > obj_sz || len > obj_sz - offset)
        return -ERANGE;

    if (!g_client_window)
        return -ENOMEM;

    const unsigned int map_flags = (op == BLOCK_V2_OP_READ) ? SHM_WRITABLE : 0u;
    if (shm_map(cap, g_client_window, map_flags) < 0)
        return errno ? -errno : -EACCES;

    buf = (uint8_t *)g_client_window + (size_t)offset;

    /* Zero-copy physical address if the client passed a DMA capability. */
    errno = 0;
    const uintptr_t phys = dma_phys(cap);
    if (phys != (uintptr_t)-1 && phys != 0)
        pa = phys + (uintptr_t)offset;

    blk_io_lock();
    if (op == BLOCK_V2_OP_READ)
        rc = dev->read(dev, lba, sectors, buf, pa);
    else if (dev->write)
        rc = dev->write(dev, lba, sectors, buf, pa);
    else
        rc = -EROFS;
    blk_io_unlock();

    (void)shm_unmap(g_client_window);

    if (rc < 0)
        return rc;

    *bytes_out = len;
    return 0;
}

/* Implemented with the /dev node code below. */
static uint32_t fill_blk_list(blk_list_t *list);

static void handle_request(blk_dev_t *dev, int *have_dev,
                           const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, BLOCK_V2_IPC_PROTO);

    if (req->proto != BLOCK_V2_IPC_PROTO) {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = block_v2_req_op(req->words[0]);
    const uint32_t sectors = block_v2_req_sectors(req->words[0]);
    const uint64_t lba = req->words[1];
    const uint64_t offset = req->words[2];
    const uint32_t exp_owner = (uint32_t)req->words[3];

    switch (op) {
    case BLOCK_V2_OP_QUERY:
        if (g_v2proxy_mode) {
            if (!*have_dev || block_client_probe_v2(&g_v2client) < 0)
                v2proxy_refresh(dev, have_dev, 10);
        }
        if (*have_dev) {
            rep.words[0] = 0;
            rep.words[1] = (uint64_t)dev->sector_size |
                           ((uint64_t)dev->flags << 32);
            rep.words[2] = dev->sector_count;
            rep.words[3] = block_v2_pack_identity(dev->dev_id, dev->dev_gen,
                                                  dev->owner_gen);
        } else {
            rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        }
        break;

    case BLOCK_V2_OP_READ:
    case BLOCK_V2_OP_WRITE:
        if (!*have_dev && g_v2proxy_mode)
            v2proxy_refresh(dev, have_dev, 10);

        if (!*have_dev) {
            rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        } else {
            uint64_t bytes = 0;
            int rc = handle_io_v2(dev, op, lba, sectors, offset, exp_owner,
                                  req->cap_fd, &bytes);

            /*
             * If the underlying modular driver was unbound/rebound, the old
             * endpoint fails with -EPIPE/-ENODEV:
             *   - WRITE is NEVER retried when its outcome is uncertain.
             *   - If caller pinned exp_owner, refresh for new QUERY callers
             *     but do not transparently redirect stale owner_gen handles.
             *   - Only an unpinned READ (exp_owner == 0) may retry once.
             */
            if ((rc == -EPIPE || rc == -ENODEV) && g_v2proxy_active) {
                v2proxy_refresh(dev, have_dev,
                                (op == BLOCK_V2_OP_READ && exp_owner == 0)
                                    ? 10
                                    : 0);
                if (op == BLOCK_V2_OP_READ && exp_owner == 0 && *have_dev) {
                    bytes = 0;
                    rc = handle_io_v2(dev, op, lba, sectors, offset, 0,
                                      req->cap_fd, &bytes);
                }
            }

            rep.words[0] = (uint64_t)(int64_t)rc;
            rep.words[1] = rc == 0 ? bytes : 0;
            rep.words[2] = (uint64_t)dev->owner_gen;
            if (rc < 0 && rc != -ENODEV && rc != -EINVAL && rc != -ERANGE)
                (void)log_service_event(&g_log, LOG_EVENT_BLOCK_IO_ERROR, rc,
                                        "block io failed op=%u",
                                        (unsigned)op);
        }
        break;

    case BLOCK_V2_OP_FLUSH:
        if (!*have_dev) {
            rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        } else if (exp_owner != 0 && exp_owner != dev->owner_gen) {
            rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        } else {
            blk_io_lock();
            const int rc = dev->flush ? dev->flush(dev) : 0;
            blk_io_unlock();
            rep.words[0] = (uint64_t)(int64_t)rc;
            rep.words[2] = (uint64_t)dev->owner_gen;
        }
        break;

    case BLOCK_V2_OP_LIST:
    {
        const int cap_size = req->cap_fd >= 0 ? shm_size(req->cap_fd) : -1;

        if (cap_size < (int)sizeof(blk_list_t) || !g_client_window) {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        if (shm_map(req->cap_fd, g_client_window, SHM_WRITABLE) < 0) {
            rep.words[0] = (uint64_t)(int64_t)(errno ? -errno : -EACCES);
            break;
        }
        blk_list_t *list = g_client_window;
        const uint32_t count = fill_blk_list(list);

        (void)shm_unmap(g_client_window);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)count;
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

/* ------------------------------------------------------------------ */
/* /dev nodes and BLK_LIST (task 02 V7, plan 0.10-03 B4)               */
/* ------------------------------------------------------------------ */

/*
 * The claimed disk and every partition the scanner finds are published as
 * /dev nodes.  The block.v2 loop speaks IPC v2, so it cannot receive the
 * kernel's legacy devfs call on the same endpoint; every node owns a
 * second endpoint and a small thread.  All transfers are serialized by
 * blk_io_lock().
 *
 * Names follow Linux: a disk whose name ends in a digit gets a "p"
 * separator ("nvme0n1p1"), otherwise the partition number is appended
 * ("vda1").
 */
#define BLKSRV_MAX_NODES  (1u + PARTITION_MAX)
#define BLKSRV_NODE_STACK 8192u

/* Adapter from the backend blk_dev_t to the generic block layer, so the
 * partition scanner and the window devices can sit on top of it. */
typedef struct blk_adapter {
    block_device_t block;
    blk_dev_t *dev;
} blk_adapter_t;

typedef struct blk_node {
    int used;
    int ep;
    block_device_t *blk;
    partition_subdev_t sub;
} blk_node_t;

static blk_adapter_t g_disk_adapter;
static blk_node_t g_nodes[BLKSRV_MAX_NODES];
static uint8_t g_node_stacks[BLKSRV_MAX_NODES][BLKSRV_NODE_STACK]
    __attribute__((aligned(16)));

/* Disk identity published through BLK_LIST. */
static char g_disk_name[DEVICE_NAME_MAX];
static partition_t g_parts[PARTITION_MAX];
static size_t g_part_count;
static partition_disk_t g_disk_info;
static uint32_t g_disk_sector_size;
static uint64_t g_disk_sector_count;
static int g_disk_writable;

static void copy_name(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    if (!dst || cap == 0)
        return;
    while (src && src[n] && n + 1 < cap) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

/* "<disk>p<n>" when the disk name ends in a digit, "<disk><n>" otherwise. */
static void part_node_name(char *dst, size_t cap, const char *disk,
                           uint32_t index)
{
    char digits[10];
    uint32_t v = index;
    size_t n = 0;
    int d = 0;

    while (disk && disk[n] && n + 1 < cap) {
        dst[n] = disk[n];
        n++;
    }
    if (n > 0 && disk[n - 1] >= '0' && disk[n - 1] <= '9' && n + 1 < cap)
        dst[n++] = 'p';
    if (v == 0)
        digits[d++] = '0';
    while (v > 0 && d < (int)sizeof(digits)) {
        digits[d++] = (char)('0' + v % 10u);
        v /= 10u;
    }
    while (d > 0 && n + 1 < cap)
        dst[n++] = digits[--d];
    dst[n] = '\0';
}

static int adapter_read(block_device_t *b, uint64_t lba, uint32_t count,
                        void *buf)
{
    blk_adapter_t *a = b->driver_data;

    return a->dev->read(a->dev, lba, count, buf, 0);
}

static int adapter_write(block_device_t *b, uint64_t lba, uint32_t count,
                         const void *buf)
{
    blk_adapter_t *a = b->driver_data;

    if (!a->dev->write)
        return BLKSRV_ERR_ROFS;
    return a->dev->write(a->dev, lba, count, buf, 0);
}

/* Sector size is a power of two on every supported backend: use shifts,
 * 64-bit division would pull in __udivdi3 on i386. */
static int blk_sector_shift(uint32_t sector_size, uint32_t *shift)
{
    uint32_t s = 0;

    if (!sector_size || (sector_size & (sector_size - 1)) != 0)
        return -1;
    while ((1u << s) < sector_size)
        s++;
    *shift = s;
    return 0;
}

static int devfs_blk_open(void *ctx, const devfs_req_t *req, uint32_t *token)
{
    (void)req;
    if (!ctx)
        return -ENODEV;
    *token = 0;
    return 0;
}

static int devfs_blk_read(void *ctx, uint32_t token, uint64_t off, void *buf,
                          uint32_t len, uint32_t *done)
{
    blk_node_t *node = ctx;
    block_device_t *blk = node ? node->blk : NULL;
    uint32_t shift;
    int rc;

    (void)token;
    if (!blk || !blk->read || blk_sector_shift(blk->sector_size, &shift) < 0)
        return -ENODEV;
    if ((off & (blk->sector_size - 1)) != 0 ||
        (len & (blk->sector_size - 1)) != 0)
        return -EINVAL;
    const uint64_t lba = off >> shift;
    const uint32_t count = len >> shift;
    if (count == 0) {
        *done = 0;
        return 0;
    }
    if (lba > blk->sector_count || count > blk->sector_count - lba)
        return -ERANGE;
    blk_io_lock();
    rc = block_read(blk, lba, count, buf);
    blk_io_unlock();
    if (rc < 0)
        return -EIO;
    *done = len;
    return 0;
}

static int devfs_blk_write(void *ctx, uint32_t token, uint64_t off,
                           const void *buf, uint32_t len, uint32_t *done)
{
    blk_node_t *node = ctx;
    block_device_t *blk = node ? node->blk : NULL;
    uint32_t shift;
    int rc;

    (void)token;
    if (!blk || blk_sector_shift(blk->sector_size, &shift) < 0)
        return -ENODEV;
    if (!blk->write)
        return -EROFS;
    if ((off & (blk->sector_size - 1)) != 0 ||
        (len & (blk->sector_size - 1)) != 0)
        return -EINVAL;
    const uint64_t lba = off >> shift;
    const uint32_t count = len >> shift;
    if (count == 0) {
        *done = 0;
        return 0;
    }
    if (lba > blk->sector_count || count > blk->sector_count - lba)
        return -ERANGE;
    blk_io_lock();
    rc = block_write(blk, lba, count, buf);
    blk_io_unlock();
    if (rc < 0)
        return -EIO;
    *done = len;
    return 0;
}

static int devfs_blk_close(void *ctx, uint32_t token)
{
    (void)ctx;
    (void)token;
    return 0;
}

static const devfs_server_ops_t g_devfs_blk_ops = {
    .open = devfs_blk_open,
    .read = devfs_blk_read,
    .write = devfs_blk_write,
    .close = devfs_blk_close,
};

static void devfs_node_thread(void *arg)
{
    blk_node_t *node = arg;

    for (;;) {
        uintptr_t words[4];
        int cap = -1;
        int st;

        if (recv(node->ep, words, &cap) < 0)
            continue;
        st = devfs_server_handle(cap, &g_devfs_blk_ops, node);
        if (cap >= 0)
            close(cap);
        (void)reply((uintptr_t)st, 0, 0, 0);
    }
}

static int publish_node(blk_node_t *node, const char *name,
                        block_device_t *blk, uint32_t slot)
{
    mupix_dev_sec_t sec = { MUPIX_UID_BLOCK, MUPIX_GID_DISK, 0660 };

    node->blk = blk;
    node->ep = endpoint_create();
    if (node->ep < 0)
        return -1;
    (void)dev_unregister(name);
    if (dev_register(name, node->ep, DEVFS_TYPE_BLK, &sec) < 0) {
        close(node->ep);
        node->ep = -1;
        return -1;
    }
    if (mupix_thread_start(devfs_node_thread, node,
                           (uintptr_t)g_node_stacks[slot] + BLKSRV_NODE_STACK,
                           0, NULL, NULL, 0) <= 0) {
        (void)dev_unregister(name);
        close(node->ep);
        node->ep = -1;
        return -1;
    }
    node->used = 1;
    return 0;
}

/*
 * Scan the disk once and publish /dev/<disk> plus /dev/<disk>[p]<n>.
 * The scan is best effort: a corrupt table leaves only the whole disk.
 */
static void publish_block_nodes(blk_dev_t *dev)
{
    char name[DEVICE_NAME_MAX];
    int rc;

    memset(&g_disk_info, 0, sizeof(g_disk_info));
    g_part_count = 0;
    g_disk_sector_size = dev->sector_size;
    g_disk_sector_count = dev->sector_count;
    g_disk_writable = dev->write != NULL;
    copy_name(g_disk_name, sizeof(g_disk_name), dev->name ? dev->name : "blk");

    memset(&g_disk_adapter, 0, sizeof(g_disk_adapter));
    g_disk_adapter.dev = dev;
    g_disk_adapter.block.name = g_disk_name;
    g_disk_adapter.block.sector_size = dev->sector_size;
    g_disk_adapter.block.sector_count = dev->sector_count;
    g_disk_adapter.block.read = adapter_read;
    g_disk_adapter.block.write = dev->write ? adapter_write : NULL;
    g_disk_adapter.block.driver_data = &g_disk_adapter;

    rc = partition_scan_ex(&g_disk_adapter.block, g_parts, PARTITION_MAX,
                           &g_part_count, &g_disk_info);
    if (rc != PARTITION_OK) {
        printf("blksrv: partition scan failed (%d); publishing the whole disk\n",
               rc);
        g_part_count = 0;
    }

    (void)publish_node(&g_nodes[0], g_disk_name, &g_disk_adapter.block, 0);

    for (size_t i = 0; i < g_part_count; i++) {
        blk_node_t *node = &g_nodes[1 + i];

        if (partition_subdev_init(&node->sub, &g_disk_adapter.block,
                                  &g_parts[i]) != PARTITION_OK)
            continue;
        if (!g_disk_writable)
            node->sub.block.write = 0;
        part_node_name(name, sizeof(name), g_disk_name, (uint32_t)(i + 1));
        if (publish_node(node, name, &node->sub.block,
                         (uint32_t)(1 + i)) == 0)
            printf("blksrv: /dev/%s = partition %u, %u sectors from LBA %u\n",
                   name, (unsigned)(i + 1),
                   (unsigned)(uint32_t)g_parts[i].sector_count,
                   (unsigned)(uint32_t)g_parts[i].start_lba);
    }
}

static void fill_blk_entry(blk_dev_info_t *e, const char *name,
                           uint32_t index, uint64_t start, uint64_t nsect,
                           uint32_t sector_size, int writable,
                           const partition_t *part)
{
    memset(e, 0, sizeof(*e));
    copy_name(e->dev, sizeof(e->dev), name);
    e->index = index;
    e->sector_size = sector_size;
    e->flags = ((part && part->is_gpt) || (!part && g_disk_info.is_gpt))
                   ? BLK_INFO_FLAG_GPT
                   : 0;
    if (writable)
        e->flags |= BLK_INFO_FLAG_WRITABLE;
    e->start_lba = start;
    e->nsect = nsect;
    if (part) {
        e->disk_sig = part->disk_signature;
        memcpy(e->part_guid, part->part_guid, 16);
        memcpy(e->disk_guid, part->disk_guid, 16);
    } else {
        e->disk_sig = g_disk_info.mbr_signature;
        memcpy(e->disk_guid, g_disk_info.gpt_disk_guid, 16);
    }
}

static uint32_t fill_blk_list(blk_list_t *list)
{
    memset(list, 0, sizeof(*list));
    list->magic = BLK_LIST_MAGIC;
    list->version = BLK_LIST_VERSION;
    list->entry_size = sizeof(blk_dev_info_t);
    if (g_disk_name[0] == '\0')
        return 0;

    if (list->count < BLK_LIST_MAX) {
        fill_blk_entry(&list->entries[list->count], g_disk_name, 0, 0,
                       g_disk_sector_count, g_disk_sector_size,
                       g_disk_writable, NULL);
        list->count++;
    }
    for (size_t i = 0; i < g_part_count && list->count < BLK_LIST_MAX; i++) {
        char name[DEVICE_NAME_MAX];

        part_node_name(name, sizeof(name), g_disk_name, (uint32_t)(i + 1));
        fill_blk_entry(&list->entries[list->count], name, (uint32_t)(i + 1),
                       g_parts[i].start_lba, g_parts[i].sector_count,
                       g_disk_sector_size, g_disk_writable, &g_parts[i]);
        list->count++;
    }
    return list->count;
}

int main(int argc, char **argv)
{
    blk_dev_t dev;
    int have_dev;
    int ep;
    int ready_fd = -1;
    int arg_idx = 2;

    fs_libc_bypass(1);

    if (argc < 2) {
        write(2, "blksrv: usage: blksrv <endpoint-fd> [ready-fd] [--device <name>]\n", 65);
        return 1;
    }
    ep = parse_fd(argv[1]);
    if (ep < 0) {
        write(2, "blksrv: bad endpoint fd\n", 25);
        return 1;
    }
    if (argc > 2 && argv[2][0] != '-') {
        ready_fd = parse_fd(argv[2]);
        if (ready_fd < 0) {
            write(2, "blksrv: bad ready fd\n", 21);
            return 1;
        }
        arg_idx = 3;
    }

    for (int i = arg_idx; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            g_target_dev = argv[++i];
        } else {
            printf("blksrv: ignoring unknown option '%s'\n", argv[i]);
        }
    }

    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    have_dev = blk_open(&dev) == BLKSRV_OK;

    (void)log_service_open(&g_log, "blksrv");

    g_client_window = reserve_client_window();
    if (!g_client_window) {
        printf("blksrv: cannot reserve client mapping window\n");
        (void)log_service_note(&g_log, LOG_SEV_ERROR, 0, -ENOMEM,
                               "cannot reserve client mapping window");
        return 1;
    }

    if (have_dev) {
        printf("blksrv: opened /devices/%s (%s), %d sectors of %d bytes\n",
               dev.name, backend_name, (int)(uint32_t)dev.sector_count,
               (int)dev.sector_size);
        (void)log_service_event(&g_log, LOG_EVENT_BLOCK_MEDIA, 0,
                                "opened %s (%s), %u sectors of %u bytes",
                                dev.name, backend_name,
                                (unsigned)dev.sector_count,
                                (unsigned)dev.sector_size);
    } else {
        printf("blksrv: no block device found; serving errors only\n");
        (void)log_service_note(&g_log, LOG_SEV_WARN, LOG_EVENT_BLOCK_IO_ERROR,
                               -ENODEV, "no block device found");
    }

    /*
     * Publish the claimed disk and its partitions as /dev nodes.  A
     * restarted blksrv replaces its previous nodes (same service uid owns
     * the old ones).
     */
    if (have_dev)
        publish_block_nodes(&dev);

    if (ready_fd >= 0) {
        const char ready = 'R';
        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    for (;;) {
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);

        if (ipc_recv_v2(ep, &req) < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return 1;
        }
        handle_request(&dev, &have_dev, &req);
    }
}
