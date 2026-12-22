// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/netsrv/netsrv.c - Userspace network server (MUPIX 0.9-D).
 *
 * USAGE:
 *   netsrv <endpoint-fd> [ready-fd] [--ip A.B.C.D] [--mask A.B.C.D]
 *          [--gw A.B.C.D] [--dns A.B.C.D[:PORT]] [--device NAME]
 *
 * Architecture:
 *   - Runs the IPv4/ARP/ICMP/UDP/TCP/DNS protocol stack (libs/libnet) and
 *     serves clients at /services/net over IPC v2 (NET_SVC_IPC_PROTO).
 *   - Primary NIC backend: discovers a standalone modular net.v2 NIC driver
 *     (/services/net.<dev>, such as drv_virtio_net or drv_e1000) bound by
 *     drvmgr and exchanges raw Ethernet frames over NET_V2_IPC_PROTO.
 *   - Direct-claim fallback: when a profile does not pack standalone modular
 *     drivers (e.g. PROFILE=default with PROFILE_INCLUDE_DRIVERS=0), claims
 *     an unbound VirtIO-Net device (PCI modern via SYS_DEVICE_PCI_READ, PCI
 *     legacy PIO, or VirtIO-MMIO) directly using the shared virtio_net_core.
 *   - On a NIC-less boot, stays alive and serves -ENODEV cleanly until a NIC
 *     becomes available; on NIC driver loss/unbind, tears down active TCP/UDP
 *     state, bumps server_gen, and refuses stale socket handles.
 */
#include "netsrv_core.h"

#include "../../drivers/virtio_net/virtio_net_core.h"

#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <fsclient.h>
#include <ipc.h>
#include <libnet/net.h>
#include <libnet/platform.h>
#include <log.h>
#include <log_service.h>
#include <mupix_driver.h>
#include <net_ipc.h>
#include <net_v2_ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NETSRV_CLIENT_WINDOW (64u * 1024u)
#define NETSRV_V2_CALL_NS    (2000ULL * 1000000ULL)
#define NETSRV_RECV_SLICE_NS (50ULL * 1000000ULL)

/* ------------------------------------------------------------------ */
/* Time & randomness hooks required by libnet                          */
/* ------------------------------------------------------------------ */

static uint64_t g_sec;
static uint64_t g_nsec;
static unsigned g_clock_age = 64u;

static void clock_refresh(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        g_sec = (uint64_t)ts.tv_sec;
        g_nsec = (uint64_t)ts.tv_nsec;
    }
    g_clock_age = 1u;
}

static void clock_maybe(void)
{
    if (g_clock_age < 64u)
        g_clock_age++;
    else
        clock_refresh();
}

uint64_t net_monotonic_ns(void)
{
    clock_refresh();
    return g_sec * 1000000000ULL + g_nsec;
}

/* 100 Hz ticks without 64-bit division (i386 safe). */
static uint64_t server_ticks(void)
{
    clock_maybe();
    return g_sec * 100u + (uint64_t)((uint32_t)g_nsec / 10000000u);
}

uint32_t net_random_u32(void)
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
/* Configuration & formatting helpers                                  */
/* ------------------------------------------------------------------ */

static uint32_t g_cfg_ip = NET_IP4(10, 0, 2, 15);
static uint32_t g_cfg_mask = NET_IP4(255, 255, 255, 0);
static uint32_t g_cfg_gw = NET_IP4(10, 0, 2, 2);
static uint32_t g_cfg_dns_ip = NET_IP4(10, 0, 2, 3);
static uint16_t g_cfg_dns_port = NET_DNS_PORT;
static const char *g_cfg_device = 0;

static void print_ip(uint32_t ip)
{
    printf("%u.%u.%u.%u", (unsigned)((ip >> 24) & 0xffu),
           (unsigned)((ip >> 16) & 0xffu), (unsigned)((ip >> 8) & 0xffu),
           (unsigned)(ip & 0xffu));
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint64_t v = 0;
    if (!s || *s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 0xFFFFFFFFULL)
            return -1;
        s++;
    }
    if (*s != '\0')
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_ipv4_str(const char *s, uint32_t *ip_out)
{
    size_t consumed = 0;
    if (!s)
        return -1;
    const size_t len = strlen(s);
    if (net_parse_ipv4(s, len, ip_out, &consumed) != 0 || consumed != len)
        return -1;
    return 0;
}

static int parse_dns_arg(const char *s, uint32_t *ip_out, uint16_t *port_out)
{
    size_t consumed = 0;
    if (!s)
        return -1;
    const size_t len = strlen(s);
    if (net_parse_ipv4(s, len, ip_out, &consumed) != 0)
        return -1;
    if (consumed == len)
    {
        *port_out = NET_DNS_PORT;
        return 0;
    }
    if (s[consumed] != ':')
        return -1;
    uint32_t p = 0;
    if (parse_u32(s + consumed + 1u, &p) != 0 || p == 0 || p > 65535u)
        return -1;
    *port_out = (uint16_t)p;
    return 0;
}

static void sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (int64_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, 0);
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!dst || cap == 0)
        return;
    for (; src && src[i] && i + 1 < cap; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static void make_net_v2_svc_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = NET_V2_SVC_PREFIX;
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

/* ------------------------------------------------------------------ */
/* NIC backend state (either net.v2 IPC client or direct virtio-net)   */
/* ------------------------------------------------------------------ */

typedef enum nic_mode
{
    NIC_MODE_NONE = 0,
    NIC_MODE_NET_V2 = 1,
    NIC_MODE_DIRECT_VIRTIO = 2
} nic_mode_t;

static netsrv_core_t g_core;
static netdev_t      g_netdev;
static nic_mode_t    g_nic_mode = NIC_MODE_NONE;
static log_service_t g_log;
static int           g_nic_lost = 0;
static char          g_nic_name[DEVICE_NAME_MAX];

/* Persistent 4 KiB transfer buffer reused by net.v2 client calls. */
static int           g_v2_shm_fd = -1;
static uint8_t      *g_v2_shm_buf = 0;
static int           g_v2_ep = -1;
static uint32_t      g_v2_dev_id = 0;
static uint32_t      g_v2_dev_gen = 0;
static uint32_t      g_v2_owner_gen = 0;

/* Direct fallback state when PROFILE_INCLUDE_DRIVERS=0. */
static mupix_drv_ctx_t g_direct_sdk;
static vnet_dev_t      g_direct_vnet;

static void *g_client_window = 0;

static void *reserve_client_window(void)
{
    void *hint = mmap(0, NETSRV_CLIENT_WINDOW, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, NETSRV_CLIENT_WINDOW) < 0)
        return 0;
    return hint;
}

static int init_v2_transfer_shm(void)
{
    if (g_v2_shm_buf && g_v2_shm_fd >= 0)
        return 0;

    g_v2_shm_fd = shm_create(4096u);
    if (g_v2_shm_fd < 0)
        return -1;

    void *va = mmap(0, 4096u, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (va == MAP_FAILED)
    {
        close(g_v2_shm_fd);
        g_v2_shm_fd = -1;
        return -1;
    }
    if (munmap(va, 4096u) < 0 || shm_map(g_v2_shm_fd, va, SHM_WRITABLE) < 0)
    {
        close(g_v2_shm_fd);
        g_v2_shm_fd = -1;
        return -1;
    }
    g_v2_shm_buf = (uint8_t *)va;
    return 0;
}

static int nic_alive_cb(void *ctx)
{
    (void)ctx;
    return g_nic_mode != NIC_MODE_NONE && !g_nic_lost;
}

/* ------------------------------------------------------------------ */
/* net.v2 IPC client callbacks for netdev_t                            */
/* ------------------------------------------------------------------ */

static int net_v2_send_cb(netdev_t *dev, const void *frame, size_t len)
{
    (void)dev;
    if (g_nic_lost || g_v2_ep < 0 || !g_v2_shm_buf || !frame ||
        len < NET_V2_MIN_FRAME_BYTES || len > NET_V2_MAX_FRAME_BYTES)
        return -1;

    memcpy(g_v2_shm_buf, frame, len);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_V2_IPC_PROTO);
    m.words[0] = net_v2_pack_req0(NET_V2_OP_SEND_FRAME, (uint32_t)len);
    m.words[1] = 0u;
    m.words[3] = (uint64_t)g_v2_owner_gen;
    m.cap_fd = g_v2_shm_fd;
    m.cap_rights = ACCESS_READ;
    m.deadline_ns = NETSRV_V2_CALL_NS;

    errno = 0;
    if (ipc_call_v2(g_v2_ep, &m) < 0)
    {
        if (errno == EPIPE || errno == EBADF || errno == ENODEV)
            g_nic_lost = 1;
        return -1;
    }
    if (m.cap_fd >= 0)
        close(m.cap_fd);

    const int64_t status = (int64_t)m.words[0];
    if (status < 0)
    {
        if (status == -ENODEV || status == -EPIPE)
            g_nic_lost = 1;
        return -1;
    }
    return 0;
}

static int net_v2_poll_cb(netdev_t *dev)
{
    uint8_t frame_copy[NET_V2_MAX_FRAME_BYTES];
    int count = 0;

    if (g_nic_lost || g_v2_ep < 0 || !g_v2_shm_buf)
        return -1;

    for (uint32_t budget = 0; budget < 16u; budget++)
    {
        mupix_ipc_msg_t m;
        ipc_msg_init(&m, NET_V2_IPC_PROTO);
        m.words[0] =
            net_v2_pack_req0(NET_V2_OP_RECV_FRAME, NET_V2_MAX_FRAME_BYTES);
        m.words[1] = 0u;
        m.words[3] = (uint64_t)g_v2_owner_gen;
        m.cap_fd = g_v2_shm_fd;
        m.cap_rights = ACCESS_READ | ACCESS_WRITE;
        m.deadline_ns = NETSRV_V2_CALL_NS;

        errno = 0;
        if (ipc_call_v2(g_v2_ep, &m) < 0)
        {
            if (errno == EPIPE || errno == EBADF || errno == ENODEV)
                g_nic_lost = 1;
            break;
        }
        if (m.cap_fd >= 0)
            close(m.cap_fd);

        const int64_t status = (int64_t)m.words[0];
        if (status == -EAGAIN)
            break;
        if (status < 0)
        {
            if (status == -ENODEV || status == -EPIPE)
                g_nic_lost = 1;
            break;
        }

        const size_t rx_len = (size_t)m.words[1];
        if (rx_len >= NET_V2_MIN_FRAME_BYTES && rx_len <= NET_V2_MAX_FRAME_BYTES)
        {
            /* Copy out of shared SHM before net_receive() (which may send an ARP reply). */
            memcpy(frame_copy, g_v2_shm_buf, rx_len);
            net_receive(dev, frame_copy, rx_len);
            count++;
        }
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* Direct virtio_net_core fallback callbacks (PROFILE=default only)    */
/* ------------------------------------------------------------------ */

static int direct_vnet_send_cb(netdev_t *dev, const void *frame, size_t len)
{
    (void)dev;
    if (g_nic_lost || g_nic_mode != NIC_MODE_DIRECT_VIRTIO)
        return -1;
    const int rc = vnet_send_frame(&g_direct_vnet, (const uint8_t *)frame, len);
    if (rc < 0)
    {
        if (g_direct_vnet.faulted || rc == -ENODEV)
            g_nic_lost = 1;
        return -1;
    }
    return 0;
}

static int direct_vnet_poll_cb(netdev_t *dev)
{
    uint8_t frame_copy[NET_V2_MAX_FRAME_BYTES];
    int count = 0;

    if (g_nic_lost || g_nic_mode != NIC_MODE_DIRECT_VIRTIO)
        return -1;

    for (uint32_t budget = 0; budget < 16u; budget++)
    {
        size_t rx_len = 0;
        const int rc = vnet_recv_frame(&g_direct_vnet, frame_copy,
                                       sizeof(frame_copy), &rx_len);
        if (rc == -EAGAIN)
            break;
        if (rc < 0)
        {
            if (g_direct_vnet.faulted || rc == -ENODEV)
                g_nic_lost = 1;
            break;
        }
        if (rx_len >= NET_V2_MIN_FRAME_BYTES && rx_len <= NET_V2_MAX_FRAME_BYTES)
        {
            net_receive(dev, frame_copy, rx_len);
            count++;
        }
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* NIC discovery, attach & detach                                      */
/* ------------------------------------------------------------------ */

static int is_virtio_net_info(const mupix_device_info_t *info)
{
    if (!info || info->kind != DEVICE_KIND_NET)
        return 0;
    if (info->owner_kind == DEVICE_OWNER_KERNEL)
        return 0;
    if (info->bus_type == DEVICE_BUS_VIRTIO_MMIO && info->device_id == 1u)
        return 1;
    if (info->bus_type == DEVICE_BUS_PCI && info->vendor_id == 0x1AF4u &&
        (info->device_id == 0x1000u || info->device_id == 0x1041u))
        return 1;
    return 0;
}

static int is_e1000_info(const mupix_device_info_t *info)
{
    if (!info || info->kind != DEVICE_KIND_NET)
        return 0;
    if (info->owner_kind == DEVICE_OWNER_KERNEL)
        return 0;
    return info->bus_type == DEVICE_BUS_PCI && info->vendor_id == 0x8086u &&
           ((info->class_code >> 16) & 0xFFu) == 0x02u &&
           ((info->class_code >> 8) & 0xFFu) == 0x00u;
}

static int has_binary(const char *abs_path, const char *rel_path)
{
    struct mupix_stat st;
    return stat(abs_path, &st) == 0 || stat(rel_path, &st) == 0;
}

static int matches_cfg_device(const mupix_device_info_t *info)
{
    if (!g_cfg_device || !g_cfg_device[0])
        return 1;
    return strcmp(info->name, g_cfg_device) == 0;
}

static void detach_nic(void)
{
    netsrv_core_detach(&g_core);

    if (g_nic_mode == NIC_MODE_NET_V2)
    {
        if (g_v2_ep >= 0)
        {
            close(g_v2_ep);
            g_v2_ep = -1;
        }
        g_v2_dev_id = 0;
        g_v2_dev_gen = 0;
        g_v2_owner_gen = 0;
    }
    else if (g_nic_mode == NIC_MODE_DIRECT_VIRTIO)
    {
        vnet_shutdown(&g_direct_vnet);
        mupix_drv_shutdown(&g_direct_sdk, g_direct_vnet.dma_quiesced_ok);
    }

    g_nic_mode = NIC_MODE_NONE;
    g_nic_lost = 0;
    g_nic_name[0] = '\0';
}

static int try_attach_v2_service(const mupix_device_info_t *info)
{
    char svc_name[64];
    make_net_v2_svc_name(svc_name, sizeof(svc_name), info->name);

    const int ep = service_open(svc_name, ACCESS_IPC_CALL);
    if (ep < 0)
        return -1;

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, NET_V2_IPC_PROTO);
    m.words[0] = net_v2_pack_req0(NET_V2_OP_QUERY, 0u);
    m.deadline_ns = NETSRV_V2_CALL_NS;

    if (ipc_call_v2(ep, &m) < 0 || m.proto != NET_V2_IPC_PROTO ||
        (int64_t)m.words[0] < 0)
    {
        if (m.cap_fd >= 0)
            close(m.cap_fd);
        close(ep);
        return -1;
    }
    if (m.cap_fd >= 0)
        close(m.cap_fd);

    const uint32_t q_dev_id = (uint32_t)(m.words[3] & 0xFFFFu);
    const uint32_t q_dev_gen = (uint32_t)((m.words[3] >> 16) & 0xFFFFu);
    const uint32_t q_owner_gen = (uint32_t)(m.words[3] >> 32);

    if (q_dev_id != info->dev_id || q_dev_gen != info->dev_gen ||
        q_owner_gen == 0)
    {
        close(ep);
        return -1;
    }

    uint8_t mac[NET_MAC_LEN];
    net_v2_unpack_mac(m.words[1], mac);

    memset(&g_netdev, 0, sizeof(g_netdev));
    g_netdev.name = "eth0";
    memcpy(g_netdev.mac, mac, NET_MAC_LEN);
    g_netdev.ip = g_cfg_ip;
    g_netdev.netmask = g_cfg_mask;
    g_netdev.gateway = g_cfg_gw;
    g_netdev.send = net_v2_send_cb;
    g_netdev.poll = net_v2_poll_cb;

    g_v2_ep = ep;
    g_v2_dev_id = q_dev_id;
    g_v2_dev_gen = q_dev_gen;
    g_v2_owner_gen = q_owner_gen;
    g_nic_mode = NIC_MODE_NET_V2;
    g_nic_lost = 0;
    copy_str(g_nic_name, sizeof(g_nic_name), info->name);

    if (netsrv_core_attach(&g_core, &g_netdev, q_dev_id,
                           NET_INFO_FLAG_NET_V2) < 0)
    {
        detach_nic();
        return -1;
    }

    printf("netsrv: /services/%s (net.v2, owner_gen=%u) mac %02x:%02x:%02x:%02x:%02x:%02x ip ",
           svc_name, (unsigned)q_owner_gen,
           (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
           (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    print_ip(g_netdev.ip);
    printf(" gw ");
    print_ip(g_netdev.gateway);
    printf("\n");
    (void)log_service_event(&g_log, LOG_EVENT_NET_LINK, 0,
                            "net.v2 link %s up", svc_name);
    return 0;
}

static int try_attach_direct_virtio(const mupix_device_info_t *info)
{
    uint32_t owner_gen = 0;
    const int fd = device_claim(info->dev_id, info->dev_gen,
                                DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE,
                                &owner_gen);
    if (fd < 0)
        return -1;

    if (mupix_drv_init_from_fd(&g_direct_sdk, fd, info->dev_id, info->dev_gen,
                               owner_gen) < 0)
    {
        (void)device_release(fd);
        close(fd);
        return -1;
    }

    if (vnet_init(&g_direct_vnet, &g_direct_sdk) < 0)
    {
        mupix_drv_shutdown(&g_direct_sdk, g_direct_vnet.dma_quiesced_ok);
        return -1;
    }

    memset(&g_netdev, 0, sizeof(g_netdev));
    g_netdev.name = "eth0";
    memcpy(g_netdev.mac, g_direct_vnet.mac, NET_MAC_LEN);
    g_netdev.ip = g_cfg_ip;
    g_netdev.netmask = g_cfg_mask;
    g_netdev.gateway = g_cfg_gw;
    g_netdev.send = direct_vnet_send_cb;
    g_netdev.poll = direct_vnet_poll_cb;

    g_nic_mode = NIC_MODE_DIRECT_VIRTIO;
    g_nic_lost = 0;
    copy_str(g_nic_name, sizeof(g_nic_name), info->name);

    if (netsrv_core_attach(&g_core, &g_netdev, info->dev_id, 0u) < 0)
    {
        detach_nic();
        return -1;
    }

    printf("netsrv: /devices/%s (%s, direct) mac %02x:%02x:%02x:%02x:%02x:%02x ip ",
           info->name, vnet_transport_name(g_direct_vnet.transport),
           (unsigned)g_direct_vnet.mac[0], (unsigned)g_direct_vnet.mac[1],
           (unsigned)g_direct_vnet.mac[2], (unsigned)g_direct_vnet.mac[3],
           (unsigned)g_direct_vnet.mac[4], (unsigned)g_direct_vnet.mac[5]);
    print_ip(g_netdev.ip);
    printf(" gw ");
    print_ip(g_netdev.gateway);
    printf("\n");
    (void)log_service_event(&g_log, LOG_EVENT_NET_LINK, 0,
                            "direct link %s up", info->name);
    return 0;
}

static int try_attach_nic(int wait_for_drvmgr)
{
    static mupix_device_info_t devices[DEVICE_MAX];
    const int has_vdrv = has_binary("/drv_virtio_net", "drv_virtio_net");
    const int has_edrv = has_binary("/drv_e1000", "drv_e1000");
    const int max_attempts = wait_for_drvmgr ? 100 : 1;

    for (int attempt = 0; attempt < max_attempts; attempt++)
    {
        const int count = device_list(devices, DEVICE_MAX, 0);
        int pending_standalone = 0;

        /* Pass 1: prefer any live net.v2 standalone driver service. */
        for (int i = 0; i < count; i++)
        {
            const mupix_device_info_t *d = &devices[i];
            if (d->kind != DEVICE_KIND_NET || !matches_cfg_device(d))
                continue;
            if (d->state == DEVICE_STATE_QUARANTINED)
                continue;

            const int standalone = (has_vdrv && is_virtio_net_info(d)) ||
                                   (has_edrv && is_e1000_info(d));

            if (d->owner_kind == DEVICE_OWNER_USER || standalone)
            {
                if (try_attach_v2_service(d) == 0)
                    return 0;
                if (standalone)
                    pending_standalone = 1;
            }
        }

        /* Pass 2: direct VirtIO-Net fallback ONLY when no standalone driver exists. */
        if (!pending_standalone)
        {
            for (int i = 0; i < count; i++)
            {
                const mupix_device_info_t *d = &devices[i];
                if (d->state != DEVICE_STATE_UNBOUND || !matches_cfg_device(d))
                    continue;
                if (!has_vdrv && is_virtio_net_info(d))
                {
                    if (try_attach_direct_virtio(d) == 0)
                        return 0;
                }
            }
        }

        if (!pending_standalone || attempt + 1 >= max_attempts)
            break;
        sleep_ms(25u);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* IPC v2 server loop                                                  */
/* ------------------------------------------------------------------ */

static void serve(int ep)
{
    uint32_t idle_ticks = 0;

    for (;;)
    {
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0u);
        req.deadline_ns = NETSRV_RECV_SLICE_NS;
        errno = 0;

        if (ipc_recv_v2(ep, &req) < 0)
        {
            if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
            {
                if (g_nic_mode != NIC_MODE_NONE)
                {
                    if (g_nic_lost)
                        detach_nic();
                    else
                        (void)net_poll(&g_netdev);
                }
                else if (++idle_ticks >= 20u)
                {
                    idle_ticks = 0;
                    if (try_attach_nic(0) == 0 &&
                        (!g_client_window || g_nic_mode == NIC_MODE_DIRECT_VIRTIO))
                        g_client_window = reserve_client_window();
                }
                continue;
            }
            return;
        }

        /* If no NIC is attached yet, attempt a quick non-blocking attach now. */
        if (g_nic_mode == NIC_MODE_NONE)
        {
            if (try_attach_nic(0) == 0 &&
                (!g_client_window || g_nic_mode == NIC_MODE_DIRECT_VIRTIO))
                g_client_window = reserve_client_window();
        }

        uint8_t *page = 0;
        size_t page_len = 0;
        int map_err = 0;

        if (req.cap_fd >= 0)
        {
            const int sz = shm_size(req.cap_fd);
            if (sz < 0 || (uint32_t)sz > NETSRV_CLIENT_WINDOW)
            {
                map_err = -ERANGE;
            }
            else if (!g_client_window)
            {
                map_err = -ENOMEM;
            }
            else
            {
                const uint32_t op = net_ipc_req_op(req.words[0]);
                const uint32_t flags =
                    (op == NET_OP_RECV || op == NET_OP_RECVFROM) ? SHM_WRITABLE
                                                                 : 0u;
                if (shm_map(req.cap_fd, g_client_window, flags) < 0)
                {
                    map_err = errno ? -errno : -EACCES;
                }
                else
                {
                    page = (uint8_t *)g_client_window;
                    page_len = (size_t)(uint32_t)sz;
                }
            }
        }

        mupix_ipc_msg_t rep;
        if (map_err < 0)
        {
            if (map_err == -EACCES)
                (void)log_service_event(&g_log, LOG_EVENT_AUTH_DENIED,
                                        map_err,
                                        "net buffer mapping denied");
            ipc_msg_init(&rep, NET_SVC_IPC_PROTO);
            rep.words[0] = (uint64_t)(int64_t)map_err;
        }
        else
        {
            netsrv_core_handle(&g_core, &req, page, page_len, &rep);
        }

        if (page)
            (void)shm_unmap(page);
        if (req.cap_fd >= 0)
            close(req.cap_fd);

        if (g_nic_lost)
            detach_nic();

        (void)ipc_reply_v2(&rep);
    }
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static int parse_fd(const char *s)
{
    uint32_t v = 0;
    if (parse_u32(s, &v) != 0 || v > 0x7FFFFFFFu)
        return -1;
    return (int)v;
}

int main(int argc, char **argv)
{
    int ep = -1;
    int ready_fd = -1;
    int arg_idx = 2;

    fs_libc_bypass(1);

    if (argc < 2)
    {
        write(2, "netsrv: usage: netsrv <endpoint-fd> [ready-fd] [opts]\n", 54);
        return 1;
    }

    ep = parse_fd(argv[1]);
    if (ep < 0)
    {
        write(2, "netsrv: bad endpoint fd\n", 24);
        return 1;
    }

    if (argc > 2 && argv[2][0] != '-')
    {
        ready_fd = parse_fd(argv[2]);
        arg_idx = 3;
    }

    for (int i = arg_idx; i < argc; i++)
    {
        if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc)
        {
            (void)parse_ipv4_str(argv[++i], &g_cfg_ip);
        }
        else if (strcmp(argv[i], "--mask") == 0 && i + 1 < argc)
        {
            (void)parse_ipv4_str(argv[++i], &g_cfg_mask);
        }
        else if (strcmp(argv[i], "--gw") == 0 && i + 1 < argc)
        {
            (void)parse_ipv4_str(argv[++i], &g_cfg_gw);
        }
        else if (strcmp(argv[i], "--dns") == 0 && i + 1 < argc)
        {
            (void)parse_dns_arg(argv[++i], &g_cfg_dns_ip, &g_cfg_dns_port);
        }
        else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc)
        {
            g_cfg_device = argv[++i];
        }
    }

    net_set_tick_source(server_ticks);
    dns_set_server(g_cfg_dns_ip);
    dns_set_server_port(g_cfg_dns_port);

    (void)log_service_open(&g_log, "netsrv");

    uint32_t seed_gen = (uint32_t)getpid();
    if (seed_gen == 0)
        seed_gen = 1u;
    netsrv_core_init(&g_core, seed_gen);
    g_core.nic_alive = nic_alive_cb;
    g_core.nic_alive_ctx = 0;

    if (init_v2_transfer_shm() < 0)
    {
        printf("netsrv: failed to allocate net.v2 transfer buffer\n");
        (void)log_service_event(&g_log, LOG_EVENT_NET_ERROR, -ENOMEM,
                                "net.v2 transfer buffer allocation failed");
        if (ready_fd >= 0)
            close(ready_fd);
        return 1;
    }

    if (try_attach_nic(1) < 0)
    {
        printf("netsrv: no network device; serving -ENODEV\n");
        (void)log_service_note(&g_log, LOG_SEV_WARN, LOG_EVENT_NET_ERROR,
                               -ENODEV, "no network device");
    }

    /* Reserve client SHM window AFTER NIC init so top-down mmap cannot collide. */
    g_client_window = reserve_client_window();
    if (!g_client_window)
    {
        printf("netsrv: cannot reserve shared-page window\n");
        (void)log_service_event(&g_log, LOG_EVENT_NET_ERROR, -ENOMEM,
                                "cannot reserve shared-page window");
        detach_nic();
        if (ready_fd >= 0)
            close(ready_fd);
        return 1;
    }

    if (ready_fd >= 0)
    {
        const char ready = 'R';
        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    serve(ep);
    detach_nic();
    return 0;
}
