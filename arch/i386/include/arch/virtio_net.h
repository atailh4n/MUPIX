/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_VIRTIO_NET_H
#define ARCH_I386_VIRTIO_NET_H

#include <stdint.h>

/*
 * virtio-net on i386, over the shared modern virtio-pci transport
 * (kernel/virtio/virtio_pci.c).
 *
 * The IP configuration is not supplied by any firmware interface: QEMU's
 * user-mode network has no way to push it to the guest, so the boot code
 * passes the addresses (QEMU's documented defaults 10.0.2.15/24, gateway
 * 10.0.2.2, DNS 10.0.2.3).  The MAC address comes from the device's
 * configuration space when VIRTIO_NET_F_MAC is offered; otherwise the
 * locally administered default 02:00:00:00:00:01 is used.
 *
 * Bring-up order mirrors riscv64:
 *   virtio_net_probe()  finds the PCI function and maps its BARs into the
 *                       device MMIO window (after mmio_init());
 *   virtio_net_init()   after the PMM: handshake, queues, buffers,
 *                       netdev registration, one status line.
 */

/* Probe for a virtio-net PCI function (maps its BARs).  Returns 0 when one
 * was found, -1 otherwise. */
int virtio_net_probe(void);

/*
 * Bring up the virtio-net device, configure @ip/@netmask/@gateway (host
 * order), register the netdev and print one status line.  Returns the
 * number of devices brought up (0 or 1).
 */
int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway);

#endif /* ARCH_I386_VIRTIO_NET_H */
