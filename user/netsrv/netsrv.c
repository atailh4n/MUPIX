// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/netsrv/netsrv.c - the user-space network server.
 *
 * USAGE: netsrv <endpoint-fd> [ready-fd]
 *
 * Owns a virtio-net device capability (/devices/virtio-net...) and the IPv4
 * stack.  The stack is the real kernel/net C sources, compiled unchanged
 * into this process (they are arch-free C): Ethernet, ARP, IPv4, ICMP, UDP,
 * TCP and DNS.
 * Only the device transport is new: it drives the virtio-net queues from
 * ring 3 over the MMIO window, with DMA buffers whose physical addresses the
 * device can use.
 *
 * PROTOCOL: libc/include/net_ipc.h (sdk/ABI.md 6.9).  The shell starts this
 * server like consrv/blksrv/fssrv; the server publishes its endpoint as
 * /services/net and clients discover it by name.  Requests carry one shared
 * page for data; the replies are four ordinary endpoint words.
 *
 * DEVICE CHOICE: there is ONE NIC and ONE driver (see
 * kernel/include/kernel/config.h).  On riscv64 the kernel gives the NIC up
 * (CONFIG_KERNEL_NET=0 by default) and publishes every virtio-mmio net
 * window under /devices/virtio-net, virtio-net1, ...; this server prefers
 * the second one when both exist (a build that keeps the kernel driver
 * working beside us) and falls back to /devices/virtio-net, which in the
 * default configuration is the only NIC and therefore ours.
 *
 * i386: the virtio-net transport there is virtio-pci, and finding the
 * virtio capability structures needs PCI configuration space (ports
 * 0xCF8/0xCFC).  User space has no PCI config capability, only the mapped
 * MMIO BAR, so the server cannot drive the device.  It prints one line
 * and exits cleanly; the kernel network stack remains the fallback.
 *
 * THE DMA LAYOUT: one dma_create region (64 KiB) holds everything the
 * device touches.  dma_phys() gives its physical base, so every descriptor
 * address is base + offset:
 *
 *   0x0000  RX desc table (16 * 16 B)          \
 *   0x0100  RX available ring                  |  one legacy-compatible
 *   0x1000  RX used ring                       /  2-page queue region
 *   0x2000  TX desc table                     \
 *   0x2100  TX available ring                 |  (same shape)
 *   0x3000  TX used ring                      /
 *   0x4000  RX packet buffers (16 * 2048)
 *   0xC000  TX packet buffers (4 * 2048)
 *
 * The ring helpers (descriptor/available/used publishing and fences) are
 * the shared kernel/virtio.h code; the MMIO register access is this file's
 * own, because the kernel's virtio-mmio transport allocates its rings from
 * the PMM and reaches them through the kernel direct map, while here the
 * rings come from a DMA capability mapped into the process.
 */
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <net_ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <kernel/net.h>
#include <kernel/virtio.h>

/* ------------------------------------------------------------------ */
/* virtio-mmio register map (virtio spec 4.2.2)                        */
/* ------------------------------------------------------------------ */

#define VIRTIO_MMIO_MAGIC_VALUE        0x000
#define VIRTIO_MMIO_VERSION            0x004
#define VIRTIO_MMIO_DEVICE_ID          0x008
#define VIRTIO_MMIO_VENDOR_ID          0x00c
#define VIRTIO_MMIO_DEVICE_FEATURES    0x010
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIRTIO_MMIO_DRIVER_FEATURES    0x020
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIRTIO_MMIO_GUEST_PAGE_SIZE    0x028
#define VIRTIO_MMIO_QUEUE_SEL          0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX      0x034
#define VIRTIO_MMIO_QUEUE_NUM          0x038
#define VIRTIO_MMIO_QUEUE_ALIGN        0x03c
#define VIRTIO_MMIO_QUEUE_PFN          0x040
#define VIRTIO_MMIO_QUEUE_READY        0x044
#define VIRTIO_MMIO_QUEUE_NOTIFY       0x050
#define VIRTIO_MMIO_INTERRUPT_STATUS   0x060
#define VIRTIO_MMIO_INTERRUPT_ACK      0x064
#define VIRTIO_MMIO_STATUS             0x070
#define VIRTIO_MMIO_QUEUE_DESC_LOW     0x080
#define VIRTIO_MMIO_QUEUE_DESC_HIGH    0x084
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW   0x090
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH  0x094
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW   0x0a0
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH  0x0a4
#define VIRTIO_MMIO_CONFIG_GENERATION  0x0fc
#define VIRTIO_MMIO_CONFIG            0x100

#define VIRTIO_MMIO_MAGIC 0x74726976u /* "virt" */

#define VIRTIO_STATUS_ACKNOWLEDGE 1u
#define VIRTIO_STATUS_DRIVER      2u
#define VIRTIO_STATUS_DRIVER_OK   4u
#define VIRTIO_STATUS_FEATURES_OK 8u

#define VIRTIO_F_VERSION_1 32u
#define VIRTIO_NET_F_MAC   5u

/* Bounded polling: a wedged device is an error, never a hang. */
#define NET_POLL_LIMIT 10000000u

/* ------------------------------------------------------------------ */
/* DMA layout                                                          */
/* ------------------------------------------------------------------ */

#define NET_QUEUE_SIZE 16u
#define NET_RX_BUFS    16u
#define NET_TX_BUFS    4u
#define NET_BUF_SIZE   2048u

#define NET_DMA_SIZE    0x10000u /* 64 KiB, one DMA region */
#define RX_RING_OFF     0x0000u
#define TX_RING_OFF     0x2000u
#define RX_BUF_OFF      0x4000u
#define TX_BUF_OFF      0xC000u
#define RING_AVAIL_OFF  0x0100u /* right after a 16-entry desc table */
#define RING_USED_OFF   0x1000u /* legacy QueueAlign */

typedef struct net_transport
{
    netdev_t net;

    volatile uint32_t *regs;
    uint32_t version;
    uint32_t hdr_len;
    int ready;
    int tx_broken;

    virtio_queue_t rxq;
    virtio_queue_t txq;
    uint16_t tx_next;

    uint8_t *ring;    /* mapped DMA region */
    uint64_t ring_pa; /* its physical base */
    int ring_fd;
} net_transport_t;

static net_transport_t g_net;

/* ------------------------------------------------------------------ */
/* Time and randomness for the stack                                   */
/* ------------------------------------------------------------------ */

/*
 * The stack asks net_ticks() for deadlines, time_monotonic_ns() for the
 * ping RTT and random_u32() for DNS ids / TCP sequence numbers.  In ring 3
 * the clock is a syscall, so its value is cached for a few calls: a poll
 * loop calls net_ticks() once per iteration and a syscall there would make
 * every timeout thousands of times slower.  The cache refreshes every 64
 * calls, so deadlines still advance during a wait.
 */
static uint64_t g_sec;
static uint64_t g_nsec;
static unsigned g_clock_age = 64;

static void clock_refresh(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        g_sec = (uint64_t)ts.tv_sec;
        g_nsec = (uint64_t)ts.tv_nsec;
    }
    g_clock_age = 1;
}

static void clock_maybe(void)
{
    if (g_clock_age < 64)
        g_clock_age++;
    else
        clock_refresh();
}

uint64_t time_monotonic_ns(void)
{
    /* Only the ping RTT uses the nanosecond clock: read it fresh.  The
     * tick source below is the one called from the poll loops. */
    clock_refresh();
    return g_sec * 1000000000ull + g_nsec;
}

/* 100 Hz ticks.  The nanosecond field is reduced in 32 bits so the i386
 * build never needs a 64-bit division helper. */
static uint64_t server_ticks(void)
{
    clock_maybe();
    return g_sec * 100u + (uint64_t)((uint32_t)g_nsec / 10000000u);
}

uint32_t random_u32(void)
{
    uint32_t v = 0;

    if (getrandom(&v, sizeof(v)) != (int)sizeof(v))
    {
        static uint32_t state = 0x9e3779b9u;

        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        v = state;
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* Small output helpers (this printf has no width specifiers)           */
/* ------------------------------------------------------------------ */

static void print_ip(uint32_t ip)
{
    printf("%d.%d.%d.%d", (int)((ip >> 24) & 0xffu), (int)((ip >> 16) & 0xffu),
           (int)((ip >> 8) & 0xffu), (int)(ip & 0xffu));
}

static void print_mac(const uint8_t mac[NET_MAC_LEN])
{
    static const char hex[] = "0123456789abcdef";

    for (int i = 0; i < NET_MAC_LEN; i++)
    {
        if (i)
            printf(":");
        printf("%c%c", hex[mac[i] >> 4], hex[mac[i] & 0xfu]);
    }
}

/* ------------------------------------------------------------------ */
/* MMIO access                                                         */
/* ------------------------------------------------------------------ */

static uint32_t reg_read(net_transport_t *t, uint32_t off)
{
    return t->regs[off / 4];
}

static void reg_write(net_transport_t *t, uint32_t off, uint32_t value)
{
    t->regs[off / 4] = value;
}

static void reg_write64(net_transport_t *t, uint32_t off_lo, uint32_t off_hi,
                        uint64_t value)
{
    reg_write(t, off_lo, (uint32_t)value);
    reg_write(t, off_hi, (uint32_t)(value >> 32));
}

static void fence_full(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static void spin_relax(void)
{
    __asm__ volatile("" ::: "memory");
}

static void ack_interrupt(net_transport_t *t)
{
    const uint32_t pending = reg_read(t, VIRTIO_MMIO_INTERRUPT_STATUS);

    if (pending)
        reg_write(t, VIRTIO_MMIO_INTERRUPT_ACK, pending);
}

static void notify_queue(net_transport_t *t, uint16_t index)
{
    reg_write(t, VIRTIO_MMIO_QUEUE_NOTIFY, index);
}

/* ------------------------------------------------------------------ */
/* Virtqueues in the DMA region                                        */
/* ------------------------------------------------------------------ */

static void queue_bind(virtio_queue_t *q, uint16_t size, uint8_t *base,
                       uint64_t pa, uint16_t index)
{
    q->size = size;
    q->index = index;
    q->notify_off = 0;
    q->desc_pa = pa;
    q->avail_pa = pa + RING_AVAIL_OFF;
    q->used_pa = pa + RING_USED_OFF;
    q->desc = (virtio_desc_t *)base;
    q->avail_flags = (volatile uint16_t *)(base + RING_AVAIL_OFF);
    q->avail_idx = (volatile uint16_t *)(base + RING_AVAIL_OFF + 2);
    q->avail_ring = (volatile uint16_t *)(base + RING_AVAIL_OFF + 4);
    q->used_flags = (volatile uint16_t *)(base + RING_USED_OFF);
    q->used_idx = (volatile uint16_t *)(base + RING_USED_OFF + 2);
    q->used_ring = (volatile virtio_used_elem_t *)(base + RING_USED_OFF + 4);
    q->last_used = 0;
}

/*
 * Queue setup, both MMIO versions.  The rings live at @off inside the DMA
 * region; the layout above is deliberately compatible with the legacy
 * QueuePFN form (desc, avail right after it, used one 4 KiB page later).
 */
static int setup_queue(net_transport_t *t, uint16_t index, virtio_queue_t *q,
                       uint32_t off)
{
    uint32_t num_max, num;

    reg_write(t, VIRTIO_MMIO_QUEUE_SEL, index);
    num_max = reg_read(t, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (num_max == 0)
        return -1;

    num = NET_QUEUE_SIZE;
    if (num > num_max)
        num = num_max;
    while (num & (num - 1))
        num &= num - 1;
    if (num < 2)
        return -1;

    reg_write(t, VIRTIO_MMIO_QUEUE_NUM, num);
    queue_bind(q, (uint16_t)num, t->ring + off, t->ring_pa + off, index);

    if (t->version == 2)
    {
        reg_write64(t, VIRTIO_MMIO_QUEUE_DESC_LOW,
                    VIRTIO_MMIO_QUEUE_DESC_HIGH, q->desc_pa);
        reg_write64(t, VIRTIO_MMIO_QUEUE_DRIVER_LOW,
                    VIRTIO_MMIO_QUEUE_DRIVER_HIGH, q->avail_pa);
        reg_write64(t, VIRTIO_MMIO_QUEUE_DEVICE_LOW,
                    VIRTIO_MMIO_QUEUE_DEVICE_HIGH, q->used_pa);
        fence_full();
        reg_write(t, VIRTIO_MMIO_QUEUE_READY, 1);
        fence_full();
    }
    else
    {
        if ((q->desc_pa >> 12) > 0xffffffffu)
            return -1;
        reg_write(t, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(t, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        fence_full();
        reg_write(t, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(q->desc_pa >> 12));
        fence_full();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Device handshake                                                    */
/* ------------------------------------------------------------------ */

static void handshake_start(net_transport_t *t, uint32_t *status)
{
    reg_write(t, VIRTIO_MMIO_STATUS, 0);
    fence_full();
    for (int i = 0; i < 1000 && reg_read(t, VIRTIO_MMIO_STATUS); i++)
        spin_relax();

    *status = VIRTIO_STATUS_ACKNOWLEDGE;
    reg_write(t, VIRTIO_MMIO_STATUS, *status);
    fence_full();
    *status |= VIRTIO_STATUS_DRIVER;
    reg_write(t, VIRTIO_MMIO_STATUS, *status);
    fence_full();
}

static int negotiate(net_transport_t *t, uint32_t accept_lo,
                     uint32_t accept_hi, uint32_t *features_lo,
                     uint8_t mac[NET_MAC_LEN])
{
    static const uint8_t default_mac[NET_MAC_LEN] = { 0x02, 0x00, 0x00,
                                                      0x00, 0x00, 0x02 };
    uint32_t status;

    handshake_start(t, &status);

    if (t->version == 2)
    {
        reg_write(t, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
        const uint32_t dev_lo = reg_read(t, VIRTIO_MMIO_DEVICE_FEATURES);
        reg_write(t, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        const uint32_t dev_hi = reg_read(t, VIRTIO_MMIO_DEVICE_FEATURES);

        if (!(dev_hi & (1u << (VIRTIO_F_VERSION_1 - 32))))
            return -1;

        *features_lo = dev_lo & accept_lo;
        const uint32_t features_hi =
            (dev_hi & accept_hi) | (1u << (VIRTIO_F_VERSION_1 - 32));

        reg_write(t, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        reg_write(t, VIRTIO_MMIO_DRIVER_FEATURES, *features_lo);
        reg_write(t, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(t, VIRTIO_MMIO_DRIVER_FEATURES, features_hi);

        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(t, VIRTIO_MMIO_STATUS, status);
        fence_full();
        if (!(reg_read(t, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK))
            return -1;
    }
    else if (t->version == 1)
    {
        const uint32_t dev_lo = reg_read(t, VIRTIO_MMIO_DEVICE_FEATURES);

        *features_lo = dev_lo & accept_lo;
        reg_write(t, VIRTIO_MMIO_DRIVER_FEATURES, *features_lo);
        fence_full();
    }
    else
    {
        return -1;
    }

    if (*features_lo & (1u << VIRTIO_NET_F_MAC))
    {
        const uint32_t w0 = reg_read(t, VIRTIO_MMIO_CONFIG);
        const uint32_t w1 = reg_read(t, VIRTIO_MMIO_CONFIG + 4);

        mac[0] = (uint8_t)w0;
        mac[1] = (uint8_t)(w0 >> 8);
        mac[2] = (uint8_t)(w0 >> 16);
        mac[3] = (uint8_t)(w0 >> 24);
        mac[4] = (uint8_t)w1;
        mac[5] = (uint8_t)(w1 >> 8);
    }
    else
    {
        memcpy(mac, default_mac, NET_MAC_LEN);
    }
    return 0;
}

static int init_complete(net_transport_t *t)
{
    uint32_t status = reg_read(t, VIRTIO_MMIO_STATUS);

    reg_write(t, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    fence_full();
    ack_interrupt(t);
    return 0;
}

/* ------------------------------------------------------------------ */
/* RX / TX                                                             */
/* ------------------------------------------------------------------ */

static void rx_post_all(net_transport_t *t)
{
    for (uint16_t i = 0; i < t->rxq.size; i++)
    {
        t->rxq.desc[i].addr =
            t->ring_pa + RX_BUF_OFF + (uint64_t)i * NET_BUF_SIZE;
        t->rxq.desc[i].len = NET_BUF_SIZE;
        t->rxq.desc[i].flags = VIRTQ_DESC_F_WRITE;
        t->rxq.desc[i].next = 0;
    }
    for (uint16_t i = 0; i < t->rxq.size; i++)
        virtio_queue_add_avail(&t->rxq, i);
    notify_queue(t, t->rxq.index);
}

static int wait_used(net_transport_t *t, virtio_queue_t *q, uint32_t *id_out,
                     uint32_t *len_out)
{
    for (uint32_t i = 0; i < NET_POLL_LIMIT; i++)
    {
        if (virtio_queue_pop_used(q, id_out, len_out))
        {
            ack_interrupt(t);
            return 0;
        }
        spin_relax();
    }
    return -1;
}

/* netdev poll callback: drain the RX ring once. */
static int vnet_poll(netdev_t *net)
{
    net_transport_t *t = net->driver_data;
    int count = 0;
    uint32_t id, len;

    if (!t->ready)
        return 0;

    for (uint32_t budget = 0; budget < t->rxq.size; budget++)
    {
        if (!virtio_queue_pop_used(&t->rxq, &id, &len))
            break;

        if (id < t->rxq.size)
        {
            if (len >= t->hdr_len && len <= NET_BUF_SIZE)
            {
                uint8_t *frame = t->ring + RX_BUF_OFF +
                                 (uint64_t)id * NET_BUF_SIZE + t->hdr_len;

                net_receive(net, frame, len - t->hdr_len);
                count++;
            }
            else
            {
                net->stats.rx_dropped++;
            }
            /* Re-post the same descriptor for the next packet. */
            virtio_queue_add_avail(&t->rxq, (uint16_t)id);
            notify_queue(t, t->rxq.index);
        }
        else
        {
            net->stats.rx_dropped++;
        }
    }

    ack_interrupt(t);
    return count;
}

/* netdev send callback: one TX descriptor per frame, awaited. */
static int vnet_send(netdev_t *net, const void *frame, size_t len)
{
    net_transport_t *t = net->driver_data;
    uint32_t id = 0, used_len = 0;
    uint16_t slot;
    uint8_t *buf;

    if (!t->ready || t->tx_broken || !frame || len == 0 ||
        len + t->hdr_len > NET_BUF_SIZE)
        return -1;

    slot = t->tx_next;
    buf = t->ring + TX_BUF_OFF + (uint64_t)slot * NET_BUF_SIZE;
    /* The virtio-net header precedes the frame; all-zero means "no
     * offloads" and the frame is unmodified. */
    memset(buf, 0, t->hdr_len);
    memcpy(buf + t->hdr_len, frame, len);

    t->txq.desc[slot].addr =
        t->ring_pa + TX_BUF_OFF + (uint64_t)slot * NET_BUF_SIZE;
    t->txq.desc[slot].len = t->hdr_len + (uint32_t)len;
    t->txq.desc[slot].flags = 0; /* the device reads the frame */
    t->txq.desc[slot].next = 0;

    virtio_queue_add_avail(&t->txq, slot);
    notify_queue(t, t->txq.index);

    if (wait_used(t, &t->txq, &id, &used_len) != 0 || id != slot)
    {
        /* The device may still own the descriptor: never reuse it. */
        t->tx_broken = 1;
        return -1;
    }
    (void)used_len;

    t->tx_next = (uint16_t)((slot + 1) % NET_TX_BUFS);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Device bring-up                                                     */
/* ------------------------------------------------------------------ */

static int open_net_device(int *fd_out, const char **name_out)
{
    /*
     * Prefer the second published NIC: the kernel normally drives the
     * first one (/devices/virtio-net) and must keep working beside us.
     */
    static const char *const names[] = { "virtio-net1", "virtio-net" };

    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        int fd = device_open(names[i],
                             DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE);

        if (fd >= 0)
        {
            *fd_out = fd;
            *name_out = names[i];
            return 0;
        }
    }
    return -1;
}

static int map_dma_region(net_transport_t *t)
{
    void *window;

    t->ring_fd = dma_create(NET_DMA_SIZE);
    if (t->ring_fd < 0)
        return -1;

    window = mmap(0, NET_DMA_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (window == MAP_FAILED)
    {
        close(t->ring_fd);
        return -1;
    }
    if (munmap(window, NET_DMA_SIZE) < 0 ||
        shm_map(t->ring_fd, window, SHM_WRITABLE) < 0)
    {
        close(t->ring_fd);
        return -1;
    }

    t->ring = window;
    memset(t->ring, 0, NET_DMA_SIZE);
    t->ring_pa = (uint64_t)dma_phys(t->ring_fd);
    if (t->ring_pa == 0 || t->ring_pa == (uint64_t)-1)
        return -1;
    return 0;
}

static int net_device_init(void)
{
    net_transport_t *t = &g_net;
    const char *dev_name = "";
    uint8_t mac[NET_MAC_LEN];
    uint32_t features_lo = 0;
    int dev_fd = -1;

    memset(t, 0, sizeof(*t));
    t->ring_fd = -1;

    if (open_net_device(&dev_fd, &dev_name) < 0)
        return -1;

    if (mmio_map(dev_fd, (void *)MUPIX_DEVICE_AREA_BASE) < 0)
    {
        close(dev_fd);
        return -1;
    }
    t->regs = (volatile uint32_t *)MUPIX_DEVICE_AREA_BASE;

    if (reg_read(t, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC ||
        reg_read(t, VIRTIO_MMIO_DEVICE_ID) != 1u /* VIRTIO_ID_NET */)
    {
        close(dev_fd);
        return -1;
    }
    t->version = reg_read(t, VIRTIO_MMIO_VERSION);

    if (map_dma_region(t) < 0)
    {
        close(dev_fd);
        return -1;
    }

    if (negotiate(t, 1u << VIRTIO_NET_F_MAC, 0, &features_lo, mac) < 0)
    {
        printf("netsrv: virtio-net feature negotiation failed\n");
        return -1;
    }
    /* A modern device always uses the 12-byte header; a legacy one uses
     * 10 unless MRG_RXBUF was negotiated (it never is here). */
    t->hdr_len = t->version == 2 ? 12u : 10u;

    if (setup_queue(t, 0, &t->rxq, RX_RING_OFF) < 0 ||
        setup_queue(t, 1, &t->txq, TX_RING_OFF) < 0)
    {
        printf("netsrv: virtqueue setup failed\n");
        return -1;
    }

    init_complete(t);

    t->net.name = "eth0";
    memcpy(t->net.mac, mac, NET_MAC_LEN);
    /* QEMU user-mode network defaults; there is no DHCP client and the
     * bootargs are parsed by the kernel, so they are hardcoded here. */
    t->net.ip = NET_IP4(10, 0, 2, 15);
    t->net.netmask = NET_IP4(255, 255, 255, 0);
    t->net.gateway = NET_IP4(10, 0, 2, 2);
    t->net.send = vnet_send;
    t->net.poll = vnet_poll;
    t->net.driver_data = t;

    if (net_register(&t->net) != 0)
    {
        printf("netsrv: netdev registration failed\n");
        return -1;
    }

    t->ready = 1;
    rx_post_all(t);

    printf("netsrv: /devices/%s ", dev_name);
    print_mac(mac);
    printf(" ip ");
    print_ip(t->net.ip);
    printf("/24 gw ");
    print_ip(t->net.gateway);
    printf(" (%s)\n", t->version == 2 ? "virtio-mmio modern"
                                     : "virtio-mmio legacy");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Server sockets                                                      */
/* ------------------------------------------------------------------ */

#define NET_DQ_DEPTH 4

typedef struct net_sock
{
    int used;
    int type;
    uint16_t port; /* bound UDP port, 0 when unbound */
    int peer_valid;
    uint32_t peer_ip;
    uint16_t peer_port;

    struct net_dgram
    {
        uint16_t len;
        uint16_t reserved;
        uint32_t ip;
        uint16_t port;
        uint16_t port_reserved;
        uint8_t data[NET_IPC_MAX_DATAGRAM];
    } dq[NET_DQ_DEPTH];
    unsigned head;
    unsigned tail;
} net_sock_t;

static net_sock_t g_socks[NET_IPC_MAX_SOCKETS];
static int g_tcp_fd = -1; /* server fd owning the single TCP connection */
static uint16_t g_udp_ephemeral;

static net_sock_t *sock_get(uintptr_t fd)
{
    if (fd >= NET_IPC_MAX_SOCKETS || !g_socks[fd].used)
        return NULL;
    return &g_socks[fd];
}

static int sock_alloc(int type)
{
    for (int i = 0; i < NET_IPC_MAX_SOCKETS; i++)
    {
        if (!g_socks[i].used)
        {
            memset(&g_socks[i], 0, sizeof(g_socks[i]));
            g_socks[i].used = 1;
            g_socks[i].type = type;
            return i;
        }
    }
    return -EMFILE;
}

/* UDP receive callback: queue one datagram for RECVFROM. */
static void udp_rx(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                   const uint8_t *data, size_t len, void *ctx)
{
    net_sock_t *s = ctx;
    struct net_dgram *d;

    (void)dst_port;
    if (!s || !s->used || s->head - s->tail >= NET_DQ_DEPTH)
        return;
    if (len > NET_IPC_MAX_DATAGRAM)
        return;

    d = &s->dq[s->head % NET_DQ_DEPTH];
    d->len = (uint16_t)len;
    d->ip = src_ip;
    d->port = src_port;
    if (len)
        memcpy(d->data, data, len);
    s->head++;
}

static uint16_t udp_ephemeral(void)
{
    g_udp_ephemeral = (uint16_t)(g_udp_ephemeral % 16384u + 1u);
    return (uint16_t)(49152u + g_udp_ephemeral);
}

/* ------------------------------------------------------------------ */
/* Request dispatch                                                    */
/* ------------------------------------------------------------------ */

static int op_socket(uintptr_t arg0, uintptr_t arg1, uintptr_t rep[4])
{
    int fd;

    if (arg0 != NET_AF_INET ||
        (arg1 != NET_SOCK_STREAM && arg1 != NET_SOCK_DGRAM))
        return -EINVAL;

    fd = sock_alloc((int)arg1);
    if (fd < 0)
        return fd;
    rep[NET_REP_VALUE0] = (uintptr_t)fd;
    return 0;
}

static int op_bind(uintptr_t fd, uintptr_t port, uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);

    (void)rep;
    if (!s)
        return -EBADF;
    if (port > 65535)
        return -EINVAL;

    if (s->type == NET_SOCK_DGRAM)
    {
        if (s->port)
        {
            udp_unbind(s->port);
            s->port = 0;
        }
        if (port)
        {
            if (udp_bind((uint16_t)port, udp_rx, s) < 0)
                return -EADDRINUSE;
            s->port = (uint16_t)port;
        }
    }
    /* TCP: the stack picks an ephemeral local port; nothing to bind. */
    return 0;
}

static int op_connect(uintptr_t fd, uintptr_t ip, uintptr_t port,
                      uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);
    int rc;

    (void)rep;
    if (!s)
        return -EBADF;
    if (port == 0 || port > 65535)
        return -EINVAL;

    if (s->type == NET_SOCK_STREAM)
    {
        if (g_tcp_fd >= 0)
            return -EBUSY;
        rc = tcp_connect((uint32_t)ip, (uint16_t)port,
                         NET_TCP_CONNECT_TIMEOUT_TICKS);
        if (rc < 0)
            return rc;
        g_tcp_fd = (int)fd;
        s->peer_valid = 1;
        s->peer_ip = (uint32_t)ip;
        s->peer_port = (uint16_t)port;
    }
    else
    {
        s->peer_valid = 1;
        s->peer_ip = (uint32_t)ip;
        s->peer_port = (uint16_t)port;
    }
    return 0;
}

static int op_send(uintptr_t fd, uintptr_t len, const uint8_t *page,
                   uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);
    int rc;

    if (!s)
        return -EBADF;
    if (len > NET_IPC_MAX_DATA || (!page && len))
        return -EINVAL;

    if (s->type == NET_SOCK_STREAM)
    {
        if (g_tcp_fd != (int)fd)
            return -ENOTCONN;
        rc = tcp_send(page, len);
        if (rc < 0)
            return rc;
        rep[NET_REP_VALUE0] = (uintptr_t)rc;
        return 0;
    }

    if (!s->peer_valid)
        return -ENOTCONN;
    rc = udp_send(s->peer_ip, s->port ? s->port : udp_ephemeral(),
                  s->peer_port, page, len);
    if (rc < 0)
        return rc;
    rep[NET_REP_VALUE0] = len;
    return 0;
}

static int op_recv(uintptr_t fd, uintptr_t len, uint8_t *page,
                   uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);
    int n;

    if (!s)
        return -EBADF;
    if (s->type != NET_SOCK_STREAM)
        return -EINVAL;
    if (g_tcp_fd != (int)fd)
        return -ENOTCONN;
    if (len > NET_IPC_MAX_DATA || !page)
        return -EINVAL;

    n = tcp_recv(page, len, 1000);
    if (n < 0)
        return n;
    rep[NET_REP_VALUE0] = (uintptr_t)n;
    return 0;
}

static int op_sendto(uintptr_t ip, uintptr_t port, uintptr_t len,
                     const uint8_t *page, uintptr_t rep[4])
{
    int rc;

    (void)rep;
    if (port == 0 || port > 65535)
        return -EINVAL;
    if (len > NET_IPC_MAX_DATAGRAM || (!page && len))
        return -EINVAL;

    rc = udp_send((uint32_t)ip, udp_ephemeral(), (uint16_t)port, page, len);
    return rc < 0 ? rc : 0;
}

static int op_recvfrom(uintptr_t fd, uintptr_t len, uint8_t *page,
                       uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);
    uint64_t deadline;

    if (!s || s->type != NET_SOCK_DGRAM)
        return -EINVAL;
    if (!s->port)
        return -EINVAL; /* BIND first */
    if (!page || len > NET_IPC_MAX_DATAGRAM)
        return -EINVAL;

    deadline = net_ticks() + 1000;
    for (;;)
    {
        if (s->head != s->tail)
        {
            struct net_dgram *d = &s->dq[s->tail % NET_DQ_DEPTH];
            net_addr_t *addr;
            uintptr_t n = d->len < len ? d->len : len;

            memcpy(page, d->data, n);
            addr = (net_addr_t *)(void *)(page + NET_IPC_ADDR_OFFSET);
            addr->ip = d->ip;
            addr->port = d->port;
            addr->reserved = 0;
            rep[NET_REP_VALUE0] = n;
            rep[NET_REP_VALUE1] = d->ip;
            s->tail++;
            return 0;
        }
        if (net_ticks() >= deadline)
            return -ETIMEDOUT;
        net_poll(net_first());
    }
}

static int op_close(uintptr_t fd, uintptr_t rep[4])
{
    net_sock_t *s = sock_get(fd);

    (void)rep;
    if (!s)
        return -EBADF;

    if (s->type == NET_SOCK_STREAM && g_tcp_fd == (int)fd)
    {
        tcp_close();
        g_tcp_fd = -1;
    }
    if (s->port)
    {
        udp_unbind(s->port);
        s->port = 0;
    }
    memset(s, 0, sizeof(*s));
    return 0;
}

static int op_resolve(uintptr_t len, const uint8_t *page, uintptr_t rep[4])
{
    uint32_t ip = 0;
    int rc;

    if (!page || len < 1 || len > NET_IPC_MAX_DATA || page[len - 1] != '\0')
        return -EINVAL;

    rc = dns_resolve((const char *)page, &ip);
    if (rc < 0)
        return rc;
    rep[NET_REP_VALUE0] = (uintptr_t)ip;
    return 0;
}

static int op_ping(uintptr_t ip, uintptr_t seq, uintptr_t rep[4])
{
    uint32_t rtt = 0;

    if (net_ping((uint32_t)ip, (uint16_t)seq, &rtt) < 0)
        return -ETIMEDOUT;
    rep[NET_REP_VALUE0] = (uintptr_t)rtt;
    return 0;
}

static void handle_request(const uintptr_t msg[4], uint8_t *page,
                           uintptr_t rep[4])
{
    const uintptr_t op = msg[NET_REQ_OP];
    const uintptr_t a0 = msg[NET_REQ_ARG0];
    const uintptr_t a1 = msg[NET_REQ_ARG1];
    const uintptr_t a2 = msg[NET_REQ_ARG2];
    int rc;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;

    switch (op)
    {
    case NET_OP_SOCKET: rc = op_socket(a0, a1, rep); break;
    case NET_OP_BIND: rc = op_bind(a0, a1, rep); break;
    case NET_OP_CONNECT: rc = op_connect(a0, a1, a2, rep); break;
    case NET_OP_SEND: rc = op_send(a0, a1, page, rep); break;
    case NET_OP_RECV: rc = op_recv(a0, a1, page, rep); break;
    case NET_OP_SENDTO: rc = op_sendto(a0, a1, a2, page, rep); break;
    case NET_OP_RECVFROM: rc = op_recvfrom(a0, a1, page, rep); break;
    case NET_OP_CLOSE: rc = op_close(a0, rep); break;
    case NET_OP_RESOLVE: rc = op_resolve(a0, page, rep); break;
    case NET_OP_PING: rc = op_ping(a0, a1, rep); break;
    default: rc = -EINVAL; break;
    }

    rep[NET_REP_STATUS] = (uintptr_t)rc;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

/* Reserve a free window for the client pages (largest shm object). */
static uint8_t *reserve_window(void)
{
    const size_t size = 1024u * 1024u;
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, size) < 0)
        return 0;
    return hint;
}

static void serve(int ep)
{
    uint8_t *window = reserve_window();

    if (!window)
    {
        printf("netsrv: cannot reserve the shared-page window\n");
        return;
    }

    for (;;)
    {
        uintptr_t msg[4];
        uintptr_t rep[4] = { 0, 0, 0, 0 };
        uint8_t *page = 0;
        int cap = -1;

        /* The endpoint is the only way a client reaches us; losing it
         * means the shell (and every client) is gone, so stop. */
        if (recv(ep, msg, &cap) < 0)
            return;

        if (cap >= 0 && shm_map(cap, window, SHM_WRITABLE) == 0)
            page = window;

        handle_request(msg, page, rep);

        if (page)
            shm_unmap(page);
        if (cap >= 0)
            close(cap);

        if (send(ep, rep[0], rep[1], rep[2], rep[3], -1) < 0)
            return;
    }
}

int main(int argc, char **argv)
{
    int ep, ready_fd;

    if (argc < 2)
    {
        write(2, "netsrv: usage: netsrv <endpoint-fd> [ready-fd]\n", 46);
        return 1;
    }
    ep = parse_fd(argv[1]);
    ready_fd = argc > 2 ? parse_fd(argv[2]) : -1;
    if (ep < 0)
    {
        write(2, "netsrv: bad endpoint fd\n", 24);
        return 1;
    }

    /*
     * The i386 transport is virtio-pci: the virtio capability list lives
     * in PCI configuration space, reached through ports 0xCF8/0xCFC.
     * Ring 3 has a mapped MMIO BAR but no port authority for those, so
     * the device cannot be driven here.  The kernel stack stays.
     * One short line: nothing is going to serve fd 9 in this boot.
     */
    if (sizeof(void *) == 4)
    {
        printf("netsrv: i386: no PCI config space in ring 3; kernel network stack stays\n");
        if (ready_fd >= 0)
            close(ready_fd);
        return 0;
    }

    if (net_device_init() < 0)
    {
        printf("netsrv: no usable virtio-net device\n");
        if (ready_fd >= 0)
            close(ready_fd);
        return 1;
    }

    net_set_tick_source(server_ticks);
    dns_set_server(NET_IP4(10, 0, 2, 3));

    /*
     * Name the endpoint for clients: /services/net.  A failure (non-root,
     * name already taken) is reported but the server keeps serving.
     */
    if (object_publish(ep, "net") < 0)
        printf("netsrv: cannot publish /services/net (errno %d)\n", errno);

    /* Tell the shell the endpoint is served before it moves on. */
    if (ready_fd >= 0)
    {
        const char ready = 'R';

        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    serve(ep);
    return 0;
}
