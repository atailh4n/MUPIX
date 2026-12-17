// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/virtio_net.h>

#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <kernel/console.h>
#include <kernel/net.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * Shared virtio-net core (see kernel/virtio_net.h).
 *
 * Two split virtqueues:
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
 * Both paths are polled and bounded; PCI interrupts are not wired in this
 * bring-up.  The net stack's ARP/ping waits keep calling net_poll(), so a
 * "blocking" receive is a bounded loop in the stack, not a sleep inside
 * the driver.
 *
 * The transport supplies notify/ack/config-read callbacks and the two
 * already-set-up queues; nothing here knows whether the device is on
 * virtio-pci or virtio-mmio.
 */

#define NET_RX_BUFS   16u
#define NET_TX_BUFS   4u
#define NET_BUF_SIZE  2048u

/* Bounded polling: a wedged device is an error, never a hang. */
#define NET_POLL_LIMIT 10000000u

typedef struct virtio_net_dev
{
    netdev_t net;
    virtio_net_transport_t tp;

    bool ready;
    bool tx_broken;

    virtio_queue_t *rxq;
    virtio_queue_t *txq;

    uint8_t *rx_buf[NET_RX_BUFS];
    uint64_t rx_pa[NET_RX_BUFS];
    uint8_t *tx_buf[NET_TX_BUFS];
    uint64_t tx_pa[NET_TX_BUFS];
    uint16_t tx_next;

    uint32_t hdr_len; /* virtio-net header before each frame */
    spinlock_t rx_lock;
    spinlock_t tx_lock;
} virtio_net_dev_t;

static virtio_net_dev_t vnet;

/* ------------------------------------------------------------------ */
/* Transport wrappers                                                  */
/* ------------------------------------------------------------------ */

static void vnet_notify(virtio_queue_t *q)
{
    vnet.tp.notify(vnet.tp.ctx, q);
}

static void vnet_ack_interrupt(void)
{
    if (vnet.tp.ack)
        vnet.tp.ack(vnet.tp.ctx);
}

static uint32_t vnet_config_read(uint32_t off, uint8_t width)
{
    return vnet.tp.read_config(vnet.tp.ctx, off, width);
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
        vnet.rx_buf[i] = phys_to_virt(vnet.rx_pa[i]);
        memset(vnet.rx_buf[i], 0, NET_BUF_SIZE);
    }

    for (uint32_t i = 0; i < NET_TX_BUFS; i++)
    {
        vnet.tx_pa[i] = (uint64_t)pmm_alloc();
        if (!vnet.tx_pa[i])
            return -1;
        vnet.tx_buf[i] = phys_to_virt(vnet.tx_pa[i]);
        memset(vnet.tx_buf[i], 0, NET_BUF_SIZE);
    }
    return 0;
}

/* Hand every RX buffer to the device as a single writable descriptor. */
static void vnet_rx_post_all(void)
{
    for (uint16_t i = 0; i < NET_RX_BUFS; i++)
    {
        vnet.rxq->desc[i].addr = vnet.rx_pa[i];
        vnet.rxq->desc[i].len = NET_BUF_SIZE;
        vnet.rxq->desc[i].flags = VIRTQ_DESC_F_WRITE;
        vnet.rxq->desc[i].next = 0;
    }
    for (uint16_t i = 0; i < NET_RX_BUFS; i++)
        virtio_queue_add_avail(vnet.rxq, i);
    vnet_notify(vnet.rxq);
}

/* ------------------------------------------------------------------ */
/* netdev callbacks                                                    */
/* ------------------------------------------------------------------ */

static int vnet_poll(netdev_t *net)
{
    virtio_net_dev_t *dev = net->driver_data;
    uint8_t frame_copy[NET_BUF_SIZE];
    int count = 0;

    if (!dev->ready)
        return 0;

    /*
     * One pass over the RX ring at most.  Hold rx_lock ONLY while popping
     * the used descriptor, copying the payload out, and re-posting the
     * descriptor; drop rx_lock before invoking net_receive() so re-entrant
     * polling or concurrent TX cannot deadlock.
     */
    for (uint32_t budget = 0; budget < NET_RX_BUFS; budget++)
    {
        uint32_t id = 0, len = 0;
        size_t frame_len = 0;
        int have_frame = 0;

        spin_lock(&dev->rx_lock);
        if (!virtio_queue_pop_used(dev->rxq, &id, &len))
        {
            spin_unlock(&dev->rx_lock);
            break;
        }

        if (id < NET_RX_BUFS)
        {
            if (len >= dev->hdr_len && len <= NET_BUF_SIZE)
            {
                frame_len = len - dev->hdr_len;
                if (frame_len > 0)
                {
                    memcpy(frame_copy, dev->rx_buf[id] + dev->hdr_len,
                           frame_len);
                    have_frame = 1;
                }
            }
            else
            {
                net->stats.rx_dropped++;
            }
            /* Re-post the same descriptor for the next packet. */
            virtio_queue_add_avail(dev->rxq, (uint16_t)id);
            vnet_notify(dev->rxq);
        }
        else
        {
            net->stats.rx_dropped++;
        }
        spin_unlock(&dev->rx_lock);

        if (have_frame)
        {
            net_receive(net, frame_copy, frame_len);
            count++;
        }
    }

    vnet_ack_interrupt();
    return count;
}

static int vnet_send(netdev_t *net, const void *frame, size_t len)
{
    virtio_net_dev_t *dev = net->driver_data;
    uint32_t id = 0, used_len = 0;
    uint16_t slot;
    int rc = -1;

    if (!dev->ready || dev->tx_broken || !frame || len == 0 ||
        len + dev->hdr_len > NET_BUF_SIZE)
        return -1;

    /*
     * Never called from an IRQ handler: use a plain spin_lock() so the
     * bounded completion poll does not disable timer interrupts.
     */
    spin_lock(&dev->tx_lock);
    if (dev->tx_broken)
        goto out;

    slot = dev->tx_next;
    /* The device expects the virtio-net header in front of the frame;
     * all-zero means "no offloads", and the frame is unmodified. */
    memset(dev->tx_buf[slot], 0, dev->hdr_len);
    memcpy(dev->tx_buf[slot] + dev->hdr_len, frame, len);

    dev->txq->desc[slot].addr = dev->tx_pa[slot];
    dev->txq->desc[slot].len = (uint32_t)(dev->hdr_len + len);
    dev->txq->desc[slot].flags = 0; /* device reads the frame */
    dev->txq->desc[slot].next = 0;

    virtio_queue_add_avail(dev->txq, slot);
    vnet_notify(dev->txq);

    if (vnet_wait_used(dev->txq, NET_POLL_LIMIT, &id, &used_len) != 0 ||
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
    spin_unlock(&dev->tx_lock);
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
/* Init                                                                */
/* ------------------------------------------------------------------ */

static void vnet_read_mac(uint8_t mac[NET_MAC_LEN])
{
    uint32_t w0 = vnet_config_read(0, VIRTIO_NET_CFG_32);
    uint32_t w1 = vnet_config_read(4, VIRTIO_NET_CFG_16);

    mac[0] = (uint8_t)w0;
    mac[1] = (uint8_t)(w0 >> 8);
    mac[2] = (uint8_t)(w0 >> 16);
    mac[3] = (uint8_t)(w0 >> 24);
    mac[4] = (uint8_t)w1;
    mac[5] = (uint8_t)(w1 >> 8);
}

int virtio_net_init_transport(const virtio_net_transport_t *transport,
                              uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    static const uint8_t default_mac[NET_MAC_LEN] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01
    };
    uint8_t mac[NET_MAC_LEN];

    if (!transport || !transport->notify || !transport->read_config ||
        !transport->rxq || !transport->txq)
    {
        console_puts("[--] net: incomplete virtio transport\n");
        return 0;
    }

    memset(&vnet, 0, sizeof(vnet));
    vnet.tp = *transport;
    vnet.rxq = transport->rxq;
    vnet.txq = transport->txq;
    vnet.rx_lock = (spinlock_t)SPINLOCK_INIT;
    vnet.tx_lock = (spinlock_t)SPINLOCK_INIT;

    /*
     * A modern device always uses the 12-byte header (num_buffers is part
     * of struct virtio_net_hdr_mrg_rxbuf); a legacy device uses 10 bytes
     * unless MRG_RXBUF was negotiated, which this driver never does.
     */
    vnet.hdr_len = (vnet.tp.features_hi & (1u << (VIRTIO_F_VERSION_1 - 32)))
                       ? 12u
                       : 10u;

    if (vnet.tp.features_lo & (1u << VIRTIO_NET_F_MAC))
        vnet_read_mac(mac);
    else
        memcpy(mac, default_mac, NET_MAC_LEN);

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
    console_puts(" (");
    console_puts(vnet.tp.name ? vnet.tp.name : "virtio");
    console_puts(")\n");
    return 1;
}
