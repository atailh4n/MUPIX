/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VIRTIO_NET_H
#define KERNEL_VIRTIO_NET_H

#include <stdint.h>

#include <kernel/virtio.h>

/*
 * Transport-independent virtio-net driver core.
 *
 * The split-virtqueue protocol of a virtio-net device (RX/TX descriptor
 * setup, virtio-net header handling, MAC read, the netdev_t callbacks and
 * the bounded used-ring waits) is identical over every transport.  The
 * architecture driver owns device discovery and the transport handshake
 * (virtio-pci on i386, virtio-mmio and/or virtio-pci on riscv64), then
 * instantiates this core with the small transport description below.
 *
 * Only VIRTIO_NET_F_MAC is negotiated.  MRG_RXBUF is deliberately not
 * accepted (one buffer per packet keeps RX trivial); the virtio header
 * length is then 12 bytes on a modern (VIRTIO_F_VERSION_1) device and 10
 * on a legacy one, matching QEMU: a version-1 device always lays out
 * struct virtio_net_hdr_mrg_rxbuf, a legacy device only does so when
 * MRG_RXBUF was negotiated.
 */

/* Feature bit the driver asks the transport to negotiate. */
#define VIRTIO_NET_F_MAC 5u

/* Widths for read_config: device config is byte-addressable, but the
 * transports expose 32-bit registers at most. */
#define VIRTIO_NET_CFG_8  1u
#define VIRTIO_NET_CFG_16 2u
#define VIRTIO_NET_CFG_32 4u

/*
 * One instantiated transport, supplied by the arch driver after its
 * handshake and queue setup:
 *
 *   notify        kick the device for one queue
 *   read_config   device-specific config read (MAC at offset 0); width is
 *                 1, 2 or 4, and a transport with only 32-bit registers
 *                 emulates the narrower widths
 *   ack           acknowledge the device interrupt
 *   features      negotiated feature words (from the transport)
 *   rxq/txq       the two queues, already set up
 *   name          transport name printed in the status line
 */
typedef struct virtio_net_transport
{
    void *ctx;

    void (*notify)(void *ctx, virtio_queue_t *q);
    uint32_t (*read_config)(void *ctx, uint32_t off, uint8_t width);
    void (*ack)(void *ctx);

    uint32_t features_lo;
    uint32_t features_hi;

    virtio_queue_t *rxq;
    virtio_queue_t *txq;

    const char *name;
} virtio_net_transport_t;

/*
 * virtio_net_init_transport - Bring up the netdev on an initialized transport
 *
 * Fills the RX ring with pre-posted buffers, allocates the TX buffers,
 * reads the MAC from device config (or uses the locally administered
 * default), registers the netdev and prints one status line.
 *
 * Returns 1 when the device is up, 0 when it cannot be used (a "[--]"
 * line is printed and the boot continues).
 */
int virtio_net_init_transport(const virtio_net_transport_t *transport,
                              uint32_t ip, uint32_t netmask, uint32_t gateway);

#endif /* KERNEL_VIRTIO_NET_H */
