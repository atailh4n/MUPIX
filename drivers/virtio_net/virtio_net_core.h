// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/virtio_net/virtio_net_core.h - Standalone VirtIO-Net driver core
 * built exclusively on the MUPIX Driver SDK (MUPIX 0.9-D).
 *
 * Supports:
 *   - VirtIO-MMIO (v1 legacy & v2 modern) on riscv64
 *   - VirtIO-PCI modern MMIO (real PCI capability walk via SYS_DEVICE_PCI_READ)
 *   - VirtIO-PCI transitional/legacy PIO (BAR0 fallback)
 *
 * Uses strictly public Driver SDK headers (<mupix_driver.h>, <net_v2_ipc.h>),
 * zero private kernel headers, and zero 64-bit integer divisions.
 */
#ifndef _MUPIX_VIRTIO_NET_CORE_H
#define _MUPIX_VIRTIO_NET_CORE_H

#include <mupix_driver.h>
#include <net_v2_ipc.h>
#include <stddef.h>
#include <stdint.h>

#define VNET_RX_BUFS     16u
#define VNET_TX_BUFS     4u
#define VNET_BUF_SIZE    2048u

typedef enum vnet_transport
{
    VNET_TRANSPORT_NONE = 0,
    VNET_TRANSPORT_MMIO = 1,
    VNET_TRANSPORT_PCI_LEGACY = 2,
    VNET_TRANSPORT_PCI_MODERN = 3
} vnet_transport_t;

typedef struct vnet_virtq_desc
{
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vnet_virtq_desc_t;

typedef struct vnet_virtq_used_elem
{
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vnet_virtq_used_elem_t;

typedef struct vnet_queue
{
    uint16_t index;
    uint16_t qsize;
    uint16_t last_used;
    size_t   notify_mmio_off; /* PCI modern notify register offset inside MMIO BAR */

    mupix_drv_dma_buf_t ring_dma;

    vnet_virtq_desc_t               *desc;
    volatile uint16_t               *avail_flags;
    volatile uint16_t               *avail_idx;
    volatile uint16_t               *avail_ring;
    volatile uint16_t               *used_flags;
    volatile uint16_t               *used_idx;
    volatile vnet_virtq_used_elem_t *used_ring;
} vnet_queue_t;

typedef struct vnet_pci_caps
{
    uint8_t  bar;
    uint32_t common_off;
    uint32_t common_len;
    uint32_t notify_off;
    uint32_t notify_len;
    uint32_t notify_mult;
    uint32_t isr_off;
    uint32_t isr_len;
    uint32_t devcfg_off;
    uint32_t devcfg_len;
} vnet_pci_caps_t;

typedef struct vnet_dev
{
    mupix_drv_ctx_t *sdk;
    vnet_transport_t transport;
    uint32_t         mmio_version; /* 1 or 2 for VNET_TRANSPORT_MMIO */
    uint32_t         hdr_len;      /* 10 (legacy) or 12 (modern) */
    uint32_t         features_lo;

    vnet_pci_caps_t  pci_caps;

    vnet_queue_t     rxq;
    vnet_queue_t     txq;
    uint16_t         rx_count;
    uint16_t         tx_count;
    uint16_t         tx_next;

    mupix_drv_dma_buf_t rx_buf_dma;
    mupix_drv_dma_buf_t tx_buf_dma;

    uint8_t          mac[6];
    uint8_t          ready;
    uint8_t          faulted;
    uint8_t          dma_quiesced_ok;
    uint8_t          use_irq;      /* 1 while IRQ-assisted waits work */
    uint8_t          irq_misses;   /* consecutive empty IRQ slices */
    uint32_t         irq_events;   /* consumed interrupts (stats) */
} vnet_dev_t;

const char *vnet_transport_name(vnet_transport_t t);

/* Probe transport, negotiate features, set up RX/TX queues, post RX buffers. */
int vnet_init(vnet_dev_t *dev, mupix_drv_ctx_t *sdk);

/* Reset device, quiesce DMA iff reset succeeded, and release DMA buffers. */
void vnet_shutdown(vnet_dev_t *dev);

/* Query live NET_V2_FLAG_* status bits. */
uint32_t vnet_query_flags(vnet_dev_t *dev);

/* Transmit one raw Ethernet II frame (14..1518 bytes). Returns 0 or -errno. */
int vnet_send_frame(vnet_dev_t *dev, const uint8_t *frame, size_t len);

/* Non-blocking receive of one Ethernet II frame. Returns 0, -EAGAIN, or -errno. */
int vnet_recv_frame(vnet_dev_t *dev, uint8_t *buf, size_t cap, size_t *len_out);

/* Optional promiscuous toggle (returns 0 or -ENOTSUP). */
int vnet_set_promisc(vnet_dev_t *dev, int enable);

#endif /* _MUPIX_VIRTIO_NET_CORE_H */
