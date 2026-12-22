// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio_input.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <arch/virtio.h>
#include <kernel/console.h>
#include <kernel/fdt.h>
#include <kernel/device.h>
#include <kernel/input.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-input keyboard/pointer over virtio-mmio (MUPIX 0.7-G).
 *
 * Pre-posts INPUT_BUFS device-writable event buffers to queue 0, drains
 * completed struct virtio_input_event entries on poll, and feeds them directly
 * into the unified kernel input pipeline (input_push_event) so virtio-input
 * and x86 PS/2 produce identical canonical mupix_input_event_t events.
 */

/* Event buffers pre-posted to the device (one descriptor each). */
#define INPUT_BUFS 16u

/* Events per buffer, and the buffer size that follows from it. */
#define INPUT_EVENTS_PER_BUF 8u
#define INPUT_EVENT_BYTES 8u
#define INPUT_BUF_BYTES (INPUT_EVENTS_PER_BUF * INPUT_EVENT_BYTES)

typedef struct virtio_input_dev
{
    virtio_mmio_t vdev;
    bool ready;

    uint64_t bufs_pa;        /* frame backing every event buffer */
    uint8_t *bufs;           /* direct-map alias of bufs_pa */
    uint16_t bufs_count;

    spinlock_t lock;
} virtio_input_dev_t;

static virtio_input_dev_t vinput;

/* ------------------------------------------------------------------ */
/* Event queue                                                         */
/* ------------------------------------------------------------------ */

/* Hand descriptor @head back to the device unchanged. */
static void post_buf(virtio_input_dev_t *dev, uint16_t head)
{
    virtio_queue_add_avail(&dev->vdev.queue, head);
}

/*
 * Drain completed buffers into @staged (caller holds vinput.lock) and re-post
 * descriptors.  Returns number of staged raw events to push outside the lock.
 */
static uint32_t input_drain_locked(virtio_input_dev_t *dev,
                                   virtio_input_event_t *staged,
                                   uint32_t staged_cap)
{
    uint32_t id, len;
    uint32_t budget = dev->bufs_count * 2;
    uint32_t out_n = 0;
    bool posted = false;

    while (budget-- > 0 &&
           virtio_queue_pop_used(&dev->vdev.queue, &id, &len))
    {
        if (id < dev->bufs_count)
        {
            const virtio_input_event_t *events =
                (const virtio_input_event_t *)(dev->bufs + id * INPUT_BUF_BYTES);
            uint32_t count = len / INPUT_EVENT_BYTES;

            if (count > INPUT_EVENTS_PER_BUF)
                count = INPUT_EVENTS_PER_BUF;

            for (uint32_t i = 0; i < count && out_n < staged_cap; i++)
                staged[out_n++] = events[i];

            post_buf(dev, (uint16_t)id);
            posted = true;
        }
    }

    if (posted)
        virtio_mmio_notify_queue(&dev->vdev, 0);
    virtio_mmio_ack_interrupt(&dev->vdev);
    return out_n;
}

static void virtio_input_poll(void)
{
    virtio_input_event_t staged[32];
    uint32_t flags;
    uint32_t n;

    if (!vinput.ready)
        return;

    spin_lock_irqsave(&vinput.lock, &flags);
    n = input_drain_locked(&vinput, staged, 32u);
    spin_unlock_irqrestore(&vinput.lock, flags);

    for (uint32_t i = 0; i < n; i++)
        input_push_event(MUPIX_INPUT_DEV_VIRTIO, staged[i].type,
                         staged[i].code, (int32_t)staged[i].value);
}

/* ------------------------------------------------------------------ */
/* Device discovery and bring-up                                       */
/* ------------------------------------------------------------------ */

/* Find the first virtio-mmio window whose device id is VIRTIO_ID_INPUT. */
static int input_find_mmio(virtio_mmio_t *out)
{
    uint32_t soc, node, len, addr_cells, size_cells;

    fdt_cells(&addr_cells, &size_cells);
    if (fdt_find_path("/soc", &soc) != 0)
        return -1;

    for (int rc = fdt_first_child(soc, &node); rc == 0;
         rc = fdt_next_sibling(node, &node))
    {
        const void *reg;

        if (!fdt_node_compatible(node, "virtio,mmio"))
            continue;
        reg = fdt_get_prop(node, "reg", &len);
        if (!reg || len < (addr_cells + size_cells) * 4)
            continue;

        for (uint32_t i = 0; i + addr_cells + size_cells <= len / 4;
             i += addr_cells + size_cells)
        {
            virtio_mmio_t probe;

            const uint64_t base = fdt_read_cells(reg, i, addr_cells);
            if (virtio_mmio_probe(&probe, base) != VIRTIO_MMIO_OK)
                continue;
            if (probe.device_id != VIRTIO_ID_INPUT)
                continue;
            const device_desc_t desc = {
                .name = "virtio-input",
                .kind = DEVICE_KIND_INPUT,
                .bus_type = DEVICE_BUS_VIRTIO_MMIO,
                .vendor_id = 0x1AF4u,
                .device_id = VIRTIO_ID_INPUT,
                .bus_addr = base,
                .mmio_base = base,
                .mmio_size = fdt_read_cells(reg, i + addr_cells, size_cells),
            };
            if (device_register_kernel(&desc) < 0)
                return -1;
            *out = probe;
            return 0;
        }
    }
    return -1;
}

/*
 * Read VIRTIO_INPUT_CFG_ID_NAME into @name.  The config space is selected
 * with a 32-bit write of {select, subsel} at offset 0; the size byte lives
 * at offset 2 and the string at offset 8.  Non-printable bytes are folded
 * to '?' so a hostile device cannot inject control characters into the
 * boot log.
 */
static void input_read_name(virtio_mmio_t *dev, char *name, size_t cap)
{
    uint32_t size, i;

    virtio_mmio_config_write32(dev, 0,
                               (uint32_t)VIRTIO_INPUT_CFG_ID_NAME |
                                   (0u << 8));
    size = (virtio_mmio_config_read32(dev, 0) >> 16) & 0xffu;
    if (size >= cap)
        size = (uint32_t)cap - 1;

    for (i = 0; i < size; i += 4)
    {
        uint32_t word = virtio_mmio_config_read32(dev, 8 + i);

        for (uint32_t j = 0; j < 4 && i + j < size; j++)
        {
            char c = (char)((word >> (8 * j)) & 0xffu);

            /* The size may include the terminating NUL. */
            if (c == '\0')
            {
                name[i + j] = '\0';
                return;
            }
            name[i + j] = (c >= 32 && c <= 126) ? c : '?';
        }
    }
    name[size] = '\0';
}

static int input_init(virtio_input_dev_t *dev)
{
    char name[128];
    uint32_t i;

    dev->lock = (spinlock_t)SPINLOCK_INIT;

    if (virtio_mmio_init_begin(&dev->vdev, 1u << VIRTIO_INPUT_F_EVENT_QF, 0) !=
        VIRTIO_MMIO_OK)
        return -1;

    input_read_name(&dev->vdev, name, sizeof(name));

    /* Only the event queue is used; the status queue (LEDs) stays off. */
    if (virtio_mmio_setup_queue(&dev->vdev, 0, &dev->vdev.queue) != 0)
        return -1;

    if (virtio_mmio_init_complete(&dev->vdev) != VIRTIO_MMIO_OK)
        return -1;

    dev->bufs_pa = (uint64_t)pmm_alloc();
    if (!dev->bufs_pa)
        return -1;
    dev->bufs = DIRECT_MAP(dev->bufs_pa);
    memset(dev->bufs, 0, 4096);

    dev->bufs_count = INPUT_BUFS;
    if (dev->bufs_count > dev->vdev.queue.size)
        dev->bufs_count = dev->vdev.queue.size;

    for (i = 0; i < dev->bufs_count; i++)
    {
        virtio_desc_t *desc = &dev->vdev.queue.desc[i];

        desc->addr = dev->bufs_pa + (uint64_t)i * INPUT_BUF_BYTES;
        desc->len = INPUT_BUF_BYTES;
        desc->flags = VIRTQ_DESC_F_WRITE;
        desc->next = 0;
        post_buf(dev, (uint16_t)i);
    }
    virtio_mmio_notify_queue(&dev->vdev, 0);

    dev->ready = true;
    console_puts("[OK] input: ");
    console_puts(name[0] ? name : "virtio-input");
    console_puts(" (");
    console_putdec(dev->bufs_count);
    console_puts(" buffers, ");
    console_putdec(dev->vdev.queue.size);
    console_puts("-entry eventq)\n");
    return 0;
}

int virtio_input_init(void)
{
    memset(&vinput, 0, sizeof(vinput));

    if (input_find_mmio(&vinput.vdev) != 0)
    {
        console_puts("[--] input: no virtio input device\n");
        return 0;
    }

    if (input_init(&vinput) != 0)
    {
        vinput.ready = false;
        console_puts("[--] input: virtio input setup failed\n");
        return 0;
    }
    input_register_poll(virtio_input_poll);
    return 1;
}

int virtio_input_getc(void)
{
    if (!vinput.ready)
        return -1;

    const char c = input_console_getc();
    return c ? (int)(unsigned char)c : -1;
}
