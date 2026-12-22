// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/virtio_blk/virtio_blk_core.c - Standalone VirtIO Block driver core
 * built exclusively on the MUPIX Driver SDK (MUPIX 0.7-H).
 *
 * Implements VirtIO-MMIO (v1 & v2), VirtIO-PCI transitional legacy PIO (BAR0),
 * and VirtIO-PCI modern MMIO (BAR4) with per-instance state, strict DMA
 * quiesce ordering on shutdown/rollback, and zero 64-bit integer divisions.
 */
#include "virtio_blk_core.h"

#include <errno.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* VirtIO common status, feature, descriptor & block request constants */
/* ------------------------------------------------------------------ */

#define VIRTIO_STATUS_ACKNOWLEDGE        1u
#define VIRTIO_STATUS_DRIVER             2u
#define VIRTIO_STATUS_DRIVER_OK          4u
#define VIRTIO_STATUS_FEATURES_OK        8u
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 64u
#define VIRTIO_STATUS_FAILED             128u

#define VIRTIO_ID_BLOCK                  2u
#define VIRTIO_F_VERSION_1               32u
#define VIRTIO_BLK_F_RO                  5u
#define VIRTIO_BLK_F_FLUSH               9u

#define VIRTIO_BLK_T_IN                  0u
#define VIRTIO_BLK_T_OUT                 1u
#define VIRTIO_BLK_T_FLUSH               4u

#define VIRTIO_BLK_S_OK                  0u
#define VIRTIO_BLK_S_IOERR               1u
#define VIRTIO_BLK_S_UNSUPP              2u

#define VIRTQ_DESC_F_NEXT                1u
#define VIRTQ_DESC_F_WRITE               2u

#define VBLK_PAGE_SIZE                   4096u
#define VBLK_PREFERRED_QSIZE             64u
#define VBLK_MAX_LEGACY_QSIZE            1024u
#define VBLK_RESET_POLL_LIMIT            1000u
#define VBLK_IO_POLL_LIMIT               10000000u

#ifndef VBLK_IO_FAST_SPINS
#define VBLK_IO_FAST_SPINS               64u
#endif
#ifndef VBLK_IRQ_SLICE_MS
#define VBLK_IRQ_SLICE_MS                2u
#endif
#ifndef VBLK_MAX_IRQ_WAITS
#define VBLK_MAX_IRQ_WAITS               2500u
#endif
#ifndef VBLK_IRQ_MAX_MISSES
#define VBLK_IRQ_MAX_MISSES              8u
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
#define VMMIO_CONFIG_GENERATION          0x0FCu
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

/* VirtIO-PCI modern MMIO BAR4 standard QEMU layout (VirtIO 1.2 4.1.4.3). */
#define VPCI_MOD_COMMON_BASE             0x0000u
#define VPCI_MOD_ISR_BASE                0x1000u
#define VPCI_MOD_DEVCFG_BASE             0x2000u
#define VPCI_MOD_NOTIFY_BASE             0x3000u
#define VPCI_MOD_NOTIFY_MULT             4u
#define VPCI_MOD_MIN_BAR_SIZE            0x4000u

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

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static inline void vblk_fence(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static size_t align_up_page(size_t n)
{
    return (n + (VBLK_PAGE_SIZE - 1u)) & ~(size_t)(VBLK_PAGE_SIZE - 1u);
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

static void init_dma_buf_empty(mupix_drv_dma_buf_t *b)
{
    b->fd = -1;
    b->virt = 0;
    b->phys = 0;
    b->size = 0;
}

const char *vblk_transport_name(vblk_transport_t t)
{
    switch (t)
    {
    case VBLK_TRANSPORT_MMIO:
        return "virtio-mmio";
    case VBLK_TRANSPORT_PCI_LEGACY:
        return "virtio-pci-pio";
    case VBLK_TRANSPORT_PCI_MODERN:
        return "virtio-pci-mmio";
    default:
        return "none";
    }
}

/* Bind ring pointers inside a legacy contiguous page-aligned vring. */
static void bind_legacy_vring(vblk_dev_t *dev, uint8_t *ring, uint16_t qsize)
{
    const size_t avail_off = (size_t)qsize * sizeof(vblk_virtq_desc_t);
    const size_t used_off = align_up_page(avail_off + 6u + (size_t)qsize * 2u);

    dev->desc = (vblk_virtq_desc_t *)ring;
    dev->avail_flags = (volatile uint16_t *)(ring + avail_off);
    dev->avail_idx = (volatile uint16_t *)(ring + avail_off + 2u);
    dev->avail_ring = (volatile uint16_t *)(ring + avail_off + 4u);
    dev->used_flags = (volatile uint16_t *)(ring + used_off);
    dev->used_idx = (volatile uint16_t *)(ring + used_off + 2u);
    dev->used_ring = (volatile vblk_virtq_used_elem_t *)(ring + used_off + 4u);
}

static size_t legacy_vring_bytes(uint16_t qsize)
{
    const size_t avail_off = (size_t)qsize * sizeof(vblk_virtq_desc_t);
    const size_t used_off = align_up_page(avail_off + 6u + (size_t)qsize * 2u);
    return align_up_page(used_off + 6u + (size_t)qsize * sizeof(vblk_virtq_used_elem_t));
}

/* Bind ring pointers inside a modern 3-page split vring (desc, avail, used). */
static void bind_modern_vring(vblk_dev_t *dev, uint8_t *ring)
{
    dev->desc = (vblk_virtq_desc_t *)ring;
    dev->avail_flags = (volatile uint16_t *)(ring + VBLK_PAGE_SIZE);
    dev->avail_idx = (volatile uint16_t *)(ring + VBLK_PAGE_SIZE + 2u);
    dev->avail_ring = (volatile uint16_t *)(ring + VBLK_PAGE_SIZE + 4u);
    dev->used_flags = (volatile uint16_t *)(ring + 2u * VBLK_PAGE_SIZE);
    dev->used_idx = (volatile uint16_t *)(ring + 2u * VBLK_PAGE_SIZE + 2u);
    dev->used_ring = (volatile vblk_virtq_used_elem_t *)(ring + 2u * VBLK_PAGE_SIZE + 4u);
}

/* ------------------------------------------------------------------ */
/* Transport-dispatched status, notify, reset & interrupt acknowledge  */
/* ------------------------------------------------------------------ */

static int transport_read_status(vblk_dev_t *dev, uint8_t *out)
{
    if (!dev || !dev->sdk || !out)
        return -EINVAL;

    if (dev->transport == VBLK_TRANSPORT_MMIO)
    {
        uint32_t v = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_STATUS, &v) < 0)
            return -EIO;
        *out = (uint8_t)(v & 0xFFu);
        return 0;
    }
    if (dev->transport == VBLK_TRANSPORT_PCI_LEGACY)
    {
        if (mupix_drv_pio_in8(dev->sdk, VPCI_LEG_STATUS, out) < 0)
            return -EIO;
        return 0;
    }
    if (dev->transport == VBLK_TRANSPORT_PCI_MODERN)
    {
        if (mupix_drv_mmio_read8(dev->sdk,
                                 VPCI_MOD_COMMON_BASE + VPCI_COMMON_STATUS,
                                 out) < 0)
            return -EIO;
        return 0;
    }
    return -ENODEV;
}

static int transport_write_status(vblk_dev_t *dev, uint8_t val)
{
    if (!dev || !dev->sdk)
        return -EINVAL;

    if (dev->transport == VBLK_TRANSPORT_MMIO)
        return mupix_drv_mmio_write32(dev->sdk, VMMIO_STATUS, val) < 0 ? -EIO : 0;
    if (dev->transport == VBLK_TRANSPORT_PCI_LEGACY)
        return mupix_drv_pio_out8(dev->sdk, VPCI_LEG_STATUS, val) < 0 ? -EIO : 0;
    if (dev->transport == VBLK_TRANSPORT_PCI_MODERN)
        return mupix_drv_mmio_write8(dev->sdk,
                                     VPCI_MOD_COMMON_BASE + VPCI_COMMON_STATUS,
                                     val) < 0 ? -EIO : 0;
    return -ENODEV;
}

static int transport_reset(vblk_dev_t *dev)
{
    if (transport_write_status(dev, 0) < 0)
        return -EIO;
    vblk_fence();

    uint8_t st = 1;
    for (uint32_t i = 0; i < VBLK_RESET_POLL_LIMIT; i++)
    {
        if (transport_read_status(dev, &st) < 0)
            return -EIO;
        if (st == 0)
            return 0;
    }
    return -EIO;
}

static int transport_notify_q0(vblk_dev_t *dev)
{
    if (dev->transport == VBLK_TRANSPORT_MMIO)
        return mupix_drv_mmio_write32(dev->sdk, VMMIO_QUEUE_NOTIFY, 0u) < 0 ? -EIO : 0;
    if (dev->transport == VBLK_TRANSPORT_PCI_LEGACY)
        return mupix_drv_pio_out16(dev->sdk, VPCI_LEG_QUEUE_NOTIFY, 0u) < 0 ? -EIO : 0;
    if (dev->transport == VBLK_TRANSPORT_PCI_MODERN)
    {
        const size_t off = (size_t)VPCI_MOD_NOTIFY_BASE +
                           (size_t)dev->pci_notify_off * (size_t)dev->pci_notify_mult;
        return mupix_drv_mmio_write16(dev->sdk, off, 0u) < 0 ? -EIO : 0;
    }
    return -ENODEV;
}

static void transport_ack_irq(vblk_dev_t *dev)
{
    if (dev->transport == VBLK_TRANSPORT_MMIO)
    {
        uint32_t isr = 0;
        if (mupix_drv_mmio_read32(dev->sdk, VMMIO_INTERRUPT_STATUS, &isr) == 0 &&
            isr != 0)
            (void)mupix_drv_mmio_write32(dev->sdk, VMMIO_INTERRUPT_ACK, isr);
    }
    else if (dev->transport == VBLK_TRANSPORT_PCI_LEGACY)
    {
        uint8_t isr = 0;
        (void)mupix_drv_pio_in8(dev->sdk, VPCI_LEG_ISR, &isr);
    }
    else if (dev->transport == VBLK_TRANSPORT_PCI_MODERN)
    {
        uint8_t isr = 0;
        (void)mupix_drv_mmio_read8(dev->sdk, VPCI_MOD_ISR_BASE, &isr);
    }
}

/*
 * True when a failed IRQ wait means interrupts will never work again for this
 * device (revoked capability or unsupported transport).  The kernel returns a
 * raw negative errno while libc/host wrappers return -1 and set errno.
 */
static int vblk_irq_unavailable(int wrc)
{
    if (wrc == -ENODEV || wrc == -ENOSYS || wrc == -EOPNOTSUPP)
        return 1;
    if (wrc == -1 && (errno == ENODEV || errno == ENOSYS ||
                      errno == EOPNOTSUPP))
        return 1;
    return 0;
}

/* Clear the device interrupt cause, then unmask kernel IRQ delivery. */
static void vblk_irq_ack(vblk_dev_t *dev)
{
    transport_ack_irq(dev);
    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);
}

/*
 * Wait one bounded IRQ slice.  Returns 1 when an interrupt was consumed, 0 on
 * timeout or once IRQ assistance has been permanently disabled for polling.
 */
static int vblk_irq_wait(vblk_dev_t *dev)
{
    if (!dev->use_irq || dev->sdk->info.irq == 0)
        return 0;

    uint32_t count = 0;
    const int wrc = mupix_drv_irq_wait(dev->sdk, VBLK_IRQ_SLICE_MS, &count);

    if (wrc == 0)
    {
        dev->irq_misses = 0;
        dev->irq_events++;
        vblk_irq_ack(dev);
        return 1;
    }
    if (vblk_irq_unavailable(wrc))
    {
        dev->use_irq = 0;
        return 0;
    }
    if (++dev->irq_misses >= VBLK_IRQ_MAX_MISSES)
        dev->use_irq = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Transport-specific initialization                                   */
/* ------------------------------------------------------------------ */

static int alloc_common_dma(vblk_dev_t *dev, size_t ring_bytes)
{
    if (mupix_drv_dma_alloc(dev->sdk, ring_bytes, &dev->ring_dma) < 0)
        return -ENOMEM;
    if (mupix_drv_dma_alloc(dev->sdk, VBLK_PAGE_SIZE, &dev->req_dma) < 0)
        return -ENOMEM;
    if (mupix_drv_dma_alloc(dev->sdk, VBLK_BOUNCE_BYTES, &dev->bounce_dma) < 0)
        return -ENOMEM;

    memset(dev->ring_dma.virt, 0, dev->ring_dma.size);
    memset(dev->req_dma.virt, 0, dev->req_dma.size);
    memset(dev->bounce_dma.virt, 0, dev->bounce_dma.size);

    dev->hdr = (vblk_req_hdr_t *)dev->req_dma.virt;
    dev->status = (volatile uint8_t *)dev->req_dma.virt + sizeof(vblk_req_hdr_t);
    dev->hdr_pa = dev->req_dma.phys;
    return 0;
}

static int init_virtio_mmio(vblk_dev_t *dev)
{
    mupix_drv_ctx_t *sdk = dev->sdk;
    uint32_t magic = 0, ver = 0, dev_id = 0;
    uint32_t offered_lo = 0, offered_hi = 0;
    const uint32_t want_lo = (1u << VIRTIO_BLK_F_RO) | (1u << VIRTIO_BLK_F_FLUSH);
    uint32_t num_max = 0, num = 0;

    if (mupix_drv_mmio_map(sdk) < 0)
        return -ENODEV;

    if (mupix_drv_mmio_read32(sdk, VMMIO_MAGIC_VALUE, &magic) < 0 ||
        mupix_drv_mmio_read32(sdk, VMMIO_VERSION, &ver) < 0 ||
        mupix_drv_mmio_read32(sdk, VMMIO_DEVICE_ID, &dev_id) < 0)
        return -EIO;

    if (magic != VMMIO_MAGIC || dev_id != VIRTIO_ID_BLOCK ||
        (ver != 1u && ver != 2u))
        return -ENODEV;

    dev->mmio_version = ver;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    status |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();

    if (ver == 2u)
    {
        if (mupix_drv_mmio_write32(sdk, VMMIO_DEVICE_FEATURES_SEL, 0u) < 0 ||
            mupix_drv_mmio_read32(sdk, VMMIO_DEVICE_FEATURES, &offered_lo) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_DEVICE_FEATURES_SEL, 1u) < 0 ||
            mupix_drv_mmio_read32(sdk, VMMIO_DEVICE_FEATURES, &offered_hi) < 0)
            return -EIO;

        if (!(offered_hi & (1u << (VIRTIO_F_VERSION_1 - 32u))))
            return -ENODEV;

        if (mupix_drv_mmio_write32(sdk, VMMIO_DRIVER_FEATURES_SEL, 0u) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_DRIVER_FEATURES, offered_lo & want_lo) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_DRIVER_FEATURES_SEL, 1u) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_DRIVER_FEATURES,
                                   1u << (VIRTIO_F_VERSION_1 - 32u)) < 0)
            return -EIO;

        status |= VIRTIO_STATUS_FEATURES_OK;
        if (transport_write_status(dev, status) < 0)
            return -EIO;
        vblk_fence();

        uint8_t check_st = 0;
        if (transport_read_status(dev, &check_st) < 0 ||
            !(check_st & VIRTIO_STATUS_FEATURES_OK))
            return -ENODEV;
    }
    else
    {
        if (mupix_drv_mmio_read32(sdk, VMMIO_DEVICE_FEATURES, &offered_lo) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_DRIVER_FEATURES, offered_lo & want_lo) < 0)
            return -EIO;
        vblk_fence();
    }

    dev->read_only = (offered_lo & (1u << VIRTIO_BLK_F_RO)) != 0;
    dev->has_flush = (offered_lo & (1u << VIRTIO_BLK_F_FLUSH)) != 0;

    if (mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_SEL, 0u) < 0 ||
        mupix_drv_mmio_read32(sdk, VMMIO_QUEUE_NUM_MAX, &num_max) < 0)
        return -EIO;
    if (num_max < 4u)
        return -ENODEV;

    num = num_max < VBLK_PREFERRED_QSIZE ? num_max : VBLK_PREFERRED_QSIZE;
    num = floor_pow2_u32(num);
    if (num < 4u)
        return -ENODEV;
    dev->qsize = (uint16_t)num;

    if (mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_NUM, num) < 0)
        return -EIO;

    const size_t ring_bytes = (ver == 2u) ? (3u * VBLK_PAGE_SIZE)
                                          : legacy_vring_bytes(dev->qsize);
    const int drc = alloc_common_dma(dev, ring_bytes);
    if (drc < 0)
        return drc;

    if (ver == 2u)
    {
        const uint64_t desc_pa = dev->ring_dma.phys;
        const uint64_t avail_pa = desc_pa + VBLK_PAGE_SIZE;
        const uint64_t used_pa = desc_pa + 2u * VBLK_PAGE_SIZE;

        dev->dma_programmed = 1;
        if (mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DESC_LOW, (uint32_t)desc_pa) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DESC_HIGH, (uint32_t)(desc_pa >> 32)) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DRIVER_LOW, (uint32_t)avail_pa) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DRIVER_HIGH, (uint32_t)(avail_pa >> 32)) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DEVICE_LOW, (uint32_t)used_pa) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_DEVICE_HIGH, (uint32_t)(used_pa >> 32)) < 0)
            return -EIO;
        vblk_fence();
        if (mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_READY, 1u) < 0)
            return -EIO;
        vblk_fence();
        bind_modern_vring(dev, (uint8_t *)dev->ring_dma.virt);
    }
    else
    {
        if ((dev->ring_dma.phys >> 12) > 0xFFFFFFFFULL)
            return -EINVAL;
        if (mupix_drv_mmio_write32(sdk, VMMIO_GUEST_PAGE_SIZE, VBLK_PAGE_SIZE) < 0 ||
            mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_ALIGN, VBLK_PAGE_SIZE) < 0)
            return -EIO;
        vblk_fence();
        dev->dma_programmed = 1;
        if (mupix_drv_mmio_write32(sdk, VMMIO_QUEUE_PFN,
                                   (uint32_t)(dev->ring_dma.phys >> 12)) < 0)
            return -EIO;
        vblk_fence();
        bind_legacy_vring(dev, (uint8_t *)dev->ring_dma.virt, dev->qsize);
    }

    status |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();
    transport_ack_irq(dev);

    /* Read 64-bit sector capacity cleanly (checking ConfigGeneration on v2). */
    for (int tries = 0; tries < 4; tries++)
    {
        uint32_t g0 = 0, g1 = 0, lo = 0, hi = 0;
        if (ver == 2u)
            (void)mupix_drv_mmio_read32(sdk, VMMIO_CONFIG_GENERATION, &g0);
        if (mupix_drv_mmio_read32(sdk, VMMIO_CONFIG, &lo) < 0 ||
            mupix_drv_mmio_read32(sdk, VMMIO_CONFIG + 4u, &hi) < 0)
            return -EIO;
        if (ver == 2u)
            (void)mupix_drv_mmio_read32(sdk, VMMIO_CONFIG_GENERATION, &g1);
        if (g0 == g1)
        {
            dev->sector_count = ((uint64_t)hi << 32) | (uint64_t)lo;
            break;
        }
    }

    return dev->sector_count > 0 ? 0 : -ENODEV;
}

static int init_virtio_pci_legacy(vblk_dev_t *dev)
{
    mupix_drv_ctx_t *sdk = dev->sdk;
    uint32_t offered = 0;
    const uint32_t want = (1u << VIRTIO_BLK_F_RO) | (1u << VIRTIO_BLK_F_FLUSH);
    uint16_t qsize = 0;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    status |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();

    if (mupix_drv_pio_in32(sdk, VPCI_LEG_DEVICE_FEATURES, &offered) < 0 ||
        mupix_drv_pio_out32(sdk, VPCI_LEG_GUEST_FEATURES, offered & want) < 0)
        return -EIO;
    vblk_fence();

    dev->read_only = (offered & (1u << VIRTIO_BLK_F_RO)) != 0;
    dev->has_flush = (offered & (1u << VIRTIO_BLK_F_FLUSH)) != 0;

    if (mupix_drv_pio_out16(sdk, VPCI_LEG_QUEUE_SEL, 0u) < 0 ||
        mupix_drv_pio_in16(sdk, VPCI_LEG_QUEUE_SIZE, &qsize) < 0)
        return -EIO;
    if (qsize < 4u || qsize > VBLK_MAX_LEGACY_QSIZE || !is_pow2_u32(qsize))
        return -ENODEV;
    dev->qsize = qsize;

    const size_t ring_bytes = legacy_vring_bytes(qsize);
    const int drc = alloc_common_dma(dev, ring_bytes);
    if (drc < 0)
        return drc;

    if ((dev->ring_dma.phys >> 12) > 0xFFFFFFFFULL)
        return -EINVAL;

    vblk_fence();
    dev->dma_programmed = 1;
    if (mupix_drv_pio_out32(sdk, VPCI_LEG_QUEUE_PFN,
                            (uint32_t)(dev->ring_dma.phys >> 12)) < 0)
        return -EIO;
    vblk_fence();

    bind_legacy_vring(dev, (uint8_t *)dev->ring_dma.virt, qsize);

    status |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();
    transport_ack_irq(dev);

    uint32_t cap_lo = 0, cap_hi = 0;
    if (mupix_drv_pio_in32(sdk, VPCI_LEG_CONFIG, &cap_lo) < 0 ||
        mupix_drv_pio_in32(sdk, VPCI_LEG_CONFIG + 4u, &cap_hi) < 0)
        return -EIO;
    dev->sector_count = ((uint64_t)cap_hi << 32) | (uint64_t)cap_lo;

    return dev->sector_count > 0 ? 0 : -ENODEV;
}

static int init_virtio_pci_modern(vblk_dev_t *dev)
{
    mupix_drv_ctx_t *sdk = dev->sdk;
    uint16_t num_queues = 0, qmax = 0, notify_off = 0;
    uint32_t offered_lo = 0, offered_hi = 0;
    const uint32_t want_lo = (1u << VIRTIO_BLK_F_RO) | (1u << VIRTIO_BLK_F_FLUSH);

    if (sdk->info.mmio_size < VPCI_MOD_MIN_BAR_SIZE)
        return -ENODEV;
    if (mupix_drv_mmio_map(sdk) < 0)
        return -ENODEV;

    if (transport_reset(dev) < 0)
        return -EIO;

    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    status |= VIRTIO_STATUS_DRIVER;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();

    if (mupix_drv_mmio_read16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_NUM_QUEUES,
                              &num_queues) < 0 || num_queues == 0)
        return -ENODEV;

    if (mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DEV_FEAT_SEL, 0u) < 0 ||
        mupix_drv_mmio_read32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DEV_FEAT, &offered_lo) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DEV_FEAT_SEL, 1u) < 0 ||
        mupix_drv_mmio_read32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DEV_FEAT, &offered_hi) < 0)
        return -EIO;

    if (!(offered_hi & (1u << (VIRTIO_F_VERSION_1 - 32u))))
        return -ENODEV;

    if (mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DRV_FEAT_SEL, 0u) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DRV_FEAT,
                               offered_lo & want_lo) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DRV_FEAT_SEL, 1u) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_DRV_FEAT,
                               1u << (VIRTIO_F_VERSION_1 - 32u)) < 0)
        return -EIO;

    status |= VIRTIO_STATUS_FEATURES_OK;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();

    uint8_t check_st = 0;
    if (transport_read_status(dev, &check_st) < 0 ||
        !(check_st & VIRTIO_STATUS_FEATURES_OK))
        return -ENODEV;

    dev->read_only = (offered_lo & (1u << VIRTIO_BLK_F_RO)) != 0;
    dev->has_flush = (offered_lo & (1u << VIRTIO_BLK_F_FLUSH)) != 0;

    if (mupix_drv_mmio_write16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_SELECT, 0u) < 0 ||
        mupix_drv_mmio_read16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_SIZE, &qmax) < 0)
        return -EIO;
    if (qmax < 4u)
        return -ENODEV;

    uint32_t qnum = qmax < VBLK_PREFERRED_QSIZE ? (uint32_t)qmax : VBLK_PREFERRED_QSIZE;
    qnum = floor_pow2_u32(qnum);
    if (qnum < 4u)
        return -ENODEV;
    dev->qsize = (uint16_t)qnum;

    if (mupix_drv_mmio_write16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_SIZE,
                               dev->qsize) < 0)
        return -EIO;

    const int drc = alloc_common_dma(dev, 3u * VBLK_PAGE_SIZE);
    if (drc < 0)
        return drc;

    const uint64_t desc_pa = dev->ring_dma.phys;
    const uint64_t avail_pa = desc_pa + VBLK_PAGE_SIZE;
    const uint64_t used_pa = desc_pa + 2u * VBLK_PAGE_SIZE;

    dev->dma_programmed = 1;
    if (mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DESC_LO, (uint32_t)desc_pa) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DESC_HI, (uint32_t)(desc_pa >> 32)) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DRV_LO, (uint32_t)avail_pa) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DRV_HI, (uint32_t)(avail_pa >> 32)) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DEV_LO, (uint32_t)used_pa) < 0 ||
        mupix_drv_mmio_write32(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_DEV_HI, (uint32_t)(used_pa >> 32)) < 0)
        return -EIO;

    vblk_fence();
    if (mupix_drv_mmio_write16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_ENABLE, 1u) < 0)
        return -EIO;
    vblk_fence();

    if (mupix_drv_mmio_read16(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_Q_NOTIFY_OFF,
                              &notify_off) < 0)
        return -EIO;
    dev->pci_notify_off = notify_off;
    dev->pci_notify_mult = VPCI_MOD_NOTIFY_MULT;
    if ((size_t)VPCI_MOD_NOTIFY_BASE +
            (size_t)dev->pci_notify_off * (size_t)dev->pci_notify_mult + 2u >
        (size_t)sdk->info.mmio_size)
        return -ENODEV;

    bind_modern_vring(dev, (uint8_t *)dev->ring_dma.virt);

    status |= VIRTIO_STATUS_DRIVER_OK;
    if (transport_write_status(dev, status) < 0)
        return -EIO;
    vblk_fence();
    transport_ack_irq(dev);

    for (int tries = 0; tries < 4; tries++)
    {
        uint8_t g0 = 0, g1 = 0;
        uint32_t lo = 0, hi = 0;
        if (mupix_drv_mmio_read8(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_CFG_GEN, &g0) < 0 ||
            mupix_drv_mmio_read32(sdk, VPCI_MOD_DEVCFG_BASE, &lo) < 0 ||
            mupix_drv_mmio_read32(sdk, VPCI_MOD_DEVCFG_BASE + 4u, &hi) < 0 ||
            mupix_drv_mmio_read8(sdk, VPCI_MOD_COMMON_BASE + VPCI_COMMON_CFG_GEN, &g1) < 0)
            return -EIO;
        if (g0 == g1)
        {
            dev->sector_count = ((uint64_t)hi << 32) | (uint64_t)lo;
            break;
        }
    }

    return dev->sector_count > 0 ? 0 : -ENODEV;
}

/* ------------------------------------------------------------------ */
/* Public lifecycle & sector I/O                                       */
/* ------------------------------------------------------------------ */

int vblk_init(vblk_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    int rc = -ENODEV;

    if (!dev || !sdk || sdk->dev_fd < 0)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->sector_size = VBLK_SECTOR_SIZE;
    dev->use_irq = (sdk->info.irq != 0) ? 1u : 0u;
    init_dma_buf_empty(&dev->ring_dma);
    init_dma_buf_empty(&dev->req_dma);
    init_dma_buf_empty(&dev->bounce_dma);

    if (sdk->info.bus_type == DEVICE_BUS_VIRTIO_MMIO &&
        sdk->info.mmio_size >= VMMIO_CONFIG + 8u)
    {
        dev->transport = VBLK_TRANSPORT_MMIO;
        rc = init_virtio_mmio(dev);
    }
    else if (sdk->info.bus_type == DEVICE_BUS_PCI)
    {
        if (sdk->info.device_id == 0x1001u && sdk->info.io_size >= VPCI_LEG_CONFIG + 8u)
        {
            dev->transport = VBLK_TRANSPORT_PCI_LEGACY;
            rc = init_virtio_pci_legacy(dev);
        }
        else if (sdk->info.mmio_size >= VPCI_MOD_MIN_BAR_SIZE)
        {
            dev->transport = VBLK_TRANSPORT_PCI_MODERN;
            rc = init_virtio_pci_modern(dev);
        }
    }

    if (rc < 0)
    {
        vblk_shutdown(dev);
        return rc;
    }

    dev->last_used = 0;
    dev->initialized = 1;
    return 0;
}

void vblk_shutdown(vblk_dev_t *dev)
{
    if (!dev)
        return;

    /*
     * 1. Check whether the device capability is still active BEFORE touching
     *    hardware registers: if the kernel revoked or hot-unplugged the device,
     *    its MMIO PTEs are already unmapped and touching them would fault.
     */
    const int alive = (dev->sdk && mupix_drv_is_alive(dev->sdk));
    int reset_ok = 0;

    if (alive && dev->transport != VBLK_TRANSPORT_NONE)
    {
        if (dev->transport == VBLK_TRANSPORT_PCI_LEGACY || dev->sdk->mmio_mapped)
        {
            if (transport_reset(dev) == 0)
            {
                reset_ok = 1;
                dev->dma_programmed = 0;
            }
        }
    }

    /*
     * 2. DMA frames may be returned to the PMM ONLY if hardware was never
     *    programmed with DMA ring addresses OR hardware reset verified stop
     *    (status read back 0).  Never report dma_quiesce when reset failed!
     */
    const int had_dma = (dev->ring_dma.fd >= 0 || dev->req_dma.fd >= 0 ||
                         dev->bounce_dma.fd >= 0);
    const int safe_to_quiesce = alive && (!dev->dma_programmed || reset_ok);
    dev->dma_quiesced_ok = safe_to_quiesce ? 1u : 0u;

    if (safe_to_quiesce)
    {
        if (dev->sdk && dev->sdk->dev_fd >= 0 && had_dma)
            (void)mupix_drv_dma_quiesce(dev->sdk);
    }
    else if (had_dma && dev->sdk)
    {
        /*
         * Hardware DMA could NOT be confirmed stopped: release/close the claim
         * handle FIRST without quiescing so the kernel immediately quarantines
         * the device slot, and subsequent DMA handle closes keep all physical
         * frames pinned out of the PMM free list.
         */
        mupix_drv_release_unquiesced(dev->sdk);
    }

    /* 3. Unmap and close local DMA handles (returned to PMM only if quiesced). */
    if (dev->bounce_dma.fd >= 0 || dev->bounce_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->bounce_dma);
    if (dev->req_dma.fd >= 0 || dev->req_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->req_dma);
    if (dev->ring_dma.fd >= 0 || dev->ring_dma.virt)
        (void)mupix_drv_dma_free(dev->sdk, &dev->ring_dma);

    /* 4. Unmap MMIO window cleanly if still mapped. */
    if (dev->sdk && dev->sdk->mmio_mapped)
        (void)mupix_drv_mmio_unmap(dev->sdk);

    dev->initialized = 0;
    dev->transport = VBLK_TRANSPORT_NONE;
}

/*
 * Abort an uncompleted/timed-out request safely: mark the device faulted so no
 * subsequent request can overwrite an in-flight descriptor or header, and
 * immediately reset the device so delayed hardware cannot DMA into stale buffers.
 * If reset fails, dma_programmed remains 1 so vblk_shutdown() quarantines it.
 */
static void vblk_abort_faulted(vblk_dev_t *dev)
{
    dev->faulted = 1;
    dev->initialized = 0;
    dev->io_errors++;

    if (dev->sdk && mupix_drv_is_alive(dev->sdk) &&
        (dev->transport == VBLK_TRANSPORT_PCI_LEGACY || dev->sdk->mmio_mapped))
    {
        if (transport_reset(dev) == 0)
            dev->dma_programmed = 0;
    }
}

/* Issue one synchronous VirtIO Block request chain. */
static int vblk_submit_one(vblk_dev_t *dev, uint32_t type, uint64_t lba,
                           uint64_t data_pa, uint32_t data_bytes)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -ENODEV;

    dev->hdr->type = type;
    dev->hdr->reserved = 0;
    dev->hdr->sector = lba;
    *dev->status = 0xFFu;

    if (type == VIRTIO_BLK_T_FLUSH)
    {
        dev->desc[0].addr = dev->hdr_pa;
        dev->desc[0].len = (uint32_t)sizeof(vblk_req_hdr_t);
        dev->desc[0].flags = VIRTQ_DESC_F_NEXT;
        dev->desc[0].next = 1u;

        dev->desc[1].addr = dev->hdr_pa + (uint64_t)sizeof(vblk_req_hdr_t);
        dev->desc[1].len = 1u;
        dev->desc[1].flags = VIRTQ_DESC_F_WRITE;
        dev->desc[1].next = 0u;
    }
    else
    {
        if (data_pa == 0 || data_bytes == 0)
            return -EINVAL;

        dev->desc[0].addr = dev->hdr_pa;
        dev->desc[0].len = (uint32_t)sizeof(vblk_req_hdr_t);
        dev->desc[0].flags = VIRTQ_DESC_F_NEXT;
        dev->desc[0].next = 1u;

        dev->desc[1].addr = data_pa;
        dev->desc[1].len = data_bytes;
        dev->desc[1].flags = VIRTQ_DESC_F_NEXT |
                             (type == VIRTIO_BLK_T_OUT ? 0u : VIRTQ_DESC_F_WRITE);
        dev->desc[1].next = 2u;

        dev->desc[2].addr = dev->hdr_pa + (uint64_t)sizeof(vblk_req_hdr_t);
        dev->desc[2].len = 1u;
        dev->desc[2].flags = VIRTQ_DESC_F_WRITE;
        dev->desc[2].next = 0u;
    }

    const uint16_t mask = (uint16_t)(dev->qsize - 1u);
    const uint16_t idx = *dev->avail_idx;

    dev->avail_ring[idx & mask] = 0u;
    vblk_fence();
    __atomic_store_n(dev->avail_idx, (uint16_t)(idx + 1u), __ATOMIC_RELEASE);
    vblk_fence();

    /* Unmask the device IRQ before ringing the doorbell: an edge MSI that
     * arrives right after the notify must be latched, never lost. */
    vblk_irq_ack(dev);

    if (transport_notify_q0(dev) < 0)
    {
        vblk_abort_faulted(dev);
        return -EIO;
    }

    int completed = 0;
    for (uint32_t s = 0; s < VBLK_IO_FAST_SPINS; s++)
    {
        if (__atomic_load_n(dev->used_idx, __ATOMIC_ACQUIRE) != dev->last_used)
        {
            completed = 1;
            break;
        }
    }

    /* IRQ-assisted wait: the ring is re-checked before every bounded slice so
     * a completion that raced with the wait is never missed. */
    for (uint32_t w = 0; !completed && w < VBLK_MAX_IRQ_WAITS; w++)
    {
        if (__atomic_load_n(dev->used_idx, __ATOMIC_ACQUIRE) != dev->last_used)
        {
            completed = 1;
            break;
        }
        if (!vblk_irq_wait(dev) && !dev->use_irq)
            break;
    }

    /* Bounded polling fallback (also covers IRQ-less devices/transports). */
    uint32_t spins = 0;
    while (!completed && spins < VBLK_IO_POLL_LIMIT)
    {
        if (__atomic_load_n(dev->used_idx, __ATOMIC_ACQUIRE) != dev->last_used)
        {
            completed = 1;
            break;
        }
        spins++;
    }
    if (!completed)
    {
        /*
         * Timeout: NEVER leave an uncompleted descriptor in-flight for a future
         * request to overwrite.  Fault the device and reset hardware now.
         */
        vblk_abort_faulted(dev);
        return -ETIMEDOUT;
    }

    vblk_fence();
    const uint32_t used_id = dev->used_ring[dev->last_used & mask].id;
    dev->last_used++;
    vblk_irq_ack(dev);

    if (used_id != 0u)
    {
        vblk_abort_faulted(dev);
        return -EIO;
    }

    const uint8_t st = *dev->status;
    if (st != VIRTIO_BLK_S_OK)
    {
        dev->io_errors++;
        return st == VIRTIO_BLK_S_UNSUPP ? -ENOSYS : -EIO;
    }

    return 0;
}

static int validate_range(const vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
                          int is_write)
{
    if (!dev || !dev->initialized)
        return -ENODEV;
    if (is_write && dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;
    return 0;
}

int vblk_read_phys(vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
                   uint64_t data_pa)
{
    const int vrc = validate_range(dev, lba, sectors, 0);
    if (vrc < 0)
        return vrc;
    if (sectors == 0)
        return 0;
    if (data_pa == 0)
        return -EINVAL;

    while (sectors > 0)
    {
        const uint32_t chunk = sectors > VBLK_BOUNCE_SECTORS
                                   ? VBLK_BOUNCE_SECTORS
                                   : sectors;
        const uint32_t bytes = chunk << 9;
        const int rc = vblk_submit_one(dev, VIRTIO_BLK_T_IN, lba, data_pa, bytes);
        if (rc < 0)
            return rc;
        lba += chunk;
        data_pa += bytes;
        sectors -= chunk;
    }

    dev->reads_ok++;
    return 0;
}

int vblk_write_phys(vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
                    uint64_t data_pa)
{
    const int vrc = validate_range(dev, lba, sectors, 1);
    if (vrc < 0)
        return vrc;
    if (sectors == 0)
        return 0;
    if (data_pa == 0)
        return -EINVAL;

    while (sectors > 0)
    {
        const uint32_t chunk = sectors > VBLK_BOUNCE_SECTORS
                                   ? VBLK_BOUNCE_SECTORS
                                   : sectors;
        const uint32_t bytes = chunk << 9;
        const int rc = vblk_submit_one(dev, VIRTIO_BLK_T_OUT, lba, data_pa, bytes);
        if (rc < 0)
            return rc;
        lba += chunk;
        data_pa += bytes;
        sectors -= chunk;
    }

    dev->writes_ok++;
    return 0;
}

int vblk_read(vblk_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst)
{
    const int vrc = validate_range(dev, lba, sectors, 0);
    if (vrc < 0)
        return vrc;
    if (sectors == 0)
        return 0;
    if (!dst)
        return -EINVAL;

    uint8_t *out = (uint8_t *)dst;
    while (sectors > 0)
    {
        const uint32_t chunk = sectors > VBLK_BOUNCE_SECTORS
                                   ? VBLK_BOUNCE_SECTORS
                                   : sectors;
        const uint32_t bytes = chunk << 9;
        const int rc = vblk_submit_one(dev, VIRTIO_BLK_T_IN, lba,
                                       dev->bounce_dma.phys, bytes);
        if (rc < 0)
            return rc;
        memcpy(out, dev->bounce_dma.virt, bytes);
        out += bytes;
        lba += chunk;
        sectors -= chunk;
    }

    dev->reads_ok++;
    return 0;
}

int vblk_write(vblk_dev_t *dev, uint64_t lba, uint32_t sectors, const void *src)
{
    const int vrc = validate_range(dev, lba, sectors, 1);
    if (vrc < 0)
        return vrc;
    if (sectors == 0)
        return 0;
    if (!src)
        return -EINVAL;

    const uint8_t *in = (const uint8_t *)src;
    while (sectors > 0)
    {
        const uint32_t chunk = sectors > VBLK_BOUNCE_SECTORS
                                   ? VBLK_BOUNCE_SECTORS
                                   : sectors;
        const uint32_t bytes = chunk << 9;
        memcpy(dev->bounce_dma.virt, in, bytes);
        const int rc = vblk_submit_one(dev, VIRTIO_BLK_T_OUT, lba,
                                       dev->bounce_dma.phys, bytes);
        if (rc < 0)
            return rc;
        in += bytes;
        lba += chunk;
        sectors -= chunk;
    }

    dev->writes_ok++;
    return 0;
}

int vblk_flush(vblk_dev_t *dev)
{
    if (!dev || !dev->initialized)
        return -ENODEV;
    if (!dev->has_flush)
        return 0;
    return vblk_submit_one(dev, VIRTIO_BLK_T_FLUSH, 0u, 0u, 0u);
}
