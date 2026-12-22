// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/virtio_blk.c - virtio-blk backend of the block server (riscv64).
 *
 * The kernel's virtio-mmio transport is reimplemented here in user space
 * over the claimed device's MMIO window with reset, feature
 * negotiation, queue 0 setup, then one 3-descriptor request chain per
 * transfer (header, data, status).  The device is polled; no interrupt is
 * enabled.
 *
 * PHYSICAL MEMORY IS THE POINT.  Every address the device reads from a
 * descriptor is a guest-physical address, so:
 *   - the descriptor/available/used rings and the header/status live in a
 *     DMA buffer (dma_create) whose physical address the server knows;
 *   - the client's data buffer must also be a DMA buffer: the server maps
 *     the capability it received and asks dma_phys() for its physical
 *     base.  A plain shm is refused (-EINVAL) rather than copied.
 *
 * The server uses a separate disk (vdb in the test setup): taking the
 * device over resets its queue, which would break the kernel's own
 * virtio-blk driver still serving /disk on vda.  See blksrv.c.
 */
#include "dev.h"

#include <device.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* virtio-mmio register offsets (virtio spec 4.2.2). */
#define VIRTIO_MMIO_MAGIC_VALUE        0x000
#define VIRTIO_MMIO_VERSION            0x004
#define VIRTIO_MMIO_DEVICE_ID          0x008
#define VIRTIO_MMIO_VENDOR_ID          0x00c
#define VIRTIO_MMIO_DEVICE_FEATURES    0x010
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIRTIO_MMIO_DRIVER_FEATURES    0x020
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIRTIO_MMIO_GUEST_PAGE_SIZE    0x028
#define VIRTIO_MMIO_QUEUE_SEL         0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX     0x034
#define VIRTIO_MMIO_QUEUE_NUM         0x038
#define VIRTIO_MMIO_QUEUE_ALIGN       0x03c
#define VIRTIO_MMIO_QUEUE_PFN         0x040
#define VIRTIO_MMIO_QUEUE_READY       0x044
#define VIRTIO_MMIO_QUEUE_NOTIFY      0x050
#define VIRTIO_MMIO_INTERRUPT_STATUS  0x060
#define VIRTIO_MMIO_INTERRUPT_ACK     0x064
#define VIRTIO_MMIO_STATUS           0x070
#define VIRTIO_MMIO_QUEUE_DESC_LOW    0x080
#define VIRTIO_MMIO_QUEUE_DESC_HIGH   0x084
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW  0x090
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH 0x094
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW  0x0a0
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH 0x0a4
#define VIRTIO_MMIO_CONFIG_GENERATION 0x0fc
#define VIRTIO_MMIO_CONFIG           0x100

#define VIRTIO_MMIO_MAGIC 0x74726976u /* "virt" */

/* Device status bits and the virtio-blk feature/request values. */
#define VIRTIO_STATUS_ACKNOWLEDGE 1u
#define VIRTIO_STATUS_DRIVER      2u
#define VIRTIO_STATUS_DRIVER_OK   4u
#define VIRTIO_STATUS_FEATURES_OK 8u

#define VIRTIO_F_VERSION_1 32u
#define VIRTIO_BLK_F_RO    5u

#define VIRTIO_BLK_T_IN  0u
#define VIRTIO_BLK_T_OUT 1u

#define VIRTQ_DESC_F_NEXT  1u
#define VIRTQ_DESC_F_WRITE 2u

#define VB_SECTOR_SIZE 512u
#define VB_MAX_SECTORS 64u
#define VB_QUEUE_SIZE  64u
#define VB_POLL_LIMIT  10000000u
#define VB_RING_BYTES  16384u

typedef struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} virtq_desc_t;

typedef struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} virtq_used_elem_t;

typedef struct virtio_blk_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_blk_hdr_t;

typedef struct vb_priv {
    uint32_t version;
    volatile uint32_t *regs;

    uint16_t qsize;
    uint16_t last_used;
    virtq_desc_t *desc;
    volatile uint16_t *avail_flags;
    volatile uint16_t *avail_idx;
    volatile uint16_t *avail_ring;
    volatile uint16_t *used_flags;
    volatile uint16_t *used_idx;
    volatile virtq_used_elem_t *used_ring;

    virtio_blk_hdr_t *hdr;
    volatile uint8_t *status;
    uint64_t hdr_pa;

    int bounce_fd;
    uint8_t *bounce;
    uint64_t bounce_pa;

    uint64_t capacity;
    int read_only;
} vb_priv_t;

static vb_priv_t vb;

static uint32_t reg_read(vb_priv_t *p, uint32_t off)
{
    return p->regs[off / 4];
}

static void reg_write(vb_priv_t *p, uint32_t off, uint32_t value)
{
    p->regs[off / 4] = value;
}

static void fence_full(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static void reg_write64(vb_priv_t *p, uint32_t off_lo, uint32_t off_hi,
                        uint64_t value)
{
    reg_write(p, off_lo, (uint32_t)value);
    reg_write(p, off_hi, (uint32_t)(value >> 32));
}

/*
 * Reserve a free window, release it and map the object there.  shm_map
 * needs the pages unmapped and outside every VMA, and there is no size
 * query for the object, so the window is the largest object
 * (SHM_MAX_SIZE, 1 MiB) and the mapping lands at its start.
 */
static void *map_object_window(int fd, size_t window)
{
    return blk_map_object(fd, window);
}

static void ack_interrupt(vb_priv_t *p)
{
    const uint32_t pending = reg_read(p, VIRTIO_MMIO_INTERRUPT_STATUS);

    if (pending)
        reg_write(p, VIRTIO_MMIO_INTERRUPT_ACK, pending);
}

/* Reset, negotiate features and set up queue 0 in the DMA ring buffer. */
static int vb_setup(vb_priv_t *p, uint64_t ring_pa, uint8_t *ring)
{
    uint32_t status;
    uint32_t accept_lo = 1u << VIRTIO_BLK_F_RO;
    uint32_t offered_lo = 0;
    uint32_t num_max, num;

    if (reg_read(p, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC)
        return BLKSRV_ERR_NODEV;
    p->version = reg_read(p, VIRTIO_MMIO_VERSION);
    if (reg_read(p, VIRTIO_MMIO_DEVICE_ID) != 2u /* VIRTIO_ID_BLOCK */)
        return BLKSRV_ERR_NODEV;
    if (p->version != 1 && p->version != 2)
        return BLKSRV_ERR_NODEV;

    /* Reset and wait for it to take effect. */
    reg_write(p, VIRTIO_MMIO_STATUS, 0);
    fence_full();
    for (int i = 0; i < 1000 && reg_read(p, VIRTIO_MMIO_STATUS); i++)
        ;

    status = VIRTIO_STATUS_ACKNOWLEDGE;
    reg_write(p, VIRTIO_MMIO_STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    reg_write(p, VIRTIO_MMIO_STATUS, status);
    fence_full();

    if (p->version == 2) {
        reg_write(p, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
        offered_lo = reg_read(p, VIRTIO_MMIO_DEVICE_FEATURES);
        reg_write(p, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        const uint32_t offered_hi = reg_read(p, VIRTIO_MMIO_DEVICE_FEATURES);

        /* A modern transport must offer VIRTIO_F_VERSION_1 (bit 32). */
        if (!(offered_hi & (1u << (VIRTIO_F_VERSION_1 - 32))))
            return BLKSRV_ERR_NODEV;

        reg_write(p, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        reg_write(p, VIRTIO_MMIO_DRIVER_FEATURES, offered_lo & accept_lo);
        reg_write(p, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(p, VIRTIO_MMIO_DRIVER_FEATURES,
                  1u << (VIRTIO_F_VERSION_1 - 32));

        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(p, VIRTIO_MMIO_STATUS, status);
        fence_full();
        if (!(reg_read(p, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK))
            return BLKSRV_ERR_NODEV;
    } else {
        offered_lo = reg_read(p, VIRTIO_MMIO_DEVICE_FEATURES);
        reg_write(p, VIRTIO_MMIO_DRIVER_FEATURES, offered_lo & accept_lo);
        fence_full();
    }
    p->read_only = (offered_lo & accept_lo) != 0;

    reg_write(p, VIRTIO_MMIO_QUEUE_SEL, 0);
    num_max = reg_read(p, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (num_max == 0)
        return BLKSRV_ERR_NODEV;
    num = VB_QUEUE_SIZE;
    if (num > num_max)
        num = num_max;
    while (num & (num - 1))
        num &= num - 1;
    if (num < 2)
        return BLKSRV_ERR_NODEV;
    reg_write(p, VIRTIO_MMIO_QUEUE_NUM, num);
    p->qsize = (uint16_t)num;

    if (p->version == 2) {
        reg_write64(p, VIRTIO_MMIO_QUEUE_DESC_LOW,
                    VIRTIO_MMIO_QUEUE_DESC_HIGH, ring_pa);
        reg_write64(p, VIRTIO_MMIO_QUEUE_DRIVER_LOW,
                    VIRTIO_MMIO_QUEUE_DRIVER_HIGH, ring_pa + 4096);
        reg_write64(p, VIRTIO_MMIO_QUEUE_DEVICE_LOW,
                    VIRTIO_MMIO_QUEUE_DEVICE_HIGH, ring_pa + 8192);
        fence_full();
        reg_write(p, VIRTIO_MMIO_QUEUE_READY, 1);
        fence_full();

        p->desc = (virtq_desc_t *)ring;
        p->avail_flags = (volatile uint16_t *)(ring + 4096);
        p->avail_idx = (volatile uint16_t *)(ring + 4096 + 2);
        p->avail_ring = (volatile uint16_t *)(ring + 4096 + 4);
        p->used_flags = (volatile uint16_t *)(ring + 8192);
        p->used_idx = (volatile uint16_t *)(ring + 8192 + 2);
        p->used_ring = (volatile virtq_used_elem_t *)(ring + 8192 + 4);
        p->hdr = (virtio_blk_hdr_t *)(ring + 12288);
        p->hdr_pa = ring_pa + 12288;
    } else {
        /* QueuePFN is a 32-bit page number. */
        if ((ring_pa >> 12) > 0xFFFFFFFFu)
            return BLKSRV_ERR_INVAL;
        reg_write(p, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(p, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        fence_full();
        reg_write(p, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(ring_pa >> 12));
        fence_full();

        /* One page-aligned region: desc, avail, then used at +4096. */
        p->desc = (virtq_desc_t *)ring;
        p->avail_flags = (volatile uint16_t *)(ring + 1024);
        p->avail_idx = (volatile uint16_t *)(ring + 1024 + 2);
        p->avail_ring = (volatile uint16_t *)(ring + 1024 + 4);
        p->used_flags = (volatile uint16_t *)(ring + 4096);
        p->used_idx = (volatile uint16_t *)(ring + 4096 + 2);
        p->used_ring = (volatile virtq_used_elem_t *)(ring + 4096 + 4);
        p->hdr = (virtio_blk_hdr_t *)(ring + 8192);
        p->hdr_pa = ring_pa + 8192;
    }

    p->status = (volatile uint8_t *)p->hdr + sizeof(*p->hdr);
    p->last_used = 0;

    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(p, VIRTIO_MMIO_STATUS, status);
    fence_full();
    ack_interrupt(p);

    /* Capacity: a stable two-word config read (ConfigGeneration). */
    for (int tries = 0; tries < 4; tries++) {
        const uint32_t gen = reg_read(p, VIRTIO_MMIO_CONFIG_GENERATION);
        const uint32_t lo = reg_read(p, VIRTIO_MMIO_CONFIG);
        const uint32_t hi = reg_read(p, VIRTIO_MMIO_CONFIG + 4);

        if (gen == reg_read(p, VIRTIO_MMIO_CONFIG_GENERATION)) {
            p->capacity = ((uint64_t)hi << 32) | lo;
            break;
        }
    }
    if (p->capacity == 0)
        return BLKSRV_ERR_NODEV;

    return BLKSRV_OK;
}

/* One request chain; @pa is the data buffer's physical address (0 => bounce). */
static int vb_rw(blk_dev_t *d, uint64_t lba, uint32_t count, uint8_t *buf,
                 uintptr_t pa, int write)
{
    vb_priv_t *p = d->priv;
    const int use_bounce = (pa == 0);

    if (use_bounce && (!p->bounce || p->bounce_pa == 0))
        return BLKSRV_ERR_INVAL;

    while (count > 0) {
        const uint32_t chunk = count > VB_MAX_SECTORS ? VB_MAX_SECTORS : count;
        const uint32_t len = chunk * VB_SECTOR_SIZE;
        const uint64_t data_pa = use_bounce ? p->bounce_pa : (uint64_t)pa;

        if (use_bounce && write)
            memcpy(p->bounce, buf, len);

        p->hdr->type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
        p->hdr->reserved = 0;
        p->hdr->sector = lba;
        *p->status = 0xFF;

        p->desc[0].addr = p->hdr_pa;
        p->desc[0].len = sizeof(*p->hdr);
        p->desc[0].flags = VIRTQ_DESC_F_NEXT;
        p->desc[0].next = 1;

        p->desc[1].addr = data_pa;
        p->desc[1].len = len;
        p->desc[1].flags = VIRTQ_DESC_F_NEXT |
                          (write ? 0 : VIRTQ_DESC_F_WRITE);
        p->desc[1].next = 2;

        p->desc[2].addr = p->hdr_pa + sizeof(*p->hdr);
        p->desc[2].len = 1;
        p->desc[2].flags = VIRTQ_DESC_F_WRITE;
        p->desc[2].next = 0;

        const uint16_t idx = *p->avail_idx;

        p->avail_ring[idx % p->qsize] = 0;
        fence_full();
        *p->avail_idx = (uint16_t)(idx + 1);
        fence_full();
        reg_write(p, VIRTIO_MMIO_QUEUE_NOTIFY, 0);

        uint32_t spins;

        for (spins = 0; spins < VB_POLL_LIMIT; spins++) {
            if (*p->used_idx != p->last_used)
                break;
        }
        if (spins == VB_POLL_LIMIT)
            return BLKSRV_ERR_IO;

        fence_full();
        const uint32_t id = p->used_ring[p->last_used % p->qsize].id;

        p->last_used++;
        ack_interrupt(p);

        if (id != 0 || *p->status != 0)
            return BLKSRV_ERR_IO;

        if (use_bounce && !write)
            memcpy(buf, p->bounce, len);

        lba += chunk;
        buf += len;
        if (!use_bounce)
            pa += len;
        count -= chunk;
    }
    return BLKSRV_OK;
}

static int vb_read(blk_dev_t *d, uint64_t lba, uint32_t count, uint8_t *buf,
                   uintptr_t pa)
{
    return vb_rw(d, lba, count, buf, pa, 0);
}

static int vb_write(blk_dev_t *d, uint64_t lba, uint32_t count,
                    const uint8_t *buf, uintptr_t pa)
{
    return vb_rw(d, lba, count, (uint8_t *)buf, pa, 1);
}

int virtio_blk_open(blk_dev_t *dev, const mupix_device_info_t *info)
{
    static const size_t window = 1024u * 1024u;
    uint8_t *ring;
    uint64_t ring_pa;
    uint32_t owner_gen = 0;
    int fd, ring_fd;
    int rc;

    if (info->bus_type != DEVICE_BUS_VIRTIO_MMIO || info->device_id != 2u)
        return BLKSRV_ERR_NODEV;
    fd = device_claim(info->dev_id, info->dev_gen,
                      DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &owner_gen);
    if (fd < 0)
        return BLKSRV_ERR_NODEV;

    void *const regs = (void *)MUPIX_DEVICE_AREA_BASE;

    if (mmio_map(fd, regs) < 0) {
        close(fd);
        return BLKSRV_ERR_NODEV;
    }

    memset(&vb, 0, sizeof(vb));
    vb.regs = (volatile uint32_t *)regs;
    vb.bounce_fd = -1;

    /* Rings + header/status: one contiguous, physically addressable run. */
    ring_fd = dma_create(VB_RING_BYTES);
    if (ring_fd < 0) {
        device_release(fd);
        close(fd);
        return BLKSRV_ERR_IO;
    }
    ring = map_object_window(ring_fd, window);
    if (!ring) {
        close(ring_fd);
        device_release(fd);
        close(fd);
        return BLKSRV_ERR_IO;
    }
    ring_pa = (uint64_t)dma_phys(ring_fd);
    if (ring_pa == 0 || ring_pa == (uint64_t)-1) {
        shm_unmap(ring);
        close(ring_fd);
        device_release(fd);
        close(fd);
        return BLKSRV_ERR_IO;
    }

    /* Optional DMA bounce buffer so plain SHM clients work seamlessly too. */
    vb.bounce_fd = dma_create(VB_MAX_SECTORS * VB_SECTOR_SIZE);
    if (vb.bounce_fd >= 0) {
        vb.bounce = map_object_window(vb.bounce_fd, window);
        const uintptr_t bpa = vb.bounce ? dma_phys(vb.bounce_fd) : (uintptr_t)-1;
        if (bpa != 0 && bpa != (uintptr_t)-1) {
            vb.bounce_pa = (uint64_t)bpa;
        } else {
            if (vb.bounce) {
                shm_unmap(vb.bounce);
                vb.bounce = 0;
            }
            close(vb.bounce_fd);
            vb.bounce_fd = -1;
        }
    }

    rc = vb_setup(&vb, ring_pa, ring);
    if (rc != BLKSRV_OK) {
        if (vb.bounce)
            shm_unmap(vb.bounce);
        if (vb.bounce_fd >= 0)
            close(vb.bounce_fd);
        shm_unmap(ring);
        close(ring_fd);
        device_release(fd);
        close(fd);
        return rc;
    }

    dev->fd = fd;
    dev->name = info->name;
    dev->dev_id = info->dev_id;
    dev->dev_gen = info->dev_gen;
    dev->owner_gen = owner_gen ? owner_gen : 1u;
    dev->flags = vb.read_only ? BLOCK_V2_FLAG_RO : 0u;
    dev->sector_size = VB_SECTOR_SIZE;
    dev->sector_count = vb.capacity;
    dev->read = vb_read;
    dev->write = vb.read_only ? 0 : vb_write;
    dev->flush = 0;
    dev->priv = &vb;
    return BLKSRV_OK;
}
