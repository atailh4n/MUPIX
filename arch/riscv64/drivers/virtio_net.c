// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio_net.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/virtio.h>
#include <arch/virtio_pci.h>
#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/fdt.h>
#include <kernel/virtio.h>
#include <kernel/virtio_net.h>
#include <kernel/virtio_pci.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-net on riscv64: device discovery over virtio-mmio and/or
 * virtio-pci, plus the transport instance for the shared ring protocol
 * (kernel/virtio/virtio_net.c).
 *
 * The kernel driver uses the PCI function when one exists, otherwise the
 * first virtio-mmio net slot.  Every net window found (PCI BAR or MMIO
 * slot) is published as a device object for ring-3 network servers; the
 * first MMIO window is the one the kernel drives when there is no PCI
 * device.
 */

static virtio_mmio_t vmmio;
static virtio_pci_dev_t vpci;
static virtio_queue_t rxq;
static virtio_queue_t txq;
static bool use_pci;
static bool pci_probed;

/* ------------------------------------------------------------------ */
/* Transport callbacks for the shared core                             */
/* ------------------------------------------------------------------ */

static void vnet_notify(void *ctx, virtio_queue_t *q)
{
    (void)ctx;

    if (use_pci)
        virtio_pci_notify_queue(&vpci, q);
    else
        virtio_mmio_notify_queue(&vmmio, q->index);
}

static uint32_t vnet_read_config(void *ctx, uint32_t off, uint8_t width)
{
    (void)ctx;

    if (use_pci)
    {
        switch (width)
        {
        case VIRTIO_NET_CFG_8:
            return virtio_pci_config_read8(&vpci, off);
        case VIRTIO_NET_CFG_16:
            return virtio_pci_config_read16(&vpci, off);
        default:
            return virtio_pci_config_read32(&vpci, off);
        }
    }

    /* virtio-mmio only has 32-bit registers: narrower reads are extracted
     * from the containing word. */
    {
        const uint32_t shift = (off & 0x3u) * 8;
        const uint32_t value =
            virtio_mmio_config_read32(&vmmio, off & ~0x3u);

        if (width == VIRTIO_NET_CFG_8)
            return (value >> shift) & 0xffu;
        if (width == VIRTIO_NET_CFG_16)
            return (value >> shift) & 0xffffu;
        return value;
    }
}

static void vnet_ack(void *ctx)
{
    (void)ctx;

    if (use_pci)
        virtio_pci_ack_interrupt(&vpci);
    else
        virtio_mmio_ack_interrupt(&vmmio);
}

/* ------------------------------------------------------------------ */
/* Device discovery                                                    */
/* ------------------------------------------------------------------ */

/*
 * Device-object names for the network windows, in discovery order:
 * /devices/virtio-net, /devices/virtio-net1, ...  The first window is the
 * one the kernel driver itself uses; the others exist for ring-3 network
 * servers (user/netsrv), which prefer the second so the kernel stack keeps
 * working in the same boot.
 */
static const char *const vnet_device_names[] = {
    "virtio-net", "virtio-net1", "virtio-net2", "virtio-net3"
};
static unsigned vnet_device_name_next;

/* Publish one net window; returns 0 when it got a name. */
static int vnet_publish(uint64_t base, uint64_t size, uint32_t irq)
{
    device_desc_t desc;

    if (vnet_device_name_next >=
        sizeof(vnet_device_names) / sizeof(vnet_device_names[0]))
        return -1;

    desc.name = vnet_device_names[vnet_device_name_next];
    desc.kind = DEVICE_KIND_NET;
    desc.mmio_base = (phys_addr_t)base;
    desc.mmio_size = (size_t)size;
    desc.io_base = 0;
    desc.io_size = 0;
    desc.irq = irq;

    if (device_register(&desc) != 0)
        return -1;
    vnet_device_name_next++;
    return 0;
}

int virtio_net_probe(void)
{
    pci_probed = false;
    use_pci = false;
    memset(&vpci, 0, sizeof(vpci));

    if (virtio_pci_probe(VIRTIO_ID_NET, &vpci) == VIRTIO_PCI_OK)
    {
        use_pci = true;
        pci_probed = true;

        /* Publish the device's MMIO BAR as /devices/virtio-net. */
        (void)vnet_publish((uint64_t)vpci.mmio_phys,
                           (uint64_t)vpci.mmio_size, vpci.irq_line);
        return 0;
    }
    return -1;
}

/*
 * Scan every virtio-mmio slot: publish each network window (the kernel
 * driver takes the first, ring-3 servers the rest) and point vmmio at the
 * first one.  Returns 0 when at least one net device exists.
 */
static int vnet_find_mmio(void)
{
    uint32_t soc, node, len, addr_cells, size_cells;
    int found = 0;

    fdt_cells(&addr_cells, &size_cells);
    if (fdt_find_path("/soc", &soc) != 0)
        return -1;

    for (int rc = fdt_first_child(soc, &node); rc == 0;
         rc = fdt_next_sibling(node, &node))
    {
        const void *reg;

        if (!fdt_node_compatible(node, "virtio,mmio"))
            continue;
        reg = fdt_get_prop(node, "reg", &len);
        if (!reg || len < (addr_cells + size_cells) * 4)
            continue;

        for (uint32_t i = 0; i + addr_cells + size_cells <= len / 4;
             i += addr_cells + size_cells)
        {
            const uint64_t base = fdt_read_cells(reg, i, addr_cells);
            const uint64_t size =
                fdt_read_cells(reg, i + addr_cells, size_cells);
            virtio_mmio_t probe;

            if (virtio_mmio_probe(&probe, base) != VIRTIO_MMIO_OK)
                continue;
            if (probe.device_id != VIRTIO_ID_NET)
                continue;
            if (!found)
                vmmio = probe;
            (void)vnet_publish(base, size, 0);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    virtio_net_transport_t transport;
    int rc;

    /*
     * Publish every virtio-mmio net window even when the kernel itself
     * drives a PCI NIC: the extra windows are for ring-3 network servers.
     */
    const int have_mmio = vnet_find_mmio() == 0;

    /*
     * NIC ownership policy (kernel/include/kernel/config.h): with the
     * kernel driver compiled out (CONFIG_KERNEL_NET=0, the riscv64
     * default) the device objects above are all the kernel does - the
     * ring-3 network server owns the NIC.  Driving it here as well would
     * reset the device under the server (the observed "no usable
     * virtio-net device").
     */
    if (!CONFIG_KERNEL_NET)
    {
        if (pci_probed || have_mmio)
            console_puts("[--] net: kernel driver off; NIC left for netsrv\n");
        else
            console_puts("[--] net: no network device\n");
        return 0;
    }

    if (!pci_probed)
    {
        if (!have_mmio)
        {
            console_puts("[--] net: no network device\n");
            return 0;
        }
        use_pci = false;
    }

    if (use_pci)
        rc = virtio_pci_init_begin(&vpci, 1u << VIRTIO_NET_F_MAC, 0);
    else
        rc = virtio_mmio_init_begin(&vmmio, 1u << VIRTIO_NET_F_MAC, 0);

    if (rc != 0)
    {
        console_puts("[--] net: virtio-net feature negotiation failed\n");
        return 0;
    }

    if (use_pci)
        rc = virtio_pci_setup_queue(&vpci, 0, &rxq);
    else
        rc = virtio_mmio_setup_queue(&vmmio, 0, &rxq);
    if (rc != 0)
    {
        console_puts("[--] net: RX queue setup failed\n");
        return 0;
    }

    if (use_pci)
        rc = virtio_pci_setup_queue(&vpci, 1, &txq);
    else
        rc = virtio_mmio_setup_queue(&vmmio, 1, &txq);
    if (rc != 0)
    {
        console_puts("[--] net: TX queue setup failed\n");
        return 0;
    }

    if (use_pci)
        rc = virtio_pci_init_complete(&vpci);
    else
        rc = virtio_mmio_init_complete(&vmmio);
    if (rc != 0)
    {
        console_puts("[--] net: virtio-net setup failed\n");
        return 0;
    }

    memset(&transport, 0, sizeof(transport));
    transport.ctx = NULL;
    transport.notify = vnet_notify;
    transport.read_config = vnet_read_config;
    transport.ack = vnet_ack;
    transport.features_lo =
        use_pci ? vpci.features_lo : vmmio.features_lo;
    transport.features_hi =
        use_pci ? vpci.features_hi : vmmio.features_hi;
    transport.rxq = &rxq;
    transport.txq = &txq;
    transport.name = use_pci ? "virtio-pci" : "virtio-mmio";

    return virtio_net_init_transport(&transport, ip, netmask, gateway);
}
