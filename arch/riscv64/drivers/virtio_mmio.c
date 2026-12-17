// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/spinlock.h>
#include <kernel/pmm.h>

#include <stddef.h>
#include <string.h>

/*
 * virtio-mmio transport, polled.  Both the modern (version 2) and legacy
 * (version 1) register layouts are implemented; QEMU's virt machine
 * reports version 1 for virtio-blk-device by default and version 2 with
 * virtio-mmio.force-legacy=false.
 *
 * MMIO accesses are volatile 32-bit loads/stores.  Ordering between normal
 * memory (the virtqueue rings) and the device is provided explicitly by
 * RISC-V fences: `fence rw, rw` is the conservative full fence used at the
 * points the virtio spec requires a memory barrier (before publishing the
 * available index, before QueueNotify, after observing used->idx).  The
 * MMIO window itself is mapped as normal cacheable memory by paging_init;
 * see paging_map_mmio() for why that is correct on rv64gc/QEMU.
 */

/* Bounded queue: QueueNumMax can be 1024; 64 descriptors are plenty for a
 * single outstanding block request and keep the rings in one frame each. */
#define VIRTIO_QUEUE_SIZE 64

/* Bounded status read-back after reset / FEATURES_OK. */
#define VIRTIO_STATUS_POLL 1000

static inline void fence_full(void)
{
    asm volatile("fence rw, rw" ::: "memory");
}

static inline uint32_t mmio_read(virtio_mmio_t *dev, uint32_t off)
{
    return *(volatile uint32_t *)(uintptr_t)(dev->base + off);
}

static inline void mmio_write(virtio_mmio_t *dev, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(uintptr_t)(dev->base + off) = val;
}

static void mmio_write64(virtio_mmio_t *dev, uint32_t off_lo, uint32_t off_hi,
                         uint64_t value)
{
    mmio_write(dev, off_lo, (uint32_t)value);
    mmio_write(dev, off_hi, (uint32_t)(value >> 32));
}

static void ack_interrupt(virtio_mmio_t *dev)
{
    uint32_t pending = mmio_read(dev, VIRTIO_MMIO_INTERRUPT_STATUS);

    if (pending)
        mmio_write(dev, VIRTIO_MMIO_INTERRUPT_ACK, pending);
}

int virtio_mmio_probe(virtio_mmio_t *dev, uint64_t phys)
{
    if (!dev)
        return VIRTIO_MMIO_ERR;

    memset(dev, 0, sizeof(*dev));
    dev->phys = phys;
    dev->base = (uint64_t)DIRECT_MAP(phys);

    if (mmio_read(dev, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC)
        return VIRTIO_MMIO_NODEV;

    dev->version = mmio_read(dev, VIRTIO_MMIO_VERSION);
    dev->device_id = mmio_read(dev, VIRTIO_MMIO_DEVICE_ID);
    dev->vendor_id = mmio_read(dev, VIRTIO_MMIO_VENDOR_ID);

    /* QEMU leaves the magic/version registers valid on an empty slot but
     * reports device id 0. */
    if (dev->device_id == 0)
        return VIRTIO_MMIO_NODEV;

    return VIRTIO_MMIO_OK;
}

/* Pick a bounded power-of-two queue size and program QueueNum for @index. */
static int setup_queue_num(virtio_mmio_t *dev, uint16_t index, uint32_t *num_out)
{
    uint32_t num_max, num;

    mmio_write(dev, VIRTIO_MMIO_QUEUE_SEL, index);
    num_max = mmio_read(dev, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (num_max == 0)
        return -1;

    num = VIRTIO_QUEUE_SIZE;
    if (num > num_max)
        num = num_max;
    /* QueueNum must be a power of two. */
    while (num & (num - 1))
        num &= num - 1;
    if (num < 2)
        return -1;

    mmio_write(dev, VIRTIO_MMIO_QUEUE_NUM, num);
    *num_out = num;
    return 0;
}

/* Point the driver's queue state at three already-allocated rings. */
static void queue_bind(virtio_queue_t *q, uint16_t size, uint64_t desc_pa,
                       uint64_t avail_pa, uint64_t used_pa)
{
    q->size = size;
    q->desc_pa = desc_pa;
    q->avail_pa = avail_pa;
    q->used_pa = used_pa;
    q->desc = (virtio_desc_t *)DIRECT_MAP(desc_pa);
    q->avail_flags = (volatile uint16_t *)DIRECT_MAP(avail_pa);
    q->avail_idx = (volatile uint16_t *)((uint8_t *)DIRECT_MAP(avail_pa) + 2);
    q->avail_ring = (volatile uint16_t *)((uint8_t *)DIRECT_MAP(avail_pa) + 4);
    q->used_flags = (volatile uint16_t *)DIRECT_MAP(used_pa);
    q->used_idx = (volatile uint16_t *)((uint8_t *)DIRECT_MAP(used_pa) + 2);
    q->used_ring = (volatile virtio_used_elem_t *)((uint8_t *)DIRECT_MAP(used_pa) + 4);
    q->last_used = 0;
}

/* Modern queue @index: three separately addressed rings + QueueReady. */
static int setup_queue_modern(virtio_mmio_t *dev, uint16_t index,
                              virtio_queue_t *q)
{
    uint64_t desc_pa, avail_pa, used_pa;
    uint32_t num;

    if (setup_queue_num(dev, index, &num) != 0)
        return -1;

    /*
     * One PMM frame per ring: a 4 KiB frame is 16-byte aligned (descriptor
     * table), 2-byte aligned (available ring) and 4-byte aligned (used
     * ring) at once, and the direct map makes the frames trivially
     * reachable and their physical addresses exact via virt_to_phys().
     */
    desc_pa = (uint64_t)pmm_alloc();
    avail_pa = (uint64_t)pmm_alloc();
    used_pa = (uint64_t)pmm_alloc();
    if (!desc_pa || !avail_pa || !used_pa)
    {
        if (desc_pa)
            pmm_free((phys_addr_t)desc_pa);
        if (avail_pa)
            pmm_free((phys_addr_t)avail_pa);
        if (used_pa)
            pmm_free((phys_addr_t)used_pa);
        return -1;
    }

    memset(DIRECT_MAP(desc_pa), 0, 4096);
    memset(DIRECT_MAP(avail_pa), 0, 4096);
    memset(DIRECT_MAP(used_pa), 0, 4096);
    queue_bind(q, (uint16_t)num, desc_pa, avail_pa, used_pa);
    q->index = index;

    mmio_write64(dev, VIRTIO_MMIO_QUEUE_DESC_LOW, VIRTIO_MMIO_QUEUE_DESC_HIGH,
                 q->desc_pa);
    mmio_write64(dev, VIRTIO_MMIO_QUEUE_DRIVER_LOW,
                 VIRTIO_MMIO_QUEUE_DRIVER_HIGH, q->avail_pa);
    mmio_write64(dev, VIRTIO_MMIO_QUEUE_DEVICE_LOW,
                 VIRTIO_MMIO_QUEUE_DEVICE_HIGH, q->used_pa);

    /* Publish the ring addresses before the device may use them. */
    fence_full();
    mmio_write(dev, VIRTIO_MMIO_QUEUE_READY, 1);
    fence_full();
    return 0;
}

/*
 * Legacy queue @index: all three rings in one contiguous, page-aligned
 * region addressed by QueuePFN (physical address / GuestPageSize).  With
 * QueueAlign = 4096 and 64 descriptors:
 *   [0]     descriptor table  (64 * 16 = 1024 B)
 *   [1024]  available ring    (4 + 2 * 64 = 132 B)
 *   [4096]  used ring         (4 + 8 * 64 = 516 B)
 * so two contiguous PMM frames are enough and the used ring is page
 * aligned as QueueAlign requires.  Each queue gets its own region.
 */
static int setup_queue_legacy(virtio_mmio_t *dev, uint16_t index,
                              virtio_queue_t *q)
{
    uint64_t base;
    uint32_t num;

    if (setup_queue_num(dev, index, &num) != 0)
        return -1;

    mmio_write(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
    mmio_write(dev, VIRTIO_MMIO_QUEUE_ALIGN, 4096);

    if (!pmm_alloc_contiguous(2, &base))
        return -1;
    memset(DIRECT_MAP(base), 0, 2 * 4096);

    queue_bind(q, (uint16_t)num, base, base + num * 16, base + 4096);
    q->index = index;

    fence_full();
    mmio_write(dev, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(base >> 12));
    fence_full();
    return 0;
}

/* Reset, then ACKNOWLEDGE + DRIVER.  Returns the status to build on. */
static uint32_t handshake_start(virtio_mmio_t *dev)
{
    uint32_t status;
    int i;

    mmio_write(dev, VIRTIO_MMIO_STATUS, 0);
    fence_full();
    for (i = 0; i < VIRTIO_STATUS_POLL && mmio_read(dev, VIRTIO_MMIO_STATUS);
         i++)
        cpu_relax();

    status = VIRTIO_STATUS_ACKNOWLEDGE;
    mmio_write(dev, VIRTIO_MMIO_STATUS, status);
    fence_full();
    status |= VIRTIO_STATUS_DRIVER;
    mmio_write(dev, VIRTIO_MMIO_STATUS, status);
    fence_full();
    return status;
}

static int begin_modern(virtio_mmio_t *dev, uint32_t accept_lo,
                        uint32_t accept_hi)
{
    uint32_t dev_lo, dev_hi, status = handshake_start(dev);

    /* Read both feature words. */
    mmio_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    dev_lo = mmio_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_write(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    dev_hi = mmio_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);

    /* A modern transport must offer VIRTIO_F_VERSION_1. */
    if (!(dev_hi & (1u << (VIRTIO_F_VERSION_1 - 32))))
    {
        console_puts("[--] virtio: device does not offer VIRTIO_F_VERSION_1\n");
        mmio_write(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
        return VIRTIO_MMIO_ERR;
    }

    dev->features_lo = dev_lo & accept_lo;
    dev->features_hi = (dev_hi & accept_hi) |
                       (1u << (VIRTIO_F_VERSION_1 - 32));

    mmio_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    mmio_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, dev->features_lo);
    mmio_write(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    mmio_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, dev->features_hi);

    status |= VIRTIO_STATUS_FEATURES_OK;
    mmio_write(dev, VIRTIO_MMIO_STATUS, status);
    fence_full();

    /* The device clears FEATURES_OK if it rejects the driver's set. */
    if (!(mmio_read(dev, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK))
    {
        console_puts("[--] virtio: device rejected the negotiated features\n");
        mmio_write(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
        return VIRTIO_MMIO_ERR;
    }

    return VIRTIO_MMIO_OK;
}

static int begin_legacy(virtio_mmio_t *dev, uint32_t accept_lo)
{
    uint32_t host_features;

    (void)handshake_start(dev);

    /* Legacy has one 32-bit feature word and no FEATURES_OK step. */
    host_features = mmio_read(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    dev->features_lo = host_features & accept_lo;
    dev->features_hi = 0;
    mmio_write(dev, VIRTIO_MMIO_DRIVER_FEATURES, dev->features_lo);
    fence_full();
    return VIRTIO_MMIO_OK;
}

int virtio_mmio_init_begin(virtio_mmio_t *dev, uint32_t accept_lo,
                          uint32_t accept_hi)
{
    if (!dev)
        return VIRTIO_MMIO_ERR;
    if (dev->version == 2)
        return begin_modern(dev, accept_lo, accept_hi);
    if (dev->version == 1)
        return begin_legacy(dev, accept_lo);

    console_puts("[--] virtio: unsupported mmio version ");
    console_putdec64(dev->version);
    console_puts(" at ");
    console_puthex(dev->phys);
    console_putc('\n');
    return VIRTIO_MMIO_ERR;
}

int virtio_mmio_setup_queue(virtio_mmio_t *dev, uint16_t index,
                            virtio_queue_t *q)
{
    int rc;

    if (!dev || !q)
        return -1;

    if (dev->version == 2)
        rc = setup_queue_modern(dev, index, q);
    else if (dev->version == 1)
        rc = setup_queue_legacy(dev, index, q);
    else
        rc = -1;

    if (rc != 0)
    {
        console_puts("[--] virtio: queue ");
        console_putdec64(index);
        console_puts(" setup failed\n");
        mmio_write(dev, VIRTIO_MMIO_STATUS,
                   mmio_read(dev, VIRTIO_MMIO_STATUS) | VIRTIO_STATUS_FAILED);
    }
    return rc;
}

int virtio_mmio_init_complete(virtio_mmio_t *dev)
{
    uint32_t status;

    if (!dev)
        return VIRTIO_MMIO_ERR;

    status = mmio_read(dev, VIRTIO_MMIO_STATUS);
    mmio_write(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    fence_full();
    ack_interrupt(dev);
    return VIRTIO_MMIO_OK;
}

int virtio_mmio_init(virtio_mmio_t *dev, uint32_t accept_lo,
                     uint32_t accept_hi)
{
    if (virtio_mmio_init_begin(dev, accept_lo, accept_hi) != VIRTIO_MMIO_OK)
        return VIRTIO_MMIO_ERR;
    if (virtio_mmio_setup_queue(dev, 0, &dev->queue) != 0)
        return VIRTIO_MMIO_ERR;
    return virtio_mmio_init_complete(dev);
}

void virtio_mmio_add_avail(virtio_mmio_t *dev, uint16_t head)
{
    virtio_queue_add_avail(&dev->queue, head);
}

void virtio_mmio_notify_queue(virtio_mmio_t *dev, uint16_t index)
{
    mmio_write(dev, VIRTIO_MMIO_QUEUE_NOTIFY, index);
}

void virtio_mmio_notify(virtio_mmio_t *dev)
{
    virtio_mmio_notify_queue(dev, 0);
}

void virtio_mmio_ack_interrupt(virtio_mmio_t *dev)
{
    ack_interrupt(dev);
}

int virtio_mmio_wait_used(virtio_mmio_t *dev, uint32_t poll_limit,
                         uint32_t *id_out, uint32_t *len_out)
{
    for (uint32_t i = 0; i < poll_limit; i++)
    {
        if (virtio_queue_pop_used(&dev->queue, id_out, len_out))
        {
            ack_interrupt(dev);
            return 0;
        }
        cpu_relax();
    }

    return -1;
}

uint32_t virtio_mmio_config_read32(virtio_mmio_t *dev, uint32_t off)
{
    return mmio_read(dev, VIRTIO_MMIO_CONFIG + off);
}

void virtio_mmio_config_write32(virtio_mmio_t *dev, uint32_t off, uint32_t value)
{
    mmio_write(dev, VIRTIO_MMIO_CONFIG + off, value);
}

uint32_t virtio_mmio_config_generation(virtio_mmio_t *dev)
{
    return mmio_read(dev, VIRTIO_MMIO_CONFIG_GENERATION);
}
