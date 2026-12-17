// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio_gpu.h>
#include <arch/virtio_pci.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/virtio.h>
#include <kernel/virtio_gpu.h>
#include <kernel/virtio_pci.h>
#include <stdbool.h>
#include <string.h>

static virtio_pci_dev_t vpci;
static bool probed;

static void gpu_notify(void *ctx, virtio_queue_t *q)
{
    virtio_pci_notify_queue((virtio_pci_dev_t *)ctx, q);
}

static void gpu_ack(void *ctx)
{
    virtio_pci_ack_interrupt((virtio_pci_dev_t *)ctx);
}

int virtio_gpu_probe(void)
{
    memset(&vpci, 0, sizeof(vpci));
    probed = false;

    if (virtio_pci_probe(VIRTIO_ID_GPU, &vpci) != VIRTIO_PCI_OK)
        return -1;

    probed = true;
    device_desc_t desc = {
        .name = "virtio-gpu",
        .kind = DEVICE_KIND_GPU,
        .mmio_base = (phys_addr_t)vpci.mmio_phys,
        .mmio_size = (size_t)vpci.mmio_size,
        .irq = vpci.irq_line,
    };
    (void)device_register(&desc);
    return 0;
}

int virtio_gpu_init(void)
{
    virtio_gpu_transport_t transport;

    if (!probed)
        return -1;
    if (virtio_pci_init(&vpci, 0, 0) != VIRTIO_PCI_OK)
        return -1;

    memset(&transport, 0, sizeof(transport));
    transport.ctx = &vpci;
    transport.queue = &vpci.queue;
    transport.notify = gpu_notify;
    transport.ack = gpu_ack;
    return virtio_gpu_init_transport(&transport);
}
