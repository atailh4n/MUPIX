// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio_gpu.h>

#include <arch/console.h>
#include <arch/virtio_pci.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <virtio/virtio.h>
#include <kernel/virtio_gpu.h>
#include <kernel/virtio_pci.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-gpu on i386: device discovery and the virtio-pci transport
 * instance.  The control queue protocol (display info, 2D resource,
 * backing, scanout, transfer + flush) is shared in kernel/gpu/virtio_gpu.c;
 * this file only finds the PCI function, maps its BARs into the device
 * MMIO window, publishes the device window, runs the transport handshake
 * and hands the control queue to the shared core.
 *
 * The framebuffer is ordinary RAM allocated by the shared core from the
 * PMM, not a hardware framebuffer BAR: the host reads it through
 * TRANSFER_TO_HOST_2D + RESOURCE_FLUSH, which arch_fb_flush (in
 * arch/i386/kernel/fb.c) forwards to the driver.
 */

static virtio_pci_dev_t vpci;
static bool probed;

static void put_hex(uint64_t value, uint32_t digits)
{
    static const char hex[] = "0123456789abcdef";

    for (uint32_t i = digits; i > 0; i--)
        console_putc(hex[(value >> ((i - 1) * 4)) & 0xfu]);
}

/* ------------------------------------------------------------------ */
/* Transport callbacks for the shared core                             */
/* ------------------------------------------------------------------ */

static void gpu_notify(void *ctx, virtio_queue_t *q)
{
    virtio_pci_notify_queue((virtio_pci_dev_t *)ctx, q);
}

static void gpu_ack(void *ctx)
{
    virtio_pci_ack_interrupt((virtio_pci_dev_t *)ctx);
}

/* ------------------------------------------------------------------ */
/* Probe / init                                                        */
/* ------------------------------------------------------------------ */

int virtio_gpu_probe(void)
{
    int rc;

    memset(&vpci, 0, sizeof(vpci));
    probed = false;

    rc = virtio_pci_probe(VIRTIO_ID_GPU, &vpci);
    if (rc == VIRTIO_PCI_NODEV)
    {
        console_puts("[--] gpu: no virtio-gpu device\n");
        return -1;
    }
    if (rc != VIRTIO_PCI_OK)
    {
        /* Present but not a usable modern device (e.g. legacy-only). */
        console_puts("[--] gpu: no usable modern virtio capability\n");
        return -1;
    }

    /* Publish the device's MMIO BAR as /devices/virtio-gpu. */
    {
        device_desc_t desc = {
            .name = "virtio-gpu",
            .kind = DEVICE_KIND_GPU,
            .bus_type = DEVICE_BUS_PCI,
            .vendor_id = vpci.pci.vendor,
            .device_id = vpci.pci.device,
            .class_code = ((uint32_t)vpci.pci.class_code << 16) |
                          ((uint32_t)vpci.pci.subclass << 8) |
                          (uint32_t)vpci.pci.prog_if,
            .bus_addr = device_pci_addr(0, vpci.pci.bus, vpci.pci.slot,
                                        vpci.pci.func),
            .mmio_base = (phys_addr_t)vpci.mmio_phys,
            .mmio_size = (size_t)vpci.mmio_size,
            .irq = vpci.irq_line,
        };

        if (device_register_kernel(&desc) < 0)
            return -1;
        probed = true;
    }

    console_puts("[GPU] virtio-pci ");
    put_hex(vpci.pci.bus, 2);
    console_putc(':');
    put_hex(vpci.pci.slot, 2);
    console_putc('.');
    put_hex(vpci.pci.func, 1);
    console_puts(" 1af4:");
    put_hex(vpci.pci.device, 4);
    console_puts(" irq line ");
    put_hex(vpci.irq_line, 2);
    console_puts(" (polled)\n");
    return 0;
}

int virtio_gpu_init(void)
{
    virtio_gpu_transport_t transport;

    if (!probed)
        return -1;

    if (virtio_pci_init(&vpci, 0, 0) != VIRTIO_PCI_OK)
    {
        console_puts("[--] gpu: virtio-pci setup failed\n");
        return -1;
    }

    memset(&transport, 0, sizeof(transport));
    transport.ctx = &vpci;
    transport.queue = &vpci.queue;
    transport.notify = gpu_notify;
    transport.ack = gpu_ack;

    return virtio_gpu_init_transport(&transport);
}
