#include <arch/virtio_net.h>

#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/spinlock.h>
#include <arch/virtio.h>
#include <arch/virtio_pci.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/fdt.h>
#include <kernel/net.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * virtio-net (device id 1) with two split virtqueues:
 *
 *   queue 0  RX  16 pre-posted single-descriptor buffers of 2048 bytes,
 *                each device-writable (VIRTQ_DESC_F_WRITE).  Buffer i is
 *                descriptor i; after the device consumes one, the used
 *                entry names it, the frame is handed to the net stack and
 *                the same descriptor is put back on the available ring.
 *   queue 1  TX  the caller's frame is copied into a device-owned buffer
 *                (the caller's buffer need not stay valid), one
 *                descriptor per send, and the used entry is awaited
 *                before the buffer is reused.
 *
 * Both paths are polled and bounded; interrupts would need the PLIC and
 * are a later task.  The net stack's ARP/ping waits keep calling
 * net_poll(), so a "blocking" receive is a bounded loop in the stack, not
 * a sleep inside the driver.
 *
 * Only VIRTIO_NET_F_MAC is negotiated.  MRG_RXBUF is deliberately not
 * accepted (one buffer per packet keeps RX trivial); the virtio header
 * length is then 12 bytes on a modern (VIRTIO_F_VERSION_1) device and 10
 * on a legacy one, matching QEMU: a version-1 device always lays out
 * struct virtio_net_hdr_mrg_rxbuf, a legacy device only does so when
 * MRG_RXBUF was negotiated.
 */

#define VIRTIO_NET_F_MAC 5u

#define NET_RX_BUFS   16u
#define NET_TX_BUFS   4u
#define NET_BUF_SIZE  2048u

/* Bounded polling: a wedged device is an error, never a hang. */
#define NET_POLL_LIMIT 10000000u

typedef struct virtio_net_dev
{
    netdev_t net;

    bool use_pci;
    bool pci_probed;
    bool ready;
    bool tx_broken;

    virtio_mmio_t mmio;
    virtio_pci_dev_t pci;
    virtio_queue_t rxq;
    virtio_queue_t txq;

    uint8_t *rx_buf[NET_RX_BUFS];
    uint64_t rx_pa[NET_RX_BUFS];
    uint8_t *tx_buf[NET_TX_BUFS];
    uint64_t tx_pa[NET_TX_BUFS];
    uint16_t tx_next;

    uint32_t hdr_len; /* virtio-net header before each frame */
    spinlock_t tx_lock;
} virtio_net_dev_t;

static virtio_net_dev_t vnet;

/* ------------------------------------------------------------------ */
/* Transport wrappers                                                  */
/* ------------------------------------------------------------------ */

static void vnet_notify(virtio_queue_t *q)
{
    if (vnet.use_pci)
        virtio_pci_notify_queue(&vnet.pci, q);
    else
        virtio_mmio_notify_queue(&vnet.mmio, q->index);
}

static void vnet_ack_interrupt(void)
{
    if (vnet.use_pci)
        virtio_pci_ack_interrupt(&vnet.pci);
    else
        virtio_mmio_ack_interrupt(&vnet.mmio);
}

static int vnet_wait_used(virtio_queue_t *q, uint32_t poll_limit,
                          uint32_t *id_out, uint32_t *len_out)
{
    for (uint32_t i = 0; i < poll_limit; i++)
    {
        if (virtio_queue_pop_used(q, id_out, len_out))
        {
            vnet_ack_interrupt();
            return 0;
        }
        cpu_relax();
    }
    return -1;
}

static uint32_t vnet_features_lo(void)
{
    return vnet.use_pci ? vnet.pci.features_lo : vnet.mmio.features_lo;
}

static uint32_t vnet_features_hi(void)
{
    return vnet.use_pci ? vnet.pci.features_hi : vnet.mmio.features_hi;
}

/* ------------------------------------------------------------------ */
/* Buffers and queues                                                  */
/* ------------------------------------------------------------------ */

static int vnet_alloc_buffers(void)
{
    for (uint32_t i = 0; i < NET_RX_BUFS; i++)
    {
        vnet.rx_pa[i] = (uint64_t)pmm_alloc();
        if (!vnet.rx_pa[i])
            return -1;
        vnet.rx_buf[i] = DIRECT_MAP(vnet.rx_pa[i]);
        memset(vnet.rx_buf[i], 0, NET_BUF_SIZE);
    }

    for (uint32_t i = 0; i < NET_TX_BUFS; i++)
    {
        vnet.tx_pa[i] = (uint64_t)pmm_alloc();
        if (!vnet.tx_pa[i])
            return -1;
        vnet.tx_buf[i] = DIRECT_MAP(vnet.tx_pa[i]);
        memset(vnet.tx_buf[i], 0, NET_BUF_SIZE);
    }
    return 0;
}

/* Hand every RX buffer to the device as a single writable descriptor. */
static void vnet_rx_post_all(void)
{
    for (uint16_t i = 0; i < NET_RX_BUFS; i++)
    {
        vnet.rxq.desc[i].addr = vnet.rx_pa[i];
        vnet.rxq.desc[i].len = NET_BUF_SIZE;
        vnet.rxq.desc[i].flags = VIRTQ_DESC_F_WRITE;
        vnet.rxq.desc[i].next = 0;
    }
    for (uint16_t i = 0; i < NET_RX_BUFS; i++)
        virtio_queue_add_avail(&vnet.rxq, i);
    vnet_notify(&vnet.rxq);
}

/* ------------------------------------------------------------------ */
/* netdev callbacks                                                    */
/* ------------------------------------------------------------------ */

static int vnet_poll(netdev_t *net)
{
    virtio_net_dev_t *dev = net->driver_data;
    int count = 0;
    uint32_t id, len;

    if (!dev->ready)
        return 0;

    /* One pass over the RX ring at most: the device can only have
     * consumed descriptors we posted. */
    for (uint32_t budget = 0; budget < NET_RX_BUFS; budget++)
    {
        if (!virtio_queue_pop_used(&dev->rxq, &id, &len))
            break;

        if (id < NET_RX_BUFS)
        {
            if (len >= dev->hdr_len && len <= NET_BUF_SIZE)
            {
                net_receive(net, dev->rx_buf[id] + dev->hdr_len,
                            len - dev->hdr_len);
                count++;
            }
            else
            {
                net->stats.rx_dropped++;
            }
            /* Re-post the same descriptor for the next packet. */
            virtio_queue_add_avail(&dev->rxq, (uint16_t)id);
            vnet_notify(&dev->rxq);
        }
        else
        {
            net->stats.rx_dropped++;
        }
    }

    vnet_ack_interrupt();
    return count;
}

static int vnet_send(netdev_t *net, const void *frame, size_t len)
{
    virtio_net_dev_t *dev = net->driver_data;
    uint32_t irq, id = 0, used_len = 0;
    uint16_t slot;
    int rc = -1;

    if (!dev->ready || dev->tx_broken || !frame || len == 0 ||
        len + dev->hdr_len > NET_BUF_SIZE)
        return -1;

    spin_lock_irqsave(&dev->tx_lock, &irq);
    if (dev->tx_broken)
        goto out;

    slot = dev->tx_next;
    /* The device expects the virtio-net header in front of the frame;
     * all-zero means "no offloads", and the frame is unmodified. */
    memset(dev->tx_buf[slot], 0, dev->hdr_len);
    memcpy(dev->tx_buf[slot] + dev->hdr_len, frame, len);

    dev->txq.desc[slot].addr = dev->tx_pa[slot];
    dev->txq.desc[slot].len = (uint32_t)(dev->hdr_len + len);
    dev->txq.desc[slot].flags = 0; /* device reads the frame */
    dev->txq.desc[slot].next = 0;

    virtio_queue_add_avail(&dev->txq, slot);
    vnet_notify(&dev->txq);

    if (vnet_wait_used(&dev->txq, NET_POLL_LIMIT, &id, &used_len) != 0 ||
        id != slot)
    {
        /* The device may still own the descriptor: never reuse it. */
        dev->tx_broken = true;
        goto out;
    }
    (void)used_len;

    dev->tx_next = (uint16_t)((slot + 1) % NET_TX_BUFS);
    rc = 0;

out:
    spin_unlock_irqrestore(&dev->tx_lock, irq);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Console helpers                                                     */
/* ------------------------------------------------------------------ */

static void put_hex2(uint8_t v)
{
    static const char hex[] = "0123456789abcdef";

    console_putc(hex[v >> 4]);
    console_putc(hex[v & 0x0f]);
}

static void put_mac(const uint8_t mac[NET_MAC_LEN])
{
    for (int i = 0; i < NET_MAC_LEN; i++)
    {
        if (i)
            console_putc(':');
        put_hex2(mac[i]);
    }
}

static void put_ip(uint32_t ip)
{
    console_putdec((ip >> 24) & 0xffu);
    console_putc('.');
    console_putdec((ip >> 16) & 0xffu);
    console_putc('.');
    console_putdec((ip >> 8) & 0xffu);
    console_putc('.');
    console_putdec(ip & 0xffu);
}

/* ------------------------------------------------------------------ */
/* Probe / init                                                        */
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
    memset(&vnet, 0, sizeof(vnet));
    vnet.tx_lock = (spinlock_t)SPINLOCK_INIT;

    if (virtio_pci_probe(VIRTIO_ID_NET, &vnet.pci) == VIRTIO_PCI_OK)
    {
        vnet.use_pci = true;
        vnet.pci_probed = true;

        /* Publish the device's MMIO BAR as /devices/virtio-net. */
        (void)vnet_publish((uint64_t)vnet.pci.mmio_phys,
                           (uint64_t)vnet.pci.mmio_size, vnet.pci.irq_line);
        return 0;
    }
    return -1;
}

/*
 * Scan every virtio-mmio slot: publish each network window (the kernel
 * driver takes the first, ring-3 servers the rest) and point vnet.mmio at
 * the first one.  Returns 0 when at least one net device exists.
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
                vnet.mmio = probe;
            (void)vnet_publish(base, size, 0);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

static void vnet_read_mac(uint8_t mac[NET_MAC_LEN])
{
    uint32_t w0, w1;

    if (vnet.use_pci)
    {
        w0 = virtio_pci_config_read32(&vnet.pci, 0);
        w1 = virtio_pci_config_read16(&vnet.pci, 4);
    }
    else
    {
        w0 = virtio_mmio_config_read32(&vnet.mmio, 0);
        w1 = virtio_mmio_config_read32(&vnet.mmio, 4);
    }

    mac[0] = (uint8_t)w0;
    mac[1] = (uint8_t)(w0 >> 8);
    mac[2] = (uint8_t)(w0 >> 16);
    mac[3] = (uint8_t)(w0 >> 24);
    mac[4] = (uint8_t)w1;
    mac[5] = (uint8_t)(w1 >> 8);
}

int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    static const uint8_t default_mac[NET_MAC_LEN] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01
    };
    uint8_t mac[NET_MAC_LEN];
    int rc;

    /*
     * Publish every virtio-mmio net window even when the kernel itself
     * drives a PCI NIC: the extra windows are for ring-3 network servers.
     */
    const int have_mmio = vnet_find_mmio() == 0;

    if (!vnet.pci_probed)
    {
        if (!have_mmio)
        {
            console_puts("[--] net: no network device\n");
            return 0;
        }
        vnet.use_pci = false;
    }

    if (vnet.use_pci)
        rc = virtio_pci_init_begin(&vnet.pci, 1u << VIRTIO_NET_F_MAC, 0);
    else
        rc = virtio_mmio_init_begin(&vnet.mmio, 1u << VIRTIO_NET_F_MAC, 0);

    if (rc != 0)
    {
        console_puts("[--] net: virtio-net feature negotiation failed\n");
        return 0;
    }

    /*
     * A modern device always uses the 12-byte header (num_buffers is part
     * of struct virtio_net_hdr_mrg_rxbuf); a legacy device uses 10 bytes
     * unless MRG_RXBUF was negotiated, which this driver never does.
     */
    vnet.hdr_len = (vnet_features_hi() &
                    (1u << (VIRTIO_F_VERSION_1 - 32)))
                       ? 12u
                       : 10u;

    if (vnet_features_lo() & (1u << VIRTIO_NET_F_MAC))
    {
        vnet_read_mac(mac);
    }
    else
    {
        /* No MAC in config space: locally administered default. */
        memcpy(mac, default_mac, NET_MAC_LEN);
    }

    if (vnet.use_pci)
        rc = virtio_pci_setup_queue(&vnet.pci, 0, &vnet.rxq);
    else
        rc = virtio_mmio_setup_queue(&vnet.mmio, 0, &vnet.rxq);
    if (rc != 0)
    {
        console_puts("[--] net: RX queue setup failed\n");
        return 0;
    }

    if (vnet.use_pci)
        rc = virtio_pci_setup_queue(&vnet.pci, 1, &vnet.txq);
    else
        rc = virtio_mmio_setup_queue(&vnet.mmio, 1, &vnet.txq);
    if (rc != 0)
    {
        console_puts("[--] net: TX queue setup failed\n");
        return 0;
    }

    if (vnet.use_pci)
        rc = virtio_pci_init_complete(&vnet.pci);
    else
        rc = virtio_mmio_init_complete(&vnet.mmio);
    if (rc != 0)
    {
        console_puts("[--] net: virtio-net setup failed\n");
        return 0;
    }

    if (vnet_alloc_buffers() != 0)
    {
        console_puts("[--] net: no memory for the virtqueue buffers\n");
        return 0;
    }

    vnet.net.name = "eth0";
    memcpy(vnet.net.mac, mac, NET_MAC_LEN);
    vnet.net.ip = ip;
    vnet.net.netmask = netmask;
    vnet.net.gateway = gateway;
    vnet.net.send = vnet_send;
    vnet.net.poll = vnet_poll;
    vnet.net.driver_data = &vnet;

    if (net_register(&vnet.net) != 0)
    {
        console_puts("[--] net: netdev registration failed\n");
        return 0;
    }

    vnet.ready = true;
    vnet_rx_post_all();

    console_puts("[OK] net: virtio-net ");
    put_mac(mac);
    console_puts(" ip ");
    put_ip(ip);
    console_puts("/");
    console_putdec(__builtin_popcount(netmask));
    console_puts(" gw ");
    put_ip(gateway);
    console_puts(vnet.use_pci ? " (virtio-pci)\n" : " (virtio-mmio)\n");
    return 1;
}
