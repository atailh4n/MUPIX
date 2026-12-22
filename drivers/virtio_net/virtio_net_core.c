// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/virtio_net/virtio_net_core.c - Standalone VirtIO-Net driver core
 * built exclusively on the MUPIX Driver SDK (MUPIX 0.9-D).
 *
 * Implements VirtIO-MMIO (v1 & v2), VirtIO-PCI modern MMIO (capability walk
 * via scoped SYS_DEVICE_PCI_READ), and VirtIO-PCI transitional legacy PIO
 * with strict DMA quiesce/quarantine ordering and zero 64-bit divisions.
 */
#include "virtio_net_core.h"

#include <errno.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* VirtIO common status, feature & ring constants                      */
/* ------------------------------------------------------------------ */

#define VIRTIO_STATUS_ACKNOWLEDGE        1u
#define VIRTIO_STATUS_DRIVER             2u
#define VIRTIO_STATUS_DRIVER_OK          4u
#define VIRTIO_STATUS_FEATURES_OK        8u
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 64u
#define VIRTIO_STATUS_FAILED             128u

#define VIRTIO_ID_NET                    1u
#define VIRTIO_F_VERSION_1               32u
#define VIRTIO_NET_F_MAC                 5u
#define VIRTIO_NET_F_STATUS              16u
#define VIRTIO_NET_S_LINK_UP             1u

#define VIRTQ_DESC_F_NEXT                1u
#define VIRTQ_DESC_F_WRITE               2u

#define VNET_PAGE_SIZE                   4096u
#define VNET_PREFERRED_QSIZE             32u
#define VNET_MAX_LEGACY_QSIZE            1024u
#ifndef VNET_RESET_POLL_LIMIT
#define VNET_RESET_POLL_LIMIT            1000u
#endif
#ifndef VNET_TX_POLL_LIMIT
#define VNET_TX_POLL_LIMIT               10000000u
#endif
#ifndef VNET_TX_FAST_SPINS
#define VNET_TX_FAST_SPINS               64u
#endif
#ifndef VNET_IRQ_SLICE_MS
#define VNET_IRQ_SLICE_MS                2u
#endif
#ifndef VNET_MAX_IRQ_WAITS
#define VNET_MAX_IRQ_WAITS               2500u
#endif
#ifndef VNET_IRQ_MAX_MISSES
#define VNET_IRQ_MAX_MISSES              8u
#endif

/* VirtIO-MMIO register offsets (VirtIO 1.2 spec 4.2.2). */
#define VMMIO_MAGIC_VALUE                0x000u
#define VMMIO_VERSION                    0x004u
#define VMMIO_DEVICE_ID                  0x008u
#define VMMIO_VENDOR_ID                  0x00Cu
#define VMMIO_DEVICE_FEATURES            0x010u
#define VMMIO_DEVICE_FEATURES_SEL        0x014u
#define VMMIO_DRIVER_FEATURES            0x020u
#define VMMIO_DRIVER_FEATURES_SEL        0x024u
#define VMMIO_GUEST_PAGE_SIZE            0x028u
#define VMMIO_QUEUE_SEL                  0x030u
#define VMMIO_QUEUE_NUM_MAX              0x034u
#define VMMIO_QUEUE_NUM                  0x038u
#define VMMIO_QUEUE_ALIGN                0x03Cu
#define VMMIO_QUEUE_PFN                  0x040u
#define VMMIO_QUEUE_READY                0x044u
#define VMMIO_QUEUE_NOTIFY               0x050u
#define VMMIO_INTERRUPT_STATUS           0x060u
#define VMMIO_INTERRUPT_ACK              0x064u
#define VMMIO_STATUS                     0x070u
#define VMMIO_QUEUE_DESC_LOW             0x080u
#define VMMIO_QUEUE_DESC_HIGH            0x084u
#define VMMIO_QUEUE_DRIVER_LOW           0x090u
#define VMMIO_QUEUE_DRIVER_HIGH          0x094u
#define VMMIO_QUEUE_DEVICE_LOW           0x0A0u
#define VMMIO_QUEUE_DEVICE_HIGH          0x0A4u
#define VMMIO_CONFIG                     0x100u

#define VMMIO_MAGIC                      0x74726976u /* "virt" */

/* VirtIO-PCI legacy/transitional BAR0 I/O port offsets (VirtIO 1.0 4.1.4.8). */
#define VPCI_LEG_DEVICE_FEATURES         0x00u
#define VPCI_LEG_GUEST_FEATURES          0x04u
#define VPCI_LEG_QUEUE_PFN               0x08u
#define VPCI_LEG_QUEUE_SIZE              0x0Cu
#define VPCI_LEG_QUEUE_SEL               0x0Eu
#define VPCI_LEG_QUEUE_NOTIFY            0x10u
#define VPCI_LEG_STATUS                  0x12u
#define VPCI_LEG_ISR                     0x13u
#define VPCI_LEG_CONFIG                  0x14u /* non-MSIX device config */

/* PCI config space offsets & VirtIO vendor cap types (VirtIO 1.2 4.1.4). */
#define PCI_CFG_STATUS                   0x06u
#define PCI_CFG_CAP_PTR                  0x34u
#define PCI_STATUS_CAP_LIST              0x0010u
#define PCI_CAP_ID_VENDOR                0x09u

#define VIRTIO_PCI_CAP_COMMON_CFG        1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG        2u
#define VIRTIO_PCI_CAP_ISR_CFG           3u
#define VIRTIO_PCI_CAP_DEVICE_CFG        4u

/* VirtIO-PCI modern common configuration register offsets. */
#define VPCI_COMMON_DEV_FEAT_SEL         0x00u
#define VPCI_COMMON_DEV_FEAT             0x04u
#define VPCI_COMMON_DRV_FEAT_SEL         0x08u
#define VPCI_COMMON_DRV_FEAT             0x0Cu
#define VPCI_COMMON_NUM_QUEUES           0x12u
#define VPCI_COMMON_STATUS               0x14u
#define VPCI_COMMON_CFG_GEN              0x15u
#define VPCI_COMMON_Q_SELECT             0x16u
#define VPCI_COMMON_Q_SIZE               0x18u
#define VPCI_COMMON_Q_ENABLE             0x1Cu
#define VPCI_COMMON_Q_NOTIFY_OFF         0x1Eu
#define VPCI_COMMON_Q_DESC_LO            0x20u
#define VPCI_COMMON_Q_DESC_HI            0x24u
#define VPCI_COMMON_Q_DRV_LO             0x28u
#define VPCI_COMMON_Q_DRV_HI             0x2Cu
#define VPCI_COMMON_Q_DEV_LO             0x30u
#define VPCI_COMMON_Q_DEV_HI             0x34u
#define VPCI_COMMON_MIN_LEN              0x38u

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static inline void vnet_fence(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static size_t align_up_page(size_t n)
{
    return (n + (VNET_PAGE_SIZE - 1u)) & ~(size_t)(VNET_PAGE_SIZE - 1u);
}

static int is_pow2_u32(uint32_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

static uint32_t floor_pow2_u32(uint32_t v)
{
    while (v & (v - 1u))
        v &= v - 1u;
    return v;
}

static void init_dma_empty(mupix_drv_dma_buf_t *b)
{
    b->fd = -1;
    b->virt = 0;
    b->phys = 0;
    b->size = 0;
}

const char *vnet_transport_name(vnet_transport_t t)
{
    switch (t)
    {
    case VNET_TRANSPORT_MMIO:
        return "virtio-mmio";
    case VNET_TRANSPORT_PCI_LEGACY:
        return "virtio-pci-pio";
    case VNET_TRANSPORT_PCI_MODERN:
        return "virtio-pci-mmio";
    default:
        return "none";
    }
}

static size_t legacy_vring_bytes(uint16_t qsize)
{
    const size_t avail_off = (size_t)qsize * sizeof(vnet_virtq_desc_t);
    const size_t used_off = align_up_page(avail_off + 6u + (size_t)qsize * 2u);
    return align_up_page(used_off + 6u +
                         (size_t)qsize * sizeof(vnet_virtq_used_elem_t));
}

static void bind_legacy_vring(vnet_queue_t *q, uint8_t *ring, uint16_t qsize)
{
    const size_t avail_off = (size_t)qsize * sizeof(vnet_virtq_desc_t);
    const size_t used_off = align_up_page(avail_off + 6u + (size_t)qsize * 2u);

    q->qsize = qsize;
    q->last_used = 0;
    q->desc = (vnet_virtq_desc_t *)ring;
    q->avail_flags = (volatile uint16_t *)(ring + avail_off);
    q->avail_idx = (volatile uint16_t *)(ring + avail_off + 2u);
    q->avail_ring = (volatile uint16_t *)(ring + avail_off + 4u);
    q->used_flags = (volatile uint16_t *)(ring + used_off);
    q->used_idx = (volatile uint16_t *)(ring + used_off + 2u);
    q->used_ring = (volatile vnet_virtq_used_elem_t *)(ring + used_off + 4u);
}

static void bind_modern_vring(vnet_queue_t *q, uint8_t *ring, uint16_t qsize)
{
    q->qsize = qsize;
    q->last_used = 0;
    q->desc = (vnet_virtq_desc_t *)ring;
    q->avail_flags = (volatile uint16_t *)(ring + VNET_PAGE_SIZE);
    q->avail_idx = (volatile uint16_t *)(ring + VNET_PAGE_SIZE + 2u);
    q->avail_ring = (volatile uint16_t *)(ring + VNET_PAGE_SIZE + 4u);
    q->used_flags = (volatile uint16_t *)(ring + 2u * VNET_PAGE_SIZE);
    q->used_idx = (volatile uint16_t *)(ring + 2u * VNET_PAGE_SIZE + 2u);
    q->used_ring =
        (volatile vnet_virtq_used_elem_t *)(ring + 2u * VNET_PAGE_SIZE + 4u);
}

static void queue_add_avail(vnet_queue_t *q, uint16_t head)
{
    const uint16_t idx = *q->avail_idx;
    q->avail_ring[idx & (uint16_t)(q->qsize - 1u)] = head;
    vnet_fence();
    *q->avail_idx = (uint16_t)(idx + 1u);
    vnet_fence();
}

static int queue_pop_used(vnet_queue_t *q, uint32_t *id_out, uint32_t *len_out)
{
    if (*q->used_idx == q->last_used)
        return 0;
    vnet_fence();
    const uint16_t slot = q->last_used & (uint16_t)(q->qsize - 1u);
    *id_out = q->used_ring[slot].id;
    *len_out = q->used_ring[slot].len;
    q->last_used++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Transport status, reset, notify & IRQ ack                           */
/* ------------------------------------------------------------------ */

static int transport_read_status(vnet_dev_t *dev, uint8_t *out)
{
    if (!dev || !dev->sdk || !out)
        return -EINVAL;

    if (dev->transport == VNET_TRANSPORT_MMIO)
    {
        uint32_t v = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_STATUS, &v) < 0)
            return -EIO;
        *out = (uint8_t)(v & 0xFFu);
        return 0;
    }
    if (dev->transport == VNET_TRANSPORT_PCI_LEGACY)
    {
        if (mupix_drv_pio_in8(dev->sdk, VPCI_LEG_STATUS, out) < 0)
            return -EIO;
        return 0;
    }
    if (dev->transport == VNET_TRANSPORT_PCI_MODERN)
    {
        if (mupix_drv_mmio_read8(dev->sdk,
                                 (size_t)dev->pci_caps.common_off +
                                     VPCI_COMMON_STATUS,
                                 out) < 0)
            return -EIO;
        return 0;
    }
    return -ENODEV;
}

static int transport_write_status(vnet_dev_t *dev, uint8_t val)
{
    if (!dev || !dev->sdk)
        return -EINVAL;

    if (dev->transport == VNET_TRANSPORT_MMIO)
        return mupix_drv_mmio_write32(dev->sdk, VMMIO_STATUS, val) < 0 ? -EIO : 0;
    if (dev->transport == VNET_TRANSPORT_PCI_LEGACY)
        return mupix_drv_pio_out8(dev->sdk, VPCI_LEG_STATUS, val) < 0 ? -EIO : 0;
    if (dev->transport == VNET_TRANSPORT_PCI_MODERN)
        return mupix_drv_mmio_write8(dev->sdk,
                                     (size_t)dev->pci_caps.common_off +
                                         VPCI_COMMON_STATUS,
                                     val) < 0
                   ? -EIO
                   : 0;
    return -ENODEV;
}

static int transport_reset(vnet_dev_t *dev)
{
    if (transport_write_status(dev, 0u) < 0)
        return -EIO;
    vnet_fence();

    uint8_t st = 1u;
    for (uint32_t i = 0; i < VNET_RESET_POLL_LIMIT; i++)
    {
        if (transport_read_status(dev, &st) < 0)
            return -EIO;
        if (st == 0u)
            return 0;
    }
    return -EIO;
}

static int transport_notify(vnet_dev_t *dev, const vnet_queue_t *q)
{
    if (dev->transport == VNET_TRANSPORT_MMIO)
        return mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_NOTIFY, q->index) < 0
                   ? -EIO
                   : 0;
    if (dev->transport == VNET_TRANSPORT_PCI_LEGACY)
        return mupix_drv_pio_out16(dev->sdk, VPCI_LEG_QUEUE_NOTIFY, q->index) < 0
                   ? -EIO
                   : 0;
    if (dev->transport == VNET_TRANSPORT_PCI_MODERN)
        return mupix_drv_mmio_write16(dev->sdk, q->notify_mmio_off, q->index) < 0
                   ? -EIO
                   : 0;
    return -ENODEV;
}

static void transport_ack_irq(vnet_dev_t *dev)
{
    if (dev->transport == VNET_TRANSPORT_MMIO)
    {
        uint32_t isr = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_INTERRUPT_STATUS, &isr) == 0 &&
            isr != 0)
            (void)mupix_drv_mmio_write32(dev->sdk, VMMIO_INTERRUPT_ACK, isr);
    }
    else if (dev->transport == VNET_TRANSPORT_PCI_LEGACY)
    {
        uint8_t isr = 0;
        (void)mupix_drv_pio_in8(dev->sdk, VPCI_LEG_ISR, &isr);
    }
    else if (dev->transport == VNET_TRANSPORT_PCI_MODERN)
    {
        uint8_t isr = 0;
        (void)mupix_drv_mmio_read8(dev->sdk, (size_t)dev->pci_caps.isr_off, &isr);
    }
}

/*
 * True when a failed IRQ wait means interrupts will never work again for this
 * device (revoked capability or unsupported transport).  The kernel returns a
 * raw negative errno while libc/host wrappers return -1 and set errno.
 */
static int vnet_irq_unavailable(int wrc)
{
    if (wrc == -ENODEV || wrc == -ENOSYS || wrc == -EOPNOTSUPP)
        return 1;
    if (wrc == -1 && (errno == ENODEV || errno == ENOSYS ||
                      errno == EOPNOTSUPP))
        return 1;
    return 0;
}

/* Clear the device interrupt cause, then unmask kernel IRQ delivery. */
static void vnet_irq_ack(vnet_dev_t *dev)
{
    transport_ack_irq(dev);
    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);
}

/*
 * Wait one bounded IRQ slice.  Returns 1 when an interrupt was consumed, 0 on
 * timeout or once IRQ assistance has been permanently disabled for polling.
 */
static int vnet_irq_wait(vnet_dev_t *dev)
{
    if (!dev->use_irq || dev->sdk->info.irq == 0)
        return 0;

    uint32_t count = 0;
    const int wrc = mupix_drv_irq_wait(dev->sdk, VNET_IRQ_SLICE_MS, &count);

    if (wrc == 0)
    {
        dev->irq_misses = 0;
        dev->irq_events++;
        vnet_irq_ack(dev);
        return 1;
    }
    if (vnet_irq_unavailable(wrc))
    {
        dev->use_irq = 0;
        return 0;
    }
    if (++dev->irq_misses >= VNET_IRQ_MAX_MISSES)
        dev->use_irq = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scoped PCI modern capability discovery (SYS_DEVICE_PCI_READ)        */
/* ------------------------------------------------------------------ */

static int cap_fits_mmio(uint32_t off, uint32_t len, uint32_t min_len,
                         uint64_t mmio_size)
{
    if (len < min_len || mmio_size == 0)
        return 0;
    if ((uint64_t)off > mmio_size || (uint64_t)len > mmio_size - (uint64_t)off)
        return 0;
    return 1;
}

static int parse_pci_modern_caps(const mupix_drv_ctx_t *sdk,
                                 vnet_pci_caps_t *out)
{
    typedef struct raw_cap
    {
        uint8_t  present;
        uint8_t  bar;
        uint32_t off;
        uint32_t len;
        uint32_t mult;
    } raw_cap_t;

    raw_cap_t caps[5];
    uint16_t pci_status = 0;
    uint8_t ptr = 0;

    if (!sdk || !out || sdk->info.bus_type != DEVICE_BUS_PCI ||
        sdk->info.mmio_size == 0)
        return -ENODEV;

    memset(caps, 0, sizeof(caps));

    if (mupix_drv_pci_read16(sdk, PCI_CFG_STATUS, &pci_status) < 0)
        return -ENODEV;
    if (!(pci_status & PCI_STATUS_CAP_LIST))
        return -ENODEV;
    if (mupix_drv_pci_read8(sdk, PCI_CFG_CAP_PTR, &ptr) < 0)
        return -ENODEV;

    ptr = (uint8_t)(ptr & ~0x3u);
    for (uint32_t guard = 0; guard < 64u && ptr != 0; guard++)
    {
        uint8_t id = 0, next = 0;
        if (ptr < 0x40u || (ptr & 0x3u) != 0)
            return -EINVAL;
        if (mupix_drv_pci_read8(sdk, ptr, &id) < 0 ||
            mupix_drv_pci_read8(sdk, (uint32_t)ptr + 1u, &next) < 0)
            return -EIO;
        if (id == 0xFFu)
            break;

        if (id == PCI_CAP_ID_VENDOR && (uint32_t)ptr + 16u <= 256u)
        {
            uint8_t cap_len = 0, cfg_type = 0, bar = 0;
            uint32_t off = 0, len = 0;
            if (mupix_drv_pci_read8(sdk, (uint32_t)ptr + 2u, &cap_len) == 0 &&
                mupix_drv_pci_read8(sdk, (uint32_t)ptr + 3u, &cfg_type) == 0 &&
                mupix_drv_pci_read8(sdk, (uint32_t)ptr + 4u, &bar) == 0 &&
                cap_len >= 16u && bar < 6u &&
                cfg_type >= VIRTIO_PCI_CAP_COMMON_CFG &&
                cfg_type <= VIRTIO_PCI_CAP_DEVICE_CFG &&
                !caps[cfg_type].present &&
                mupix_drv_pci_read32(sdk, (uint32_t)ptr + 8u, &off) == 0 &&
                mupix_drv_pci_read32(sdk, (uint32_t)ptr + 12u, &len) == 0)
            {
                uint32_t mult = 0;
                int mult_ok = 1;
                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG)
                {
                    if (cap_len < 20u || (uint32_t)ptr + 20u > 256u ||
                        mupix_drv_pci_read32(sdk, (uint32_t)ptr + 16u, &mult) < 0)
                        mult_ok = 0;
                }
                if (mult_ok)
                {
                    caps[cfg_type].present = 1;
                    caps[cfg_type].bar = bar;
                    caps[cfg_type].off = off;
                    caps[cfg_type].len = len;
                    caps[cfg_type].mult = mult;
                }
            }
        }
        ptr = (uint8_t)(next & ~0x3u);
    }

    if (!caps[VIRTIO_PCI_CAP_COMMON_CFG].present ||
        !caps[VIRTIO_PCI_CAP_NOTIFY_CFG].present ||
        !caps[VIRTIO_PCI_CAP_ISR_CFG].present ||
        !caps[VIRTIO_PCI_CAP_DEVICE_CFG].present)
        return -ENODEV;

    const uint8_t bar = caps[VIRTIO_PCI_CAP_COMMON_CFG].bar;
    if (caps[VIRTIO_PCI_CAP_NOTIFY_CFG].bar != bar ||
        caps[VIRTIO_PCI_CAP_ISR_CFG].bar != bar ||
        caps[VIRTIO_PCI_CAP_DEVICE_CFG].bar != bar)
        return -ENODEV;

    const uint64_t msz = sdk->info.mmio_size;
    if (!cap_fits_mmio(caps[VIRTIO_PCI_CAP_COMMON_CFG].off,
                       caps[VIRTIO_PCI_CAP_COMMON_CFG].len,
                       VPCI_COMMON_MIN_LEN, msz) ||
        !cap_fits_mmio(caps[VIRTIO_PCI_CAP_NOTIFY_CFG].off,
                       caps[VIRTIO_PCI_CAP_NOTIFY_CFG].len, 2u, msz) ||
        !cap_fits_mmio(caps[VIRTIO_PCI_CAP_ISR_CFG].off,
                       caps[VIRTIO_PCI_CAP_ISR_CFG].len, 1u, msz) ||
        !cap_fits_mmio(caps[VIRTIO_PCI_CAP_DEVICE_CFG].off,
                       caps[VIRTIO_PCI_CAP_DEVICE_CFG].len, 6u, msz))
        return -ERANGE;

    /* Common and notify regions require 32-bit/16-bit alignment. */
    if ((caps[VIRTIO_PCI_CAP_COMMON_CFG].off & 3u) != 0 ||
        (caps[VIRTIO_PCI_CAP_NOTIFY_CFG].off & 1u) != 0)
        return -EINVAL;

    memset(out, 0, sizeof(*out));
    out->bar = bar;
    out->common_off = caps[VIRTIO_PCI_CAP_COMMON_CFG].off;
    out->common_len = caps[VIRTIO_PCI_CAP_COMMON_CFG].len;
    out->notify_off = caps[VIRTIO_PCI_CAP_NOTIFY_CFG].off;
    out->notify_len = caps[VIRTIO_PCI_CAP_NOTIFY_CFG].len;
    out->notify_mult = caps[VIRTIO_PCI_CAP_NOTIFY_CFG].mult;
    out->isr_off = caps[VIRTIO_PCI_CAP_ISR_CFG].off;
    out->isr_len = caps[VIRTIO_PCI_CAP_ISR_CFG].len;
    out->devcfg_off = caps[VIRTIO_PCI_CAP_DEVICE_CFG].off;
    out->devcfg_len = caps[VIRTIO_PCI_CAP_DEVICE_CFG].len;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Queue & buffer allocation                                           */
/* ------------------------------------------------------------------ */

static int alloc_packet_buffers(vnet_dev_t *dev)
{
    dev->rx_count = dev->rxq.qsize < VNET_RX_BUFS ? dev->rxq.qsize : VNET_RX_BUFS;
    dev->tx_count = dev->txq.qsize < VNET_TX_BUFS ? dev->txq.qsize : VNET_TX_BUFS;
    if (dev->rx_count < 2u || dev->tx_count < 1u)
        return -EINVAL;

    if (mupix_drv_dma_alloc(dev->sdk, (size_t)dev->rx_count * VNET_BUF_SIZE,
                            &dev->rx_buf_dma) < 0)
        return -ENOMEM;
    if (mupix_drv_dma_alloc(dev->sdk, (size_t)dev->tx_count * VNET_BUF_SIZE,
                            &dev->tx_buf_dma) < 0)
        return -ENOMEM;

    memset(dev->rx_buf_dma.virt, 0, dev->rx_buf_dma.size);
    memset(dev->tx_buf_dma.virt, 0, dev->tx_buf_dma.size);
    return 0;
}

static int post_all_rx_buffers(vnet_dev_t *dev)
{
    for (uint16_t i = 0; i < dev->rx_count; i++)
    {
        dev->rxq.desc[i].addr =
            dev->rx_buf_dma.phys + (uint64_t)i * VNET_BUF_SIZE;
        dev->rxq.desc[i].len = VNET_BUF_SIZE;
        dev->rxq.desc[i].flags = VIRTQ_DESC_F_WRITE;
        dev->rxq.desc[i].next = 0;
    }
    for (uint16_t i = 0; i < dev->rx_count; i++)
        queue_add_avail(&dev->rxq, i);
    return transport_notify(dev, &dev->rxq);
}

static void read_default_mac(uint8_t mac[6])
{
    static const uint8_t fallback[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 };
    memcpy(mac, fallback, 6u);
}

/* ------------------------------------------------------------------ */
/* Transport-specific initialization                                   */
/* ------------------------------------------------------------------ */

static int setup_mmio_queue(vnet_dev_t *dev, uint16_t idx, vnet_queue_t *q)
{
    uint32_t qmax = 0;

    q->index = idx;
    if (mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_SEL, idx) < 0 ||
        mupix_drv_mmio_read32(dev->sdk, VMMIO_QUEUE_NUM_MAX, &qmax) < 0)
        return -EIO;
    if (qmax < 2u)
        return -ENODEV;

    uint32_t qsize = VNET_PREFERRED_QSIZE;
    if (qsize > qmax)
        qsize = qmax;
    qsize = floor_pow2_u32(qsize);
    if (qsize < 2u)
        return -ENODEV;

    if (mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_NUM, qsize) < 0)
        return -EIO;

    const size_t ring_bytes = (dev->mmio_version == 2u)
                                  ? (3u * VNET_PAGE_SIZE)
                                  : legacy_vring_bytes((uint16_t)qsize);
    if (mupix_drv_dma_alloc(dev->sdk, ring_bytes, &q->ring_dma) < 0)
        return -ENOMEM;
    memset(q->ring_dma.virt, 0, q->ring_dma.size);

    if (dev->mmio_version == 2u)
    {
        const uint64_t pa = q->ring_dma.phys;
        bind_modern_vring(q, (uint8_t *)q->ring_dma.virt, (uint16_t)qsize);
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DESC_LOW,
                                   (uint32_t)pa) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DESC_HIGH,
                                   (uint32_t)(pa >> 32)) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DRIVER_LOW,
                                   (uint32_t)(pa + VNET_PAGE_SIZE)) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DRIVER_HIGH,
                                   (uint32_t)((pa + VNET_PAGE_SIZE) >> 32)) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DEVICE_LOW,
                                   (uint32_t)(pa + 2u * VNET_PAGE_SIZE)) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_DEVICE_HIGH,
                                   (uint32_t)((pa + 2u * VNET_PAGE_SIZE) >> 32)) < 0)
            return -EIO;
        vnet_fence();
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_READY, 1u) < 0)
            return -EIO;
        vnet_fence();
    }
    else
    {
        const uint64_t pfn = q->ring_dma.phys >> 12;
        if (pfn > 0xFFFFFFFFULL)
            return -ENOMEM;
        bind_legacy_vring(q, (uint8_t *)q->ring_dma.virt, (uint16_t)qsize);
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_GUEST_PAGE_SIZE,
                                   VNET_PAGE_SIZE) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_ALIGN,
                                   VNET_PAGE_SIZE) < 0)
            return -EIO;
        vnet_fence();
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_PFN, (uint32_t)pfn) < 0)
            return -EIO;
        vnet_fence();
    }
    return 0;
}

static int init_mmio(vnet_dev_t *dev)
{
    uint32_t magic = 0, version = 0, dev_id = 0;

    if (mupix_drv_mmio_map(dev->sdk) < 0)
        return -EIO;
    dev->transport = VNET_TRANSPORT_MMIO;

    if (mupix_drv_mmio_read32(dev->sdk, VMMIO_MAGIC_VALUE, &magic) < 0 ||
        mupix_drv_mmio_read32(dev->sdk, VMMIO_VERSION, &version) < 0 ||
        mupix_drv_mmio_read32(dev->sdk, VMMIO_DEVICE_ID, &dev_id) < 0)
        return -EIO;

    if (magic != VMMIO_MAGIC || dev_id != VIRTIO_ID_NET ||
        (version != 1u && version != 2u))
        return -ENODEV;

    dev->mmio_version = version;
    dev->hdr_len = (version == 2u) ? 12u : 10u;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t st = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    st |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, st) < 0)
        return -EIO;

    const uint32_t accept_lo = (1u << VIRTIO_NET_F_MAC) |
                               (1u << VIRTIO_NET_F_STATUS);
    if (version == 2u)
    {
        uint32_t f_lo = 0, f_hi = 0;
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_DEVICE_FEATURES_SEL, 0u) < 0 ||
            mupix_drv_mmio_read32(dev->sdk, VMMIO_DEVICE_FEATURES, &f_lo) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_DEVICE_FEATURES_SEL, 1u) < 0 ||
            mupix_drv_mmio_read32(dev->sdk, VMMIO_DEVICE_FEATURES, &f_hi) < 0)
            return -EIO;
        if (!(f_hi & (1u << (VIRTIO_F_VERSION_1 - 32u))))
            return -ENODEV;

        dev->features_lo = f_lo & accept_lo;
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_DRIVER_FEATURES_SEL, 0u) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_DRIVER_FEATURES,
                                   dev->features_lo) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_DRIVER_FEATURES_SEL, 1u) < 0 ||
            mupix_drv_mmio_write32(dev->sdk, VMMIO_DRIVER_FEATURES,
                                   1u << (VIRTIO_F_VERSION_1 - 32u)) < 0)
            return -EIO;

        st |= VIRTIO_STATUS_FEATURES_OK;
        if (transport_write_status(dev, st) < 0)
            return -EIO;
        uint8_t check_st = 0;
        if (transport_read_status(dev, &check_st) < 0 ||
            !(check_st & VIRTIO_STATUS_FEATURES_OK))
            return -EIO;
    }
    else
    {
        uint32_t f_lo = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_DEVICE_FEATURES, &f_lo) < 0)
            return -EIO;
        dev->features_lo = f_lo & accept_lo;
        if (mupix_drv_mmio_write32(dev->sdk, VMMIO_DRIVER_FEATURES,
                                   dev->features_lo) < 0)
            return -EIO;
    }

    if (dev->features_lo & (1u << VIRTIO_NET_F_MAC))
    {
        uint32_t w0 = 0, w1 = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_CONFIG, &w0) < 0 ||
            mupix_drv_mmio_read32(dev->sdk, VMMIO_CONFIG + 4u, &w1) < 0)
            return -EIO;
        dev->mac[0] = (uint8_t)w0;
        dev->mac[1] = (uint8_t)(w0 >> 8);
        dev->mac[2] = (uint8_t)(w0 >> 16);
        dev->mac[3] = (uint8_t)(w0 >> 24);
        dev->mac[4] = (uint8_t)w1;
        dev->mac[5] = (uint8_t)(w1 >> 8);
    }
    else
    {
        read_default_mac(dev->mac);
    }

    int rc = setup_mmio_queue(dev, 0u, &dev->rxq);
    if (rc < 0)
        return rc;
    rc = setup_mmio_queue(dev, 1u, &dev->txq);
    if (rc < 0)
        return rc;
    rc = alloc_packet_buffers(dev);
    if (rc < 0)
        return rc;

    st |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    vnet_fence();
    transport_ack_irq(dev);
    return post_all_rx_buffers(dev);
}

static int setup_pci_modern_queue(vnet_dev_t *dev, uint16_t idx, vnet_queue_t *q)
{
    const size_t c = (size_t)dev->pci_caps.common_off;
    uint16_t qmax = 0, notify_off = 0;

    q->index = idx;
    if (mupix_drv_mmio_write16(dev->sdk, c + VPCI_COMMON_Q_SELECT, idx) < 0 ||
        mupix_drv_mmio_read16(dev->sdk, c + VPCI_COMMON_Q_SIZE, &qmax) < 0)
        return -EIO;
    if (qmax < 2u)
        return -ENODEV;

    uint32_t qsize = VNET_PREFERRED_QSIZE;
    if (qsize > qmax)
        qsize = qmax;
    qsize = floor_pow2_u32(qsize);
    if (qsize < 2u)
        return -ENODEV;

    if (mupix_drv_mmio_write16(dev->sdk, c + VPCI_COMMON_Q_SIZE,
                               (uint16_t)qsize) < 0 ||
        mupix_drv_mmio_read16(dev->sdk, c + VPCI_COMMON_Q_NOTIFY_OFF,
                              &notify_off) < 0)
        return -EIO;

    const uint64_t rel_notify =
        (uint64_t)notify_off * (uint64_t)dev->pci_caps.notify_mult;
    if (rel_notify > (uint64_t)dev->pci_caps.notify_len ||
        2u > (uint64_t)dev->pci_caps.notify_len - rel_notify ||
        (rel_notify & 1u) != 0)
        return -ERANGE;
    q->notify_mmio_off = (size_t)dev->pci_caps.notify_off + (size_t)rel_notify;

    if (mupix_drv_dma_alloc(dev->sdk, 3u * VNET_PAGE_SIZE, &q->ring_dma) < 0)
        return -ENOMEM;
    memset(q->ring_dma.virt, 0, q->ring_dma.size);
    bind_modern_vring(q, (uint8_t *)q->ring_dma.virt, (uint16_t)qsize);

    const uint64_t pa = q->ring_dma.phys;
    if (mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DESC_LO,
                               (uint32_t)pa) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DESC_HI,
                               (uint32_t)(pa >> 32)) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DRV_LO,
                               (uint32_t)(pa + VNET_PAGE_SIZE)) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DRV_HI,
                               (uint32_t)((pa + VNET_PAGE_SIZE) >> 32)) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DEV_LO,
                               (uint32_t)(pa + 2u * VNET_PAGE_SIZE)) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_Q_DEV_HI,
                               (uint32_t)((pa + 2u * VNET_PAGE_SIZE) >> 32)) < 0)
        return -EIO;

    vnet_fence();
    if (mupix_drv_mmio_write16(dev->sdk, c + VPCI_COMMON_Q_ENABLE, 1u) < 0)
        return -EIO;
    vnet_fence();
    return 0;
}

static int init_pci_modern(vnet_dev_t *dev)
{
    int rc = parse_pci_modern_caps(dev->sdk, &dev->pci_caps);
    if (rc < 0)
        return rc;

    if (mupix_drv_mmio_map(dev->sdk) < 0)
        return -EIO;

    dev->transport = VNET_TRANSPORT_PCI_MODERN;
    dev->hdr_len = 12u;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t st = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    st |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, st) < 0)
        return -EIO;

    const size_t c = (size_t)dev->pci_caps.common_off;
    uint32_t f_lo = 0, f_hi = 0;
    if (mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DEV_FEAT_SEL, 0u) < 0 ||
        mupix_drv_mmio_read32(dev->sdk, c + VPCI_COMMON_DEV_FEAT, &f_lo) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DEV_FEAT_SEL, 1u) < 0 ||
        mupix_drv_mmio_read32(dev->sdk, c + VPCI_COMMON_DEV_FEAT, &f_hi) < 0)
        return -EIO;

    if (!(f_hi & (1u << (VIRTIO_F_VERSION_1 - 32u))))
        return -ENODEV;

    const uint32_t accept_lo = (1u << VIRTIO_NET_F_MAC) |
                               (1u << VIRTIO_NET_F_STATUS);
    dev->features_lo = f_lo & accept_lo;

    if (mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DRV_FEAT_SEL, 0u) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DRV_FEAT,
                               dev->features_lo) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DRV_FEAT_SEL, 1u) < 0 ||
        mupix_drv_mmio_write32(dev->sdk, c + VPCI_COMMON_DRV_FEAT,
                               1u << (VIRTIO_F_VERSION_1 - 32u)) < 0)
        return -EIO;

    st |= VIRTIO_STATUS_FEATURES_OK;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    uint8_t check_st = 0;
    if (transport_read_status(dev, &check_st) < 0 ||
        !(check_st & VIRTIO_STATUS_FEATURES_OK))
        return -EIO;

    if (dev->features_lo & (1u << VIRTIO_NET_F_MAC))
    {
        for (size_t i = 0; i < 6u; i++)
        {
            if (mupix_drv_mmio_read8(dev->sdk,
                                     (size_t)dev->pci_caps.devcfg_off + i,
                                     &dev->mac[i]) < 0)
                return -EIO;
        }
    }
    else
    {
        read_default_mac(dev->mac);
    }

    rc = setup_pci_modern_queue(dev, 0u, &dev->rxq);
    if (rc < 0)
        return rc;
    rc = setup_pci_modern_queue(dev, 1u, &dev->txq);
    if (rc < 0)
        return rc;
    rc = alloc_packet_buffers(dev);
    if (rc < 0)
        return rc;

    st |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    vnet_fence();
    transport_ack_irq(dev);
    return post_all_rx_buffers(dev);
}

static int setup_pci_legacy_queue(vnet_dev_t *dev, uint16_t idx, vnet_queue_t *q)
{
    uint16_t qsize = 0;

    q->index = idx;
    if (mupix_drv_pio_out16(dev->sdk, VPCI_LEG_QUEUE_SEL, idx) < 0 ||
        mupix_drv_pio_in16(dev->sdk, VPCI_LEG_QUEUE_SIZE, &qsize) < 0)
        return -EIO;

    if (qsize < 2u || qsize > VNET_MAX_LEGACY_QSIZE || !is_pow2_u32(qsize))
        return -ENODEV;

    const size_t ring_bytes = legacy_vring_bytes(qsize);
    if (mupix_drv_dma_alloc(dev->sdk, ring_bytes, &q->ring_dma) < 0)
        return -ENOMEM;
    memset(q->ring_dma.virt, 0, q->ring_dma.size);

    const uint64_t pfn = q->ring_dma.phys >> 12;
    if (pfn > 0xFFFFFFFFULL)
        return -ENOMEM;

    bind_legacy_vring(q, (uint8_t *)q->ring_dma.virt, qsize);
    vnet_fence();
    if (mupix_drv_pio_out32(dev->sdk, VPCI_LEG_QUEUE_PFN, (uint32_t)pfn) < 0)
        return -EIO;
    vnet_fence();
    return 0;
}

static int init_pci_legacy(vnet_dev_t *dev)
{
    if (dev->sdk->info.io_size < VPCI_LEG_CONFIG + 6u)
        return -ENODEV;

    dev->transport = VNET_TRANSPORT_PCI_LEGACY;
    dev->hdr_len = 10u;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t st = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    st |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, st) < 0)
        return -EIO;

    uint32_t f_lo = 0;
    if (mupix_drv_pio_in32(dev->sdk, VPCI_LEG_DEVICE_FEATURES, &f_lo) < 0)
        return -EIO;

    const uint32_t accept_lo = (1u << VIRTIO_NET_F_MAC) |
                               (1u << VIRTIO_NET_F_STATUS);
    dev->features_lo = f_lo & accept_lo;
    if (mupix_drv_pio_out32(dev->sdk, VPCI_LEG_GUEST_FEATURES,
                            dev->features_lo) < 0)
        return -EIO;
    vnet_fence();

    if (dev->features_lo & (1u << VIRTIO_NET_F_MAC))
    {
        for (uint32_t i = 0; i < 6u; i++)
        {
            if (mupix_drv_pio_in8(dev->sdk, VPCI_LEG_CONFIG + i,
                                  &dev->mac[i]) < 0)
                return -EIO;
        }
    }
    else
    {
        read_default_mac(dev->mac);
    }

    int rc = setup_pci_legacy_queue(dev, 0u, &dev->rxq);
    if (rc < 0)
        return rc;
    rc = setup_pci_legacy_queue(dev, 1u, &dev->txq);
    if (rc < 0)
        return rc;
    rc = alloc_packet_buffers(dev);
    if (rc < 0)
        return rc;

    st |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, st) < 0)
        return -EIO;
    vnet_fence();
    transport_ack_irq(dev);
    return post_all_rx_buffers(dev);
}

/* ------------------------------------------------------------------ */
/* Public lifecycle & frame API                                        */
/* ------------------------------------------------------------------ */

static void free_all_dma(vnet_dev_t *dev)
{
    if (dev->rx_buf_dma.fd >= 0 || dev->rx_buf_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->rx_buf_dma);
    if (dev->tx_buf_dma.fd >= 0 || dev->tx_buf_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->tx_buf_dma);
    if (dev->rxq.ring_dma.fd >= 0 || dev->rxq.ring_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->rxq.ring_dma);
    if (dev->txq.ring_dma.fd >= 0 || dev->txq.ring_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->txq.ring_dma);
}

static void reset_and_cleanup(vnet_dev_t *dev)
{
    int quiesced = 0;
    const int have_dma = (dev->rx_buf_dma.fd >= 0 || dev->tx_buf_dma.fd >= 0 ||
                          dev->rxq.ring_dma.fd >= 0 || dev->txq.ring_dma.fd >= 0);

    if (dev->transport != VNET_TRANSPORT_NONE && dev->sdk)
    {
        if (mupix_drv_is_alive(dev->sdk) && !dev->faulted &&
            transport_reset(dev) == 0)
        {
            if (mupix_drv_dma_quiesce(dev->sdk) == 0)
                quiesced = 1;
        }
    }

    dev->dma_quiesced_ok = (uint8_t)quiesced;
    dev->ready = 0;

    /*
     * Never free DMA frames back to PMM if hardware reset failed or DMA
     * could not be confirmed stopped: release unquiesced first so the kernel
     * quarantines both the device slot and its physical frames.
     */
    if (have_dma && !quiesced && dev->sdk)
        mupix_drv_release_unquiesced(dev->sdk);

    free_all_dma(dev);
}

int vnet_init(vnet_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    int rc = -ENODEV;

    if (!dev || !sdk)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->use_irq = (sdk->info.irq != 0) ? 1u : 0u;
    init_dma_empty(&dev->rxq.ring_dma);
    init_dma_empty(&dev->txq.ring_dma);
    init_dma_empty(&dev->rx_buf_dma);
    init_dma_empty(&dev->tx_buf_dma);

    if (sdk->info.bus_type == DEVICE_BUS_VIRTIO_MMIO)
    {
        rc = init_mmio(dev);
    }
    else if (sdk->info.bus_type == DEVICE_BUS_PCI)
    {
        /* Prefer modern PCI MMIO discovered via scoped SYS_DEVICE_PCI_READ. */
        rc = init_pci_modern(dev);
        if (rc < 0 && sdk->info.io_size >= VPCI_LEG_CONFIG + 6u)
        {
            /* Clean up any partial modern state before falling back to legacy PIO. */
            if (dev->transport != VNET_TRANSPORT_NONE)
            {
                reset_and_cleanup(dev);
                if (!mupix_drv_is_alive(sdk))
                    return rc;
            }
            (void)mupix_drv_mmio_unmap(sdk);
            dev->transport = VNET_TRANSPORT_NONE;
            dev->dma_quiesced_ok = 0;
            rc = init_pci_legacy(dev);
        }
    }

    if (rc < 0)
    {
        reset_and_cleanup(dev);
        return rc;
    }

    dev->ready = 1;
    return 0;
}

void vnet_shutdown(vnet_dev_t *dev)
{
    if (!dev)
        return;
    reset_and_cleanup(dev);
}

uint32_t vnet_query_flags(vnet_dev_t *dev)
{
    uint32_t flags = NET_V2_FLAG_FULL_DUPLEX | NET_V2_FLAG_1000MBPS;
    int link_up = 1;

    if (!dev || !dev->ready || dev->faulted)
        return 0u;

    if (dev->features_lo & (1u << VIRTIO_NET_F_STATUS))
    {
        if (dev->transport == VNET_TRANSPORT_MMIO)
        {
            uint32_t w = 0;
            if (mupix_drv_mmio_read32(dev->sdk, VMMIO_CONFIG + 4u, &w) == 0)
                link_up = ((w >> 16) & VIRTIO_NET_S_LINK_UP) != 0;
        }
        else if (dev->transport == VNET_TRANSPORT_PCI_MODERN &&
                 dev->pci_caps.devcfg_len >= 8u)
        {
            uint16_t st = 0;
            if (mupix_drv_mmio_read16(dev->sdk,
                                      (size_t)dev->pci_caps.devcfg_off + 6u,
                                      &st) == 0)
                link_up = (st & VIRTIO_NET_S_LINK_UP) != 0;
        }
        else if (dev->transport == VNET_TRANSPORT_PCI_LEGACY &&
                 dev->sdk->info.io_size >= VPCI_LEG_CONFIG + 8u)
        {
            uint16_t st = 0;
            if (mupix_drv_pio_in16(dev->sdk, VPCI_LEG_CONFIG + 6u, &st) == 0)
                link_up = (st & VIRTIO_NET_S_LINK_UP) != 0;
        }
    }

    if (link_up)
        flags |= NET_V2_FLAG_LINK_UP;
    return flags;
}

int vnet_send_frame(vnet_dev_t *dev, const uint8_t *frame, size_t len)
{
    if (!dev || !dev->ready || dev->faulted)
        return -ENODEV;
    if (!frame || len < NET_V2_MIN_FRAME_BYTES || len > NET_V2_MAX_FRAME_BYTES ||
        len + dev->hdr_len > VNET_BUF_SIZE)
        return -EINVAL;

    const uint16_t slot = dev->tx_next;
    uint8_t *buf = (uint8_t *)dev->tx_buf_dma.virt + (size_t)slot * VNET_BUF_SIZE;

    /* Zeroed virtio-net header requests no hardware offloads. */
    memset(buf, 0, dev->hdr_len);
    memcpy(buf + dev->hdr_len, frame, len);

    dev->txq.desc[slot].addr =
        dev->tx_buf_dma.phys + (uint64_t)slot * VNET_BUF_SIZE;
    dev->txq.desc[slot].len = dev->hdr_len + (uint32_t)len;
    dev->txq.desc[slot].flags = 0u;
    dev->txq.desc[slot].next = 0u;

    queue_add_avail(&dev->txq, slot);

    /* Unmask the device IRQ before notifying: an edge MSI that arrives right
     * after the doorbell write must be latched, never lost. */
    vnet_irq_ack(dev);

    if (transport_notify(dev, &dev->txq) < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }

    uint32_t id = 0, used_len = 0;
    int done = 0;
    for (uint32_t s = 0; s < VNET_TX_FAST_SPINS; s++)
    {
        if (queue_pop_used(&dev->txq, &id, &used_len))
        {
            done = 1;
            break;
        }
    }
    for (uint32_t w = 0; !done && w < VNET_MAX_IRQ_WAITS; w++)
    {
        if (queue_pop_used(&dev->txq, &id, &used_len))
        {
            done = 1;
            break;
        }
        if (!vnet_irq_wait(dev) && !dev->use_irq)
            break;
    }
    for (uint32_t i = 0; !done && i < VNET_TX_POLL_LIMIT; i++)
    {
        if (queue_pop_used(&dev->txq, &id, &used_len))
        {
            done = 1;
            break;
        }
    }
    (void)used_len;

    if (!done || id != slot)
    {
        /* Device may still hold this descriptor: quarantine rather than reuse. */
        dev->faulted = 1;
        return done ? -EIO : -ETIMEDOUT;
    }

    vnet_irq_ack(dev);
    dev->tx_next = (uint16_t)((slot + 1u) % dev->tx_count);
    return 0;
}

int vnet_recv_frame(vnet_dev_t *dev, uint8_t *buf, size_t cap, size_t *len_out)
{
    if (!dev || !dev->ready || dev->faulted)
        return -ENODEV;
    if (!buf || !len_out || cap == 0)
        return -EINVAL;

    int irq_polled = 0;
    for (;;)
    {
        uint32_t id = 0, used_len = 0;
        if (!queue_pop_used(&dev->rxq, &id, &used_len))
        {
            /* Stay non-blocking: consume at most one pending completion IRQ
             * and re-check the used ring once before reporting -EAGAIN. */
            if (!irq_polled && dev->use_irq && dev->sdk->info.irq != 0)
            {
                irq_polled = 1;
                uint32_t count = 0;
                const int wrc = mupix_drv_irq_wait(dev->sdk, 0, &count);
                if (wrc == 0)
                {
                    dev->irq_events++;
                    vnet_irq_ack(dev);
                    continue;
                }
                if (vnet_irq_unavailable(wrc))
                    dev->use_irq = 0;
            }
            return -EAGAIN;
        }

        if (id >= dev->rx_count)
            continue;

        int rc = -EAGAIN;
        if (used_len >= dev->hdr_len && used_len <= VNET_BUF_SIZE)
        {
            const size_t flen = (size_t)(used_len - dev->hdr_len);
            if (flen > 0)
            {
                if (flen <= cap)
                {
                    const uint8_t *src = (const uint8_t *)dev->rx_buf_dma.virt +
                                         (size_t)id * VNET_BUF_SIZE + dev->hdr_len;
                    memcpy(buf, src, flen);
                    *len_out = flen;
                    rc = 0;
                }
                else
                {
                    rc = -ERANGE;
                }
            }
        }

        /* Always re-post the RX descriptor so the receive ring never drains dry. */
        dev->rxq.desc[id].addr =
            dev->rx_buf_dma.phys + (uint64_t)id * VNET_BUF_SIZE;
        dev->rxq.desc[id].len = VNET_BUF_SIZE;
        dev->rxq.desc[id].flags = VIRTQ_DESC_F_WRITE;
        dev->rxq.desc[id].next = 0;
        queue_add_avail(&dev->rxq, (uint16_t)id);
        (void)transport_notify(dev, &dev->rxq);
        vnet_irq_ack(dev);

        if (rc != -EAGAIN)
            return rc;
    }
}

int vnet_set_promisc(vnet_dev_t *dev, int enable)
{
    (void)enable;
    if (!dev || !dev->ready || dev->faulted)
        return -ENODEV;
    return -ENOTSUP;
}
