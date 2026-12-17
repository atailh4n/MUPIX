// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/virtio_pci.h>

#include <arch/memlayout.h>
#include <arch/pci.h>
#include <arch/spinlock.h>
#include <arch/virtio_pci.h>
#include <kernel/console.h>
#include <kernel/pmm.h>

#include <stddef.h>
#include <string.h>

/*
 * Modern virtio-pci transport (see kernel/virtio_pci.h), shared by every
 * architecture.
 *
 * The device registers live in PCI BARs.  The architecture's pci_init()
 * has assigned the BARs; this file parses the vendor-specific capability
 * list and asks the architecture hooks (arch/virtio_pci.h) to make the
 * referenced BARs CPU-accessible:
 *
 *   riscv64  MMIO BARs are mapped into the direct map with
 *            paging_map_mmio(); there is no port I/O.
 *   i386     MMIO BARs are mapped uncached into the device MMIO window
 *            with mmio_map(); I/O BARs are used as port numbers with
 *            inb/outb.
 *
 * Everything above that (capability parsing, feature negotiation, queue
 * setup, notification, ISR acknowledge, device config reads) is identical
 * on both architectures and lives here.
 *
 * Ordering follows the virtio spec: virtio_fence() separates normal memory
 * (the virtqueue rings) from the device at every publish/observe point,
 * and register accesses are volatile.
 *
 * Polling only: the PCI interrupt line is recorded on the device state but
 * no architecture wires PCI interrupts in this bring-up.  The ISR byte is
 * read and acknowledged after each completion regardless.
 */

/* One frame per ring: 64 descriptors is plenty for the control queue and
 * keeps every ring inside a single 4 KiB frame. */
#define VIRTIO_PCI_QUEUE_SIZE 64

/* Bounded reset read-back: a wedged device must not hang the boot. */
#define VIRTIO_PCI_STATUS_POLL 1000

/* One parsed vendor-specific capability. */
typedef struct virtio_pci_cap
{
    uint8_t  present;
    uint8_t  bar;
    uint32_t offset;     /* inside the BAR */
    uint32_t length;
    uint32_t multiplier; /* NOTIFY_CFG only */
} virtio_pci_cap_t;

/* ------------------------------------------------------------------ */
/* Region access (arch/virtio_pci.h decides how a BAR is reached)       */
/* ------------------------------------------------------------------ */

static uint8_t region_read8(const virtio_pci_region_t *r, uint32_t off)
{
    if (r->is_io)
        return virtio_pci_arch_in8((uint16_t)(r->base + off));
    return *(volatile uint8_t *)(r->base + off);
}

static uint16_t region_read16(const virtio_pci_region_t *r, uint32_t off)
{
    if (r->is_io)
        return virtio_pci_arch_in16((uint16_t)(r->base + off));
    return *(volatile uint16_t *)(r->base + off);
}

static uint32_t region_read32(const virtio_pci_region_t *r, uint32_t off)
{
    if (r->is_io)
        return virtio_pci_arch_in32((uint16_t)(r->base + off));
    return *(volatile uint32_t *)(r->base + off);
}

static void region_write8(const virtio_pci_region_t *r, uint32_t off,
                          uint8_t value)
{
    if (r->is_io)
        virtio_pci_arch_out8((uint16_t)(r->base + off), value);
    else
        *(volatile uint8_t *)(r->base + off) = value;
}

static void region_write16(const virtio_pci_region_t *r, uint32_t off,
                           uint16_t value)
{
    if (r->is_io)
        virtio_pci_arch_out16((uint16_t)(r->base + off), value);
    else
        *(volatile uint16_t *)(r->base + off) = value;
}

static void region_write32(const virtio_pci_region_t *r, uint32_t off,
                           uint32_t value)
{
    if (r->is_io)
        virtio_pci_arch_out32((uint16_t)(r->base + off), value);
    else
        *(volatile uint32_t *)(r->base + off) = value;
}

/* ------------------------------------------------------------------ */
/* PCI config space                                                    */
/* ------------------------------------------------------------------ */

static uint8_t pci_cfg_read8(const virtio_pci_dev_t *dev, uint16_t off)
{
    return pci_config_read8(dev->pci.bus, dev->pci.slot, dev->pci.func, off);
}

static uint16_t pci_cfg_read16(const virtio_pci_dev_t *dev, uint16_t off)
{
    return pci_config_read16(dev->pci.bus, dev->pci.slot, dev->pci.func, off);
}

/*
 * Walk the capability list and collect the virtio capabilities by
 * cfg_type.  The list is a singly linked list of 8-bit offsets into the
 * 4 KiB config space; the walk is bounded and every pointer is validated
 * before it is dereferenced (a broken device must not send us in circles
 * or outside config space).
 */
static int parse_caps(virtio_pci_dev_t *dev,
                      virtio_pci_cap_t caps[VIRTIO_PCI_CAP_COUNT])
{
    uint16_t status = pci_cfg_read16(dev, PCI_STATUS);
    uint8_t ptr;

    memset(caps, 0, sizeof(virtio_pci_cap_t) * VIRTIO_PCI_CAP_COUNT);

    if (!(status & VIRTIO_PCI_STATUS_CAP_LIST))
        return -1;

    ptr = pci_cfg_read8(dev, VIRTIO_PCI_CAP_PTR);
    for (uint32_t guard = 0; guard < 64 && ptr != 0; guard++)
    {
        /* Capability pointers are 4-byte aligned and live in the
         * standard header area of config space. */
        if (ptr < 0x40 || (ptr & 0x3u) != 0)
            return -1;

        const uint8_t id = pci_cfg_read8(dev, ptr);
        if (id == 0xff)
            break;

        if (id == VIRTIO_PCI_CAP_VENDOR)
        {
            const uint8_t cfg_type = pci_cfg_read8(dev, (uint16_t)ptr + 3);
            const uint8_t bar = pci_cfg_read8(dev, (uint16_t)ptr + 4);
            const uint32_t offset =
                pci_config_read32(dev->pci.bus, dev->pci.slot, dev->pci.func,
                                  (uint16_t)ptr + 8);
            const uint32_t length =
                pci_config_read32(dev->pci.bus, dev->pci.slot, dev->pci.func,
                                  (uint16_t)ptr + 12);

            if (cfg_type < VIRTIO_PCI_CAP_COUNT)
            {
                virtio_pci_cap_t *cap = &caps[cfg_type];

                cap->present = 1;
                cap->bar = bar;
                cap->offset = offset;
                cap->length = length;
                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG)
                    cap->multiplier =
                        pci_config_read32(dev->pci.bus, dev->pci.slot,
                                          dev->pci.func,
                                          (uint16_t)ptr + 16);
            }
        }

        ptr = pci_cfg_read8(dev, (uint16_t)ptr + 1);
    }

    return 0;
}

/* Is the capability's [offset, offset+length) inside an assigned BAR?
 * Overflow-safe: the subtraction form cannot wrap. */
static bool cap_region_ok(const virtio_pci_dev_t *dev,
                          const virtio_pci_cap_t *cap)
{
    const pci_bar_t *bar;

    if (!cap->present || cap->bar >= 6)
        return false;

    bar = &dev->pci.bar[cap->bar];
    if (bar->size == 0 || bar->base == 0)
        return false;
    if (cap->length == 0)
        return false;
    if (cap->offset > bar->size || cap->length > bar->size - cap->offset)
        return false;

    return true;
}

/*
 * Decode a PCI device id into a virtio device id.  Modern devices use
 * 0x1040 + id; transitional (legacy-compatible) devices use the legacy
 * numbering 0x1000 + (id - 1) (0x1000 net, 0x1001 block, 0x1002 balloon,
 * ...).  The capability list, not the id, decides whether the modern
 * transport is usable.
 */
static int virtio_id_of(uint16_t pci_device_id)
{
    if (pci_device_id >= VIRTIO_PCI_MODERN_ID_BASE &&
        pci_device_id < VIRTIO_PCI_MODERN_ID_BASE + 0x40)
        return (int)(pci_device_id - VIRTIO_PCI_MODERN_ID_BASE);
    if (pci_device_id >= VIRTIO_PCI_TRANSITIONAL_ID_BASE &&
        pci_device_id < VIRTIO_PCI_TRANSITIONAL_ID_BASE + 0x40)
        return (int)(pci_device_id - VIRTIO_PCI_TRANSITIONAL_ID_BASE) + 1;
    return -1;
}

int virtio_pci_probe(uint16_t virtio_id, virtio_pci_dev_t *out)
{
    const pci_device_t *found = NULL;
    virtio_pci_cap_t caps[VIRTIO_PCI_CAP_COUNT];
    virtio_pci_region_t bar_region[6];
    bool bar_used[6] = { false };

    if (!out)
        return VIRTIO_PCI_ERR;

    for (const pci_device_t *dev = pci_first(); dev; dev = pci_next(dev))
    {
        if (dev->vendor != VIRTIO_PCI_VENDOR_ID)
            continue;
        if (virtio_id_of(dev->device) == (int)virtio_id)
        {
            found = dev;
            break;
        }
    }
    if (!found)
        return VIRTIO_PCI_NODEV;

    memset(out, 0, sizeof(*out));
    out->pci = *found;
    out->device_id = virtio_id;
    out->irq_line = pci_cfg_read8(out, VIRTIO_PCI_INTERRUPT_LINE);

    if (parse_caps(out, caps) != 0)
        return VIRTIO_PCI_ERR;

    /* Common, notify and ISR are mandatory for a modern device; the
     * device-specific region is optional (virtio-gpu has none we use). */
    for (uint32_t type = VIRTIO_PCI_CAP_COMMON_CFG;
         type <= VIRTIO_PCI_CAP_DEVICE_CFG; type++)
    {
        if (type == VIRTIO_PCI_CAP_DEVICE_CFG && !caps[type].present)
            continue;
        if (!cap_region_ok(out, &caps[type]))
            return VIRTIO_PCI_ERR;
        bar_used[caps[type].bar] = true;
    }

    /* Map each distinct BAR exactly once: mapping the same window twice
     * is an error on both architectures, and several capabilities share
     * one BAR.  The architecture hook also says whether the BAR is
     * reached through memory or port I/O. */
    memset(bar_region, 0, sizeof(bar_region));
    for (uint32_t i = 0; i < 6; i++)
    {
        if (!bar_used[i])
            continue;
        if (virtio_pci_arch_map_bar(out->pci.bar[i].base,
                                    out->pci.bar[i].size,
                                    out->pci.bar[i].is_io,
                                    &bar_region[i]) != 0)
            return VIRTIO_PCI_ERR;
    }

    out->common = bar_region[caps[VIRTIO_PCI_CAP_COMMON_CFG].bar];
    out->common.base += caps[VIRTIO_PCI_CAP_COMMON_CFG].offset;

    /* Remember the physical BAR behind the common region: device_register()
     * publishes it as the device's MMIO window for a ring-3 driver. */
    {
        const pci_bar_t *common_bar =
            &out->pci.bar[caps[VIRTIO_PCI_CAP_COMMON_CFG].bar];

        if (!common_bar->is_io)
        {
            out->mmio_phys = common_bar->base;
            out->mmio_size = common_bar->size;
        }
    }

    out->notify = bar_region[caps[VIRTIO_PCI_CAP_NOTIFY_CFG].bar];
    out->notify.base += caps[VIRTIO_PCI_CAP_NOTIFY_CFG].offset;

    out->isr = bar_region[caps[VIRTIO_PCI_CAP_ISR_CFG].bar];
    out->isr.base += caps[VIRTIO_PCI_CAP_ISR_CFG].offset;

    if (caps[VIRTIO_PCI_CAP_DEVICE_CFG].present)
    {
        out->device_cfg = bar_region[caps[VIRTIO_PCI_CAP_DEVICE_CFG].bar];
        out->device_cfg.base += caps[VIRTIO_PCI_CAP_DEVICE_CFG].offset;
    }

    out->notify_multiplier = caps[VIRTIO_PCI_CAP_NOTIFY_CFG].multiplier;

    return VIRTIO_PCI_OK;
}

/* ------------------------------------------------------------------ */
/* Common configuration registers                                      */
/* ------------------------------------------------------------------ */

static uint8_t common_read8(const virtio_pci_dev_t *dev, uint32_t off)
{
    return region_read8(&dev->common, off);
}

static uint16_t common_read16(const virtio_pci_dev_t *dev, uint32_t off)
{
    return region_read16(&dev->common, off);
}

static uint32_t common_read32(const virtio_pci_dev_t *dev, uint32_t off)
{
    return region_read32(&dev->common, off);
}

static void common_write8(const virtio_pci_dev_t *dev, uint32_t off,
                          uint8_t value)
{
    region_write8(&dev->common, off, value);
}

static void common_write16(const virtio_pci_dev_t *dev, uint32_t off,
                           uint16_t value)
{
    region_write16(&dev->common, off, value);
}

static void common_write32(const virtio_pci_dev_t *dev, uint32_t off,
                           uint32_t value)
{
    region_write32(&dev->common, off, value);
}

static void common_write64(const virtio_pci_dev_t *dev, uint32_t off,
                           uint64_t value)
{
    common_write32(dev, off, (uint32_t)value);
    common_write32(dev, off + 4, (uint32_t)(value >> 32));
}

/* Read and clear the ISR status byte (the read is the acknowledge). */
static void ack_interrupt(const virtio_pci_dev_t *dev)
{
    if (dev->isr.base)
        (void)region_read8(&dev->isr, 0);
}

/* Point the driver's queue state at three already-allocated rings. */
static void queue_bind(virtio_queue_t *q, uint16_t size, uint64_t desc_pa,
                       uint64_t avail_pa, uint64_t used_pa)
{
    q->size = size;
    q->desc_pa = desc_pa;
    q->avail_pa = avail_pa;
    q->used_pa = used_pa;
    q->desc = (virtio_desc_t *)phys_to_virt(desc_pa);
    q->avail_flags = (volatile uint16_t *)phys_to_virt(avail_pa);
    q->avail_idx = (volatile uint16_t *)((uint8_t *)phys_to_virt(avail_pa) + 2);
    q->avail_ring = (volatile uint16_t *)((uint8_t *)phys_to_virt(avail_pa) + 4);
    q->used_flags = (volatile uint16_t *)phys_to_virt(used_pa);
    q->used_idx = (volatile uint16_t *)((uint8_t *)phys_to_virt(used_pa) + 2);
    q->used_ring =
        (volatile virtio_used_elem_t *)((uint8_t *)phys_to_virt(used_pa) + 4);
    q->last_used = 0;
}

/*
 * Set up one split virtqueue: pick a bounded power-of-two size, allocate
 * one frame per ring (4 KiB frames are 16-byte aligned, which satisfies the
 * descriptor table, available ring and used ring alignments at once) and
 * program the guest-physical addresses into the common config.
 */
static int queue_setup(virtio_pci_dev_t *dev, uint16_t index,
                       virtio_queue_t *q)
{
    uint32_t num_max, num;
    uint64_t desc_pa, avail_pa, used_pa;

    common_write16(dev, VIRTIO_PCI_COMMON_QUEUE_SELECT, index);
    num_max = common_read16(dev, VIRTIO_PCI_COMMON_QUEUE_SIZE);
    if (num_max == 0)
        return -1;

    num = VIRTIO_PCI_QUEUE_SIZE;
    if (num > num_max)
        num = num_max;
    /* queue_size must be a power of two: keep the largest one below num. */
    while (num & (num - 1))
        num &= num - 1;
    if (num < 2)
        return -1;
    common_write16(dev, VIRTIO_PCI_COMMON_QUEUE_SIZE, (uint16_t)num);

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

    memset(phys_to_virt(desc_pa), 0, 4096);
    memset(phys_to_virt(avail_pa), 0, 4096);
    memset(phys_to_virt(used_pa), 0, 4096);
    queue_bind(q, (uint16_t)num, desc_pa, avail_pa, used_pa);
    q->index = index;

    common_write64(dev, VIRTIO_PCI_COMMON_QUEUE_DESC, q->desc_pa);
    common_write64(dev, VIRTIO_PCI_COMMON_QUEUE_DRIVER, q->avail_pa);
    common_write64(dev, VIRTIO_PCI_COMMON_QUEUE_DEVICE, q->used_pa);

    /* Publish the ring addresses before the device may use them. */
    virtio_fence();
    common_write16(dev, VIRTIO_PCI_COMMON_QUEUE_ENABLE, 1);
    virtio_fence();

    q->notify_off =
        common_read16(dev, VIRTIO_PCI_COMMON_QUEUE_NOTIFY_OFF);
    if (index == 0)
        dev->queue_notify_off = q->notify_off;
    return 0;
}

/* Reset, then ACKNOWLEDGE + DRIVER.  Returns the status to build on. */
static uint32_t handshake_start(virtio_pci_dev_t *dev)
{
    uint32_t status;
    int i;

    common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS, 0);
    virtio_fence();
    for (i = 0;
         i < VIRTIO_PCI_STATUS_POLL &&
         common_read8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS);
         i++)
        cpu_relax();
    if (common_read8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS))
        return 0;

    status = VIRTIO_STATUS_ACKNOWLEDGE;
    common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS, (uint8_t)status);
    virtio_fence();
    status |= VIRTIO_STATUS_DRIVER;
    common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS, (uint8_t)status);
    virtio_fence();
    return status;
}

int virtio_pci_init_begin(virtio_pci_dev_t *dev, uint32_t accept_lo,
                          uint32_t accept_hi)
{
    uint32_t dev_lo, dev_hi, status;

    if (!dev || !dev->common.base || !dev->notify.base)
        return VIRTIO_PCI_ERR;

    status = handshake_start(dev);
    if (status == 0)
    {
        common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS,
                      VIRTIO_STATUS_FAILED);
        console_puts("[--] virtio-pci: device did not reset\n");
        return VIRTIO_PCI_ERR;
    }

    dev->num_queues = common_read16(dev, VIRTIO_PCI_COMMON_NUM_QUEUES);

    /* Both feature words: the device selects which one the data register
     * exposes. */
    common_write32(dev, VIRTIO_PCI_COMMON_DEVICE_FEATURE_SELECT, 0);
    dev_lo = common_read32(dev, VIRTIO_PCI_COMMON_DEVICE_FEATURE);
    common_write32(dev, VIRTIO_PCI_COMMON_DEVICE_FEATURE_SELECT, 1);
    dev_hi = common_read32(dev, VIRTIO_PCI_COMMON_DEVICE_FEATURE);

    /* A modern device must offer VIRTIO_F_VERSION_1 (bit 32). */
    if (!(dev_hi & (1u << (VIRTIO_F_VERSION_1 - 32))))
    {
        common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS,
                      (uint8_t)(status | VIRTIO_STATUS_FAILED));
        console_puts("[--] virtio-pci: device does not offer VIRTIO_F_VERSION_1\n");
        return VIRTIO_PCI_ERR;
    }

    dev->features_lo = dev_lo & accept_lo;
    dev->features_hi = (dev_hi & accept_hi) |
                       (1u << (VIRTIO_F_VERSION_1 - 32));

    common_write32(dev, VIRTIO_PCI_COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(dev, VIRTIO_PCI_COMMON_DRIVER_FEATURE, dev->features_lo);
    common_write32(dev, VIRTIO_PCI_COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(dev, VIRTIO_PCI_COMMON_DRIVER_FEATURE, dev->features_hi);
    virtio_fence();

    status |= VIRTIO_STATUS_FEATURES_OK;
    common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS, (uint8_t)status);
    virtio_fence();

    /* The device clears FEATURES_OK when it rejects the driver's set. */
    if (!(common_read8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS) &
          VIRTIO_STATUS_FEATURES_OK))
    {
        common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS,
                      (uint8_t)(status | VIRTIO_STATUS_FAILED));
        console_puts("[--] virtio-pci: device rejected the negotiated features\n");
        return VIRTIO_PCI_ERR;
    }

    return VIRTIO_PCI_OK;
}

int virtio_pci_setup_queue(virtio_pci_dev_t *dev, uint16_t index,
                           virtio_queue_t *q)
{
    if (!dev || !q)
        return VIRTIO_PCI_ERR;
    if (queue_setup(dev, index, q) != 0)
    {
        common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS,
                      (uint8_t)(common_read8(dev,
                                            VIRTIO_PCI_COMMON_DEVICE_STATUS) |
                                VIRTIO_STATUS_FAILED));
        console_puts("[--] virtio-pci: queue setup failed\n");
        return VIRTIO_PCI_ERR;
    }
    return VIRTIO_PCI_OK;
}

int virtio_pci_init_complete(virtio_pci_dev_t *dev)
{
    uint8_t status;

    if (!dev)
        return VIRTIO_PCI_ERR;
    status = common_read8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS);
    common_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS,
                  (uint8_t)(status | VIRTIO_STATUS_DRIVER_OK));
    virtio_fence();
    ack_interrupt(dev);
    return VIRTIO_PCI_OK;
}

int virtio_pci_init(virtio_pci_dev_t *dev, uint32_t accept_lo,
                    uint32_t accept_hi)
{
    if (virtio_pci_init_begin(dev, accept_lo, accept_hi) != VIRTIO_PCI_OK)
        return VIRTIO_PCI_ERR;
    if (virtio_pci_setup_queue(dev, 0, &dev->queue) != VIRTIO_PCI_OK)
        return VIRTIO_PCI_ERR;
    return virtio_pci_init_complete(dev);
}

void virtio_pci_add_avail(virtio_pci_dev_t *dev, uint16_t head)
{
    virtio_queue_add_avail(&dev->queue, head);
}

void virtio_pci_notify_queue(virtio_pci_dev_t *dev, virtio_queue_t *q)
{
    region_write32(&dev->notify,
                   (uint32_t)q->notify_off * dev->notify_multiplier,
                   q->index);
    virtio_fence();
}

void virtio_pci_notify(virtio_pci_dev_t *dev)
{
    virtio_pci_notify_queue(dev, &dev->queue);
}

void virtio_pci_ack_interrupt(virtio_pci_dev_t *dev)
{
    ack_interrupt(dev);
}

uint8_t virtio_pci_config_read8(virtio_pci_dev_t *dev, uint32_t off)
{
    if (!dev || !dev->device_cfg.base)
        return 0;
    return region_read8(&dev->device_cfg, off);
}

uint16_t virtio_pci_config_read16(virtio_pci_dev_t *dev, uint32_t off)
{
    if (!dev || !dev->device_cfg.base)
        return 0;
    return region_read16(&dev->device_cfg, off);
}

uint32_t virtio_pci_config_read32(virtio_pci_dev_t *dev, uint32_t off)
{
    if (!dev || !dev->device_cfg.base)
        return 0;
    return region_read32(&dev->device_cfg, off);
}

int virtio_pci_wait_used(virtio_pci_dev_t *dev, uint32_t poll_limit,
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
