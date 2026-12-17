// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio_net.h>

#include <arch/console.h>
#include <arch/virtio_pci.h>
#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/virtio.h>
#include <kernel/virtio_net.h>
#include <kernel/virtio_pci.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-net on i386: device discovery and the virtio-pci transport
 * instance.  The ring protocol itself (RX/TX descriptors, virtio-net
 * header, MAC read, netdev callbacks, bounded waits) is shared in
 * kernel/virtio/virtio_net.c; this file only finds the PCI function,
 * publishes its window as a device object, runs the transport handshake
 * and hands the two queues to the shared core.
 */

static virtio_pci_dev_t vpci;
static virtio_queue_t rxq;
static virtio_queue_t txq;
static bool probed;

/* ------------------------------------------------------------------ */
/* Transport callbacks for the shared core                             */
/* ------------------------------------------------------------------ */

static void vnet_notify(void *ctx, virtio_queue_t *q)
{
    virtio_pci_notify_queue((virtio_pci_dev_t *)ctx, q);
}

static uint32_t vnet_read_config(void *ctx, uint32_t off, uint8_t width)
{
    virtio_pci_dev_t *dev = ctx;

    switch (width)
    {
    case VIRTIO_NET_CFG_8:
        return virtio_pci_config_read8(dev, off);
    case VIRTIO_NET_CFG_16:
        return virtio_pci_config_read16(dev, off);
    default:
        return virtio_pci_config_read32(dev, off);
    }
}

static void vnet_ack(void *ctx)
{
    virtio_pci_ack_interrupt((virtio_pci_dev_t *)ctx);
}

/* ------------------------------------------------------------------ */
/* Probe / init                                                        */
/* ------------------------------------------------------------------ */

int virtio_net_probe(void)
{
    memset(&vpci, 0, sizeof(vpci));
    memset(&rxq, 0, sizeof(rxq));
    memset(&txq, 0, sizeof(txq));
    probed = false;

    if (virtio_pci_probe(VIRTIO_ID_NET, &vpci) != VIRTIO_PCI_OK)
        return -1;

    probed = true;

    /* Publish the device's MMIO BAR as /devices/virtio-net. */
    {
        device_desc_t desc = {
            .name = "virtio-net",
            .kind = DEVICE_KIND_NET,
            .mmio_base = (phys_addr_t)vpci.mmio_phys,
            .mmio_size = (size_t)vpci.mmio_size,
            .irq = vpci.irq_line,
        };

        (void)device_register(&desc);
    }
    return 0;
}

int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    virtio_net_transport_t transport;

    if (!probed)
    {
        console_puts("[--] net: no network device\n");
        return 0;
    }

    /*
     * NIC ownership policy (kernel/include/kernel/config.h): the device
     * object is already published above; with the kernel driver off the
     * ring-3 network server gets the NIC instead.
     */
    if (!CONFIG_KERNEL_NET)
    {
        console_puts("[--] net: kernel driver off; NIC left for netsrv\n");
        return 0;
    }

    if (virtio_pci_init_begin(&vpci, 1u << VIRTIO_NET_F_MAC, 0) !=
        VIRTIO_PCI_OK)
    {
        console_puts("[--] net: virtio-net feature negotiation failed\n");
        return 0;
    }

    if (virtio_pci_setup_queue(&vpci, 0, &rxq) != VIRTIO_PCI_OK)
    {
        console_puts("[--] net: RX queue setup failed\n");
        return 0;
    }

    if (virtio_pci_setup_queue(&vpci, 1, &txq) != VIRTIO_PCI_OK)
    {
        console_puts("[--] net: TX queue setup failed\n");
        return 0;
    }

    if (virtio_pci_init_complete(&vpci) != VIRTIO_PCI_OK)
    {
        console_puts("[--] net: virtio-net setup failed\n");
        return 0;
    }

    memset(&transport, 0, sizeof(transport));
    transport.ctx = &vpci;
    transport.notify = vnet_notify;
    transport.read_config = vnet_read_config;
    transport.ack = vnet_ack;
    transport.features_lo = vpci.features_lo;
    transport.features_hi = vpci.features_hi;
    transport.rxq = &rxq;
    transport.txq = &txq;
    transport.name = "virtio-pci";

    return virtio_net_init_transport(&transport, ip, netmask, gateway);
}
