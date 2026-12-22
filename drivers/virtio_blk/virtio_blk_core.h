// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_VIRTIO_BLK_CORE_H
#define MUPIX_DRV_VIRTIO_BLK_CORE_H

/*
 * drivers/virtio_blk/virtio_blk_core.h - Portable, per-instance VirtIO Block
 * engine built strictly on the public MUPIX Driver SDK (<mupix_driver.h>).
 *
 * Zero kernel headers, zero global mutable state: multiple driver instances
 * run concurrently with completely isolated queues, DMA rings, and lifecycles.
 *
 * Supported transports (auto-selected from mupix_drv_ctx_t::info):
 *   - VirtIO-MMIO v2 (modern) and v1 (legacy)  (riscv64 virt, virtual test bus)
 *   - VirtIO-PCI transitional legacy I/O BAR0  (i386 / amd64 virtio-blk-pci)
 *   - VirtIO-PCI modern MMIO BAR4              (amd64 / riscv64 modern PCI)
 */

#include <mupix_driver.h>
#include <stddef.h>
#include <stdint.h>

#define VBLK_SECTOR_SIZE    512u
#define VBLK_BOUNCE_SECTORS 64u
#define VBLK_BOUNCE_BYTES   (VBLK_BOUNCE_SECTORS * VBLK_SECTOR_SIZE) /* 32 KiB */

typedef enum vblk_transport
{
    VBLK_TRANSPORT_NONE       = 0,
    VBLK_TRANSPORT_MMIO       = 1,
    VBLK_TRANSPORT_PCI_LEGACY = 2,
    VBLK_TRANSPORT_PCI_MODERN = 3,
} vblk_transport_t;

typedef struct vblk_virtq_desc
{
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vblk_virtq_desc_t;

typedef struct vblk_virtq_used_elem
{
    uint32_t id;
    uint32_t len;
} vblk_virtq_used_elem_t;

typedef struct vblk_req_hdr
{
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} vblk_req_hdr_t;

typedef struct vblk_dev
{
    mupix_drv_ctx_t       *sdk;
    vblk_transport_t       transport;
    uint32_t               mmio_version; /* 1 or 2 for VBLK_TRANSPORT_MMIO */
    uint16_t               pci_notify_off;
    uint32_t               pci_notify_mult;

    uint16_t               qsize;
    uint16_t               last_used;
    vblk_virtq_desc_t     *desc;
    volatile uint16_t     *avail_flags;
    volatile uint16_t     *avail_idx;
    volatile uint16_t     *avail_ring;
    volatile uint16_t     *used_flags;
    volatile uint16_t     *used_idx;
    volatile vblk_virtq_used_elem_t *used_ring;

    vblk_req_hdr_t        *hdr;
    volatile uint8_t      *status;
    uint64_t               hdr_pa;

    mupix_drv_dma_buf_t    ring_dma;
    mupix_drv_dma_buf_t    req_dma;
    mupix_drv_dma_buf_t    bounce_dma;

    uint64_t               sector_count;
    uint32_t               sector_size;
    uint8_t                read_only;
    uint8_t                has_flush;
    uint8_t                initialized;
    uint8_t                dma_programmed;  /* 1 once hardware knows ring PAs */
    uint8_t                dma_quiesced_ok; /* 1 only if reset/quiesce verified */
    uint8_t                faulted;         /* 1 after I/O timeout or ring fault */
    uint8_t                use_irq;         /* 1 while IRQ waits work */
    uint8_t                irq_misses;      /* consecutive empty IRQ slices */

    uint32_t               irq_events;      /* consumed interrupts (stats) */

    uint64_t               reads_ok;
    uint64_t               writes_ok;
    uint64_t               io_errors;
} vblk_dev_t;

/*
 * Probe transport, reset device, negotiate features, allocate DMA rings/bounce
 * buffers via Driver SDK, and bring the VirtIO Block queue online.
 * On any failure, automatically resets hardware, quiesces/frees DMA, unmaps
 * MMIO, and returns a negative errno (-ENODEV, -ENOMEM, -EIO, -EINVAL).
 */
int vblk_init(vblk_dev_t *dev, mupix_drv_ctx_t *sdk);

/* Zero-copy physical DMA sector transfers (for client DMA capabilities). */
int vblk_read_phys(vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
                   uint64_t data_pa);
int vblk_write_phys(vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
                    uint64_t data_pa);

/* Bounce-buffered transfers (works for plain SHM or arbitrary user memory). */
int vblk_read(vblk_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst);
int vblk_write(vblk_dev_t *dev, uint64_t lba, uint32_t sectors,
               const void *src);

/* Flush volatile write cache (issues VIRTIO_BLK_T_FLUSH when negotiated). */
int vblk_flush(vblk_dev_t *dev);

/*
 * Safe teardown: reset VirtIO device (stops all DMA), call
 * mupix_drv_dma_quiesce(), free all DMA buffers, and unmap MMIO.
 * Idempotent.
 */
void vblk_shutdown(vblk_dev_t *dev);

/* Human-readable transport name for diagnostics. */
const char *vblk_transport_name(vblk_transport_t t);

#endif /* MUPIX_DRV_VIRTIO_BLK_CORE_H */
