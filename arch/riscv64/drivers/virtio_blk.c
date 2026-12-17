// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio.h>

#include <arch/console.h>
#include <kernel/device.h>
#include <kernel/fdt.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/spinlock.h>
#include <kernel/block.h>
#include <kernel/console.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-blk over the virtio-mmio transport.
 *
 * One request is outstanding at a time (single descriptor chain reused for
 * every I/O), serialized by a per-device spinlock.  A request is a
 * 3-descriptor chain:
 *
 *   desc 0: request header {type, reserved, sector}   device-readable
 *   desc 1: data buffer, len = sectors * 512           device-read (IN)
 *                                                     or device-write (OUT)
 *   desc 2: 1-byte status                             device-write
 *
 * The header and status live in a dedicated PMM frame (direct mapped, so
 * virt_to_phys() is exact and the header is 16-byte aligned).  The queue
 * rings are set up by the transport.
 *
 * Requests are split into chunks of at most VIRTIO_BLK_MAX_SECTORS.  The
 * data descriptor length is 32-bit, so the full request would usually fit,
 * but chunking bounds the poll timeout per request and keeps the driver
 * independent of the maximum queue size; 64 sectors = 32 KiB is one
 * comfortable chain.
 *
 * Devices are named vda, vdb, ... following the virtio convention; the
 * i386 ATA driver uses hda/hdb, so both naming schemes can coexist.
 */

#define VIRTIO_BLK_F_RO 5u

#define VIRTIO_BLK_T_IN  0u
#define VIRTIO_BLK_T_OUT 1u

#define VIRTIO_BLK_S_OK     0u
#define VIRTIO_BLK_S_IOERR  1u
#define VIRTIO_BLK_S_UNSUPP 2u

#define VIRTIO_BLK_SECTOR_SIZE 512u
#define VIRTIO_BLK_MAX_SECTORS 64u

/* Bounded polling: a wedged device is an error, never a hang. */
#define VIRTIO_BLK_POLL_LIMIT 10000000u

/* At most one block device per virtio-mmio slot; QEMU virt has 8 slots. */
#define VIRTIO_BLK_MAX 8

typedef struct virtio_blk_req_hdr
{
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_blk_req_hdr_t;

typedef struct virtio_blk_dev
{
    block_device_t block;
    virtio_mmio_t vdev;
    virtio_blk_req_hdr_t *hdr;      /* direct-mapped frame */
    volatile uint8_t *status;       /* hdr + sizeof(hdr) */
    uint64_t hdr_pa;
    uint64_t capacity;
    bool read_only;
    spinlock_t lock;
} virtio_blk_dev_t;

static virtio_blk_dev_t vblk[VIRTIO_BLK_MAX];
static int vblk_count;
static const char *const vblk_names[VIRTIO_BLK_MAX] = {
    "vda", "vdb", "vdc", "vdd", "vde", "vdf", "vdg", "vdh",
};

/*
 * Guest-physical address of a kernel buffer.
 *
 * On Sv39 KERNEL_VIRT_BASE (0xFFFFFFFF80000000) is numerically ABOVE
 * DIRECT_MAP_BASE (0xFFFFFFC000000000), so testing `va >= DIRECT_MAP_BASE`
 * first would classify a kernel-image pointer (e.g. .bss) as direct-mapped
 * and compute a bogus huge physical address.  Classify by interval instead:
 * the kernel image first, then the direct map bounded by DIRECT_MAP_LIMIT
 * (so the direct-map range can never swallow the kernel image).  Both
 * mappings are linear; anything else is returned unchanged.
 */
static uint64_t buffer_phys(const void *buf)
{
    uint64_t va = (uint64_t)(uintptr_t)buf;

    if (va >= KERNEL_VIRT_BASE)
        return kernel_phys_base + (va - KERNEL_VIRT_BASE);
    if (va >= DIRECT_MAP_BASE && va - DIRECT_MAP_BASE < DIRECT_MAP_LIMIT)
        return va - DIRECT_MAP_BASE;
    return va; /* identity-mapped low address (not used by the kernel) */
}

static int virtio_blk_rw(block_device_t *block, uint64_t lba, uint32_t count,
                         void *buf, bool write)
{
    virtio_blk_dev_t *dev = block->driver_data;
    virtio_queue_t *q = &dev->vdev.queue;
    uint8_t *data = buf;
    int rc = 0;

    /* Never invoked from an IRQ handler: keep timer IRQs alive while polling. */
    spin_lock(&dev->lock);

    while (count > 0)
    {
        const uint32_t chunk = count > VIRTIO_BLK_MAX_SECTORS
                                   ? VIRTIO_BLK_MAX_SECTORS
                                   : count;
        const uint32_t len = chunk * VIRTIO_BLK_SECTOR_SIZE;
        uint32_t used_id = 0, used_len = 0;

        dev->hdr->type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
        dev->hdr->reserved = 0;
        dev->hdr->sector = lba;
        *dev->status = 0xff;

        q->desc[0].addr = dev->hdr_pa;
        q->desc[0].len = sizeof(*dev->hdr);
        q->desc[0].flags = VIRTQ_DESC_F_NEXT;
        q->desc[0].next = 1;

        q->desc[1].addr = buffer_phys(data);
        q->desc[1].len = len;
        q->desc[1].flags = VIRTQ_DESC_F_NEXT |
                           (write ? 0 : VIRTQ_DESC_F_WRITE);
        q->desc[1].next = 2;

        q->desc[2].addr = dev->hdr_pa + sizeof(*dev->hdr);
        q->desc[2].len = 1;
        q->desc[2].flags = VIRTQ_DESC_F_WRITE;
        q->desc[2].next = 0;

        virtio_mmio_add_avail(&dev->vdev, 0);
        virtio_mmio_notify(&dev->vdev);

        if (virtio_mmio_wait_used(&dev->vdev, VIRTIO_BLK_POLL_LIMIT,
                                 &used_id, &used_len) < 0)
        {
            rc = -1;
            break;
        }
        (void)used_len;

        if (used_id != 0 || *dev->status != VIRTIO_BLK_S_OK)
        {
            rc = -1;
            break;
        }

        lba += chunk;
        data += len;
        count -= chunk;
    }

    spin_unlock(&dev->lock);
    return rc;
}

static int virtio_blk_read(block_device_t *block, uint64_t lba, uint32_t count,
                           void *buf)
{
    return virtio_blk_rw(block, lba, count, buf, false);
}

static int virtio_blk_write(block_device_t *block, uint64_t lba, uint32_t count,
                            const void *buf)
{
    return virtio_blk_rw(block, lba, count, (void *)buf, true);
}

static uint64_t virtio_blk_capacity(virtio_mmio_t *vdev)
{
    uint64_t capacity = 0;

    /* ConfigGeneration retry: capacity is static, but a torn 64-bit read
     * would still be wrong if the device ever updated the config. */
    for (int tries = 0; tries < 4; tries++)
    {
        uint32_t gen = virtio_mmio_config_generation(vdev);
        uint32_t lo = virtio_mmio_config_read32(vdev, 0);
        uint32_t hi = virtio_mmio_config_read32(vdev, 4);

        if (gen == virtio_mmio_config_generation(vdev))
        {
            capacity = ((uint64_t)hi << 32) | lo;
            break;
        }
    }
    return capacity;
}

static void virtio_blk_print(const virtio_blk_dev_t *dev)
{
    const uint64_t bytes = dev->capacity * VIRTIO_BLK_SECTOR_SIZE;

    console_puts("[OK] virtio-blk: ");
    console_puts(dev->block.name);
    console_puts(" ");
    console_putdec64(bytes / (1024 * 1024));
    console_puts(" MiB (");
    console_putdec64(dev->capacity);
    console_puts(" sectors, ");
    console_putdec64(VIRTIO_BLK_SECTOR_SIZE);
    console_puts(" B");
    if (dev->read_only)
        console_puts(", read-only");
    console_puts(")\n");
}

/* Probe one MMIO window.  Returns 1 if a block device was registered. */
static int virtio_blk_probe(uint64_t phys, uint64_t size, uint32_t irq, int slot)
{
    virtio_blk_dev_t *dev = &vblk[slot];
    virtio_mmio_t *vdev = &dev->vdev;
    int rc;

    rc = virtio_mmio_probe(vdev, phys);
    if (rc == VIRTIO_MMIO_NODEV)
        return 0;
    if (rc != VIRTIO_MMIO_OK)
        return 0;

    if (vdev->device_id != VIRTIO_ID_BLOCK)
    {
        console_puts("[--] virtio: device id ");
        console_putdec64(vdev->device_id);
        console_puts(" at ");
        console_puthex(phys);
        console_puts(" (not block)\n");
        return 0;
    }

    if (virtio_mmio_init(vdev, 1u << VIRTIO_BLK_F_RO, 0) != VIRTIO_MMIO_OK)
        return 0;

    dev->read_only = (vdev->features_lo & (1u << VIRTIO_BLK_F_RO)) != 0;
    dev->capacity = virtio_blk_capacity(vdev);
    if (dev->capacity == 0)
    {
        console_puts("[--] virtio-blk: zero capacity at ");
        console_puthex(phys);
        console_putc('\n');
        return 0;
    }

    /* Header + status frame. */
    dev->hdr_pa = (uint64_t)pmm_alloc();
    if (!dev->hdr_pa)
        return 0;
    memset(DIRECT_MAP(dev->hdr_pa), 0, 4096);
    dev->hdr = (virtio_blk_req_hdr_t *)DIRECT_MAP(dev->hdr_pa);
    dev->status = (volatile uint8_t *)((uint8_t *)DIRECT_MAP(dev->hdr_pa) +
                                      sizeof(*dev->hdr));
    dev->lock = (spinlock_t)SPINLOCK_INIT;

    dev->block.name = vblk_names[slot];
    dev->block.sector_size = VIRTIO_BLK_SECTOR_SIZE;
    dev->block.sector_count = dev->capacity;
    dev->block.read = virtio_blk_read;
    dev->block.write = dev->read_only ? NULL : virtio_blk_write;
    dev->block.driver_data = dev;
    dev->block.next = NULL;

    if (block_register(&dev->block) != BLOCK_OK)
        return 0;

    /*
     * Publish the virtio-mmio window as a device capability
     * (/devices/vda).  A ring-3 driver gets the same 4 KiB register page
     * mapped by mmio_map() and reads the magic value itself.
     */
    {
        device_desc_t desc = {
            .name = dev->block.name,
            .kind = DEVICE_KIND_BLOCK,
            .mmio_base = (phys_addr_t)phys,
            .mmio_size = (size_t)size,
            .irq = irq,
        };

        (void)device_register(&desc);
    }

    virtio_blk_print(dev);
    return 1;
}

int virtio_blk_init(void)
{
    uint32_t soc, node, addr_cells, size_cells;
    int found = 0;

    fdt_cells(&addr_cells, &size_cells);
    if (fdt_find_path("/soc", &soc) != 0)
    {
        console_puts("[--] virtio: no /soc node\n");
        return 0;
    }

    for (int rc = fdt_first_child(soc, &node); rc == 0;
         rc = fdt_next_sibling(node, &node))
    {
        const void *reg;
        uint32_t reg_len, intr_len;
        uint32_t irq = 0;
        const void *intr;

        if (!fdt_node_compatible(node, "virtio,mmio"))
            continue;
        reg = fdt_get_prop(node, "reg", &reg_len);
        if (!reg || reg_len < (addr_cells + size_cells) * 4)
            continue;

        /* The DTB names one interrupt per virtio-mmio slot; the driver is
         * polled, so it is only recorded in the device object. */
        intr = fdt_get_prop(node, "interrupts", &intr_len);
        if (intr && intr_len >= 4)
            irq = fdt_read_bits32(intr, 0);

        /* One MMIO window per node; reg may carry several entries. */
        for (uint32_t i = 0; i + addr_cells + size_cells <= reg_len / 4;
             i += addr_cells + size_cells)
        {
            uint64_t base = fdt_read_cells(reg, i, addr_cells);
            uint64_t size = fdt_read_cells(reg, i + addr_cells, size_cells);

            if (vblk_count >= VIRTIO_BLK_MAX)
                break;
            if (virtio_blk_probe(base, size, irq, vblk_count) == 1)
            {
                vblk_count++;
                found++;
            }
        }
    }

    if (found == 0)
        console_puts("[--] virtio: no block device\n");

    return found;
}
