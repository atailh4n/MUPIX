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
#include <kernel/keymap.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-input keyboard over virtio-mmio.
 *
 * The event queue (queue 0) is a normal split virtqueue where every buffer
 * is device-writable: the driver pre-posts INPUT_BUFS single-descriptor
 * buffers, the device fills them with one or more struct
 * virtio_input_event, and the used ring names the buffer and the byte
 * count.  The driver translates each event to console bytes, pushes them
 * into a byte ring, and re-posts the same descriptor.
 *
 * Polling only: the PLIC is not wired for input interrupts, so the console
 * read path (which already yields while idle) drives the drain.  Every
 * loop is bounded by the number of posted buffers, so a wedged device can
 * never hang the kernel.
 *
 * The byte ring is what makes arrow keys work: one key press produces
 * ESC [ A/B/C/D, and the shell's line editor reads those bytes one at a
 * time from the same blocking read.
 */

/* Event buffers pre-posted to the device (one descriptor each). */
#define INPUT_BUFS 16u

/* Events per buffer, and the buffer size that follows from it. */
#define INPUT_EVENTS_PER_BUF 8u
#define INPUT_EVENT_BYTES 8u
#define INPUT_BUF_BYTES (INPUT_EVENTS_PER_BUF * INPUT_EVENT_BYTES)

/* Translated-byte ring: a burst of typed keys plus their escape
 * sequences fits comfortably. */
#define INPUT_RING 64u

typedef struct virtio_input_dev
{
    virtio_mmio_t vdev;
    bool ready;

    uint64_t bufs_pa;        /* frame backing every event buffer */
    uint8_t *bufs;           /* direct-map alias of bufs_pa */
    uint16_t bufs_count;

    uint8_t ring[INPUT_RING];
    uint16_t ring_head;
    uint16_t ring_tail;

    spinlock_t lock;
} virtio_input_dev_t;

static virtio_input_dev_t vinput;

/* ------------------------------------------------------------------ */
/* Byte ring (caller holds vinput.lock)                                 */
/* ------------------------------------------------------------------ */

static uint16_t ring_used(const virtio_input_dev_t *dev)
{
    return (uint16_t)((dev->ring_head + INPUT_RING - dev->ring_tail) %
                      INPUT_RING);
}

static uint16_t ring_free(const virtio_input_dev_t *dev)
{
    /* One slot stays empty to tell full from empty. */
    return (uint16_t)(INPUT_RING - 1 - ring_used(dev));
}

/* Push @len bytes, or nothing at all: a partially stored escape sequence
 * would confuse the line editor more than a dropped key. */
static void ring_push(virtio_input_dev_t *dev, const uint8_t *bytes,
                      uint16_t len)
{
    if (ring_free(dev) < len)
        return;
    for (uint16_t i = 0; i < len; i++)
    {
        dev->ring[dev->ring_head] = bytes[i];
        dev->ring_head = (uint16_t)((dev->ring_head + 1) % INPUT_RING);
    }
}

static int ring_pop(virtio_input_dev_t *dev)
{
    int c;

    if (dev->ring_head == dev->ring_tail)
        return -1;
    c = dev->ring[dev->ring_tail];
    dev->ring_tail = (uint16_t)((dev->ring_tail + 1) % INPUT_RING);
    return c;
}

/* ------------------------------------------------------------------ */
/* Event queue                                                         */
/* ------------------------------------------------------------------ */

/* Hand descriptor @head back to the device unchanged. */
static void post_buf(virtio_input_dev_t *dev, uint16_t head)
{
    virtio_queue_add_avail(&dev->vdev.queue, head);
}

/*
 * Drain completed buffers, translate their events and re-post them.
 * Bounded: each iteration consumes one used entry, and re-posting can at
 * worst double the work the device had queued.
 */
static void input_drain(virtio_input_dev_t *dev)
{
    uint32_t id, len;
    uint32_t budget = dev->bufs_count * 2;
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

            for (uint32_t i = 0; i < count; i++)
            {
                uint8_t bytes[INPUT_KEY_MAX];
                int n = input_event_to_bytes(events[i].type, events[i].code,
                                             events[i].value, bytes);

                if (n > 0)
                    ring_push(dev, bytes, (uint16_t)n);
            }

            post_buf(dev, (uint16_t)id);
            posted = true;
        }
    }

    if (posted)
        virtio_mmio_notify_queue(&dev->vdev, 0);
    virtio_mmio_ack_interrupt(&dev->vdev);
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

            if (virtio_mmio_probe(&probe, fdt_read_cells(reg, i, addr_cells)) !=
                VIRTIO_MMIO_OK)
                continue;
            if (probe.device_id != VIRTIO_ID_INPUT)
                continue;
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
    return 1;
}

int virtio_input_getc(void)
{
    uint32_t flags;
    int c;

    if (!vinput.ready)
        return -1;

    spin_lock_irqsave(&vinput.lock, &flags);
    input_drain(&vinput);
    c = ring_pop(&vinput);
    spin_unlock_irqrestore(&vinput.lock, flags);

    return c;
}
