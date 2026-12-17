/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VIRTIO_NET_H
#define ARCH_VIRTIO_NET_H

#include <stdint.h>

/*
 * virtio-net on riscv64, over virtio-mmio and/or modern virtio-pci.
 *
 * The IP configuration is not in the device tree: QEMU's user-mode network
 * has no way to push it to the guest, so the boot code passes the addresses
 * (from the DTB bootargs "ip=..." when present, otherwise QEMU's documented
 * defaults 10.0.2.15/24, gateway 10.0.2.2).  The MAC address comes from the
 * device's configuration space when VIRTIO_NET_F_MAC is offered; otherwise
 * the locally administered default 02:00:00:00:00:01 is used.
 *
 * Bring-up order mirrors virtio-gpu:
 *   virtio_net_probe()  before pmm_init(): finds a PCI function and maps
 *                       its BARs (paging_map_mmio() limit);
 *   virtio_net_init()   after the PMM: handshake, queues, buffers,
 *                       netdev registration.
 */

/* Probe for a virtio-net PCI function (maps its BARs).  Returns 0 when one
 * was found, -1 otherwise.  Always call it before pmm_init(). */
int virtio_net_probe(void);

/*
 * Bring up the first virtio-net device (PCI if probe() found one, else the
 * first virtio-mmio slot with device id 1), configure @ip/@netmask/
 * @gateway (host order), register the netdev and print one status line.
 * Returns the number of devices brought up (0 or 1).
 */
int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway);

#endif /* ARCH_VIRTIO_NET_H */
