// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_userspace_net.c - Comprehensive host regression test for MUPIX 0.9-D:
 *   1. Scoped PCI config read (REAL kernel/device/device.c device_pci_read)
 *   2. Standalone VirtIO-Net driver core (REAL drivers/virtio_net/virtio_net_core.c
 *      over REAL libc/src/driver_sdk.c + kernel/device/device.c + kernel/mm/shmem.c):
 *        - VirtIO-PCI Modern MMIO (non-default cap offsets via SYS_DEVICE_PCI_READ)
 *        - Bad PCI cap bounds rejection (-ERANGE)
 *        - VirtIO-PCI Legacy PIO fallback (BAR0, hdr_len=10)
 *        - VirtIO-MMIO v2 (modern) & v1 (legacy)
 *        - TX timeout fault & refusal to reuse in-flight descriptor
 *        - Failed hardware reset -> DMA quarantine (frames stay out of PMM!)
 *        - Clean hardware reset -> DMA quiesce & re-claimability
 *   3. End-to-end userspace network stack (REAL libc/src/netclient.c <->
 *      REAL user/netsrv/netsrv_core.c <-> REAL libs/libnet):
 *        - No-NIC -ENODEV behavior
 *        - ARP + ICMP ping + DNS A lookup (custom port) + DNS NXDOMAIN
 *        - UDP BIND + SENDTO + RECVFROM echo + stale socket -EBADF
 *        - TCP CONNECT + SEND + RECV + orderly EOF + CLOSE
 *        - NIC detach / server_gen bump rejecting stale socket handles (-ENODEV)
 *        - Server crash (-EPIPE) auto-reset & reconnect + deadline timeout (-ETIMEDOUT)
 */
#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int *__errno_location(void);
#define HOST_ERRNO (*__errno_location())

#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include <kernel/vma.h>

#include <arch/paging.h>

#define DEVICE_H
#define DEVICE_ACCESS_READ     OBJECT_ACCESS_READ
#define DEVICE_ACCESS_WRITE    OBJECT_ACCESS_WRITE
#define DEVICE_ACCESS_TRANSFER OBJECT_ACCESS_TRANSFER
#define MUPIX_DEVICE_AREA_BASE DEVICE_MMIO_AREA_BASE
#define MUPIX_DEVICE_AREA_SIZE DEVICE_MMIO_AREA_SIZE
#define SHM_WRITABLE           1u
#define ACCESS_IPC_CALL        OBJECT_ACCESS_IPC_CALL

#include <ipc.h>
#include <drv_ipc.h>
#include <mupix_driver.h>
#include <net_ipc.h>
#include <net_v2_ipc.h>
#include <netclient.h>
#include <libnet/net.h>
#include <libnet/platform.h>

#include "drivers/virtio_net/virtio_net_core.h"
#include "user/netsrv/netsrv_core.h"

extern int sdk_real_mmio_read8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t *out);
extern int sdk_real_mmio_read16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t *out);
extern int sdk_real_mmio_read32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t *out);
extern int sdk_real_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val);
extern int sdk_real_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val);
extern int sdk_real_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val);

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    do { \
        long long _va = (long long)(a); \
        long long _vb = (long long)(b); \
        if (_va == _vb) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, _va, _vb, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Minimal host kernel environment for device.c + shmem.c + object.c   */
/* ------------------------------------------------------------------ */

#define HOST_PMM_PAGES    512u
#define SIM_PMM_PHYS_BASE 0x10000000ULL

static uint8_t g_pmm_arena[HOST_PMM_PAGES * 4096u] __attribute__((aligned(4096)));
static uint8_t g_pmm_used[HOST_PMM_PAGES];
static int g_pmm_live_pages = 0;

void *test_phys_to_virt(phys_addr_t p)
{
    const uint64_t pa = (uint64_t)p;
    if (pa >= SIM_PMM_PHYS_BASE &&
        pa < SIM_PMM_PHYS_BASE + (uint64_t)sizeof(g_pmm_arena))
        return &g_pmm_arena[pa - SIM_PMM_PHYS_BASE];
    return NULL;
}

static void pmm_reset(void)
{
    memset(g_pmm_used, 0, sizeof(g_pmm_used));
    memset(g_pmm_arena, 0, sizeof(g_pmm_arena));
    g_pmm_live_pages = 0;
}

phys_addr_t pmm_alloc(void)
{
    phys_addr_t out = 0;
    return pmm_alloc_contiguous(1, &out) ? out : 0;
}

bool pmm_alloc_contiguous(size_t count, phys_addr_t *out_base)
{
    if (count == 0 || count > HOST_PMM_PAGES || !out_base)
        return false;
    for (size_t s = 0; s + count <= HOST_PMM_PAGES; s++)
    {
        bool ok = true;
        for (size_t i = 0; i < count; i++)
            if (g_pmm_used[s + i]) { ok = false; break; }
        if (ok)
        {
            for (size_t i = 0; i < count; i++)
                g_pmm_used[s + i] = 1;
            g_pmm_live_pages += (int)count;
            *out_base = (phys_addr_t)(SIM_PMM_PHYS_BASE + s * 4096ULL);
            return true;
        }
    }
    return false;
}

bool pmm_free(phys_addr_t addr)
{
    const uint64_t p = (uint64_t)addr;
    if (p < SIM_PMM_PHYS_BASE || ((p - SIM_PMM_PHYS_BASE) & 4095ULL) != 0)
        return false;
    const size_t idx = (size_t)((p - SIM_PMM_PHYS_BASE) / 4096ULL);
    if (idx >= HOST_PMM_PAGES || !g_pmm_used[idx])
        return false;
    g_pmm_used[idx] = 0;
    g_pmm_live_pages--;
    return true;
}

void *kmalloc(size_t size) { return calloc(1, size ? size : 1); }
void kfree(void *ptr) { free(ptr); }
void console_puts(const char *s) { (void)s; }
void console_putc(char c) { (void)c; }
void console_put_hex(uintptr_t v) { (void)v; }
void console_puthex(uint64_t v) { (void)v; }
void console_putdec(uint32_t v) { (void)v; }
void console_putdec64(uint64_t v) { (void)v; }
void panic(const char *msg) { printf("PANIC: %s\n", msg); abort(); }

static process_t g_proc;
static sched_task_t g_task;
static uint64_t g_k_ticks = 1;

task_t *task_get_current(void) { return &g_task; }
process_t *current_proc(void) { return &g_proc; }
uint64_t sched_get_ticks(void) { return g_k_ticks; }
uint64_t timekeeper_monotonic_ns(void) { return g_k_ticks * 10000000ULL; }
void sched_schedule(void) {}
void sched_block_prepare(wait_queue_t *wq) { (void)wq; }
void sched_block_timeout(wait_queue_t *wq, uint32_t ticks) { (void)wq; (void)ticks; }
int sched_block_finish(void) { return -ETIMEDOUT; }
sched_task_t *sched_wq_pop(wait_queue_t *wq) { (void)wq; return NULL; }
void sched_wake(sched_task_t *t, int status) { (void)t; (void)status; }
void wait_queue_init(wait_queue_t *q) { memset(q, 0, sizeof(*q)); }
void wait_queue_wake_one(wait_queue_t *q) { (void)q; }
void wait_queue_wake_all(wait_queue_t *q) { (void)q; }
void wait_queue_wait(wait_queue_t *q, spinlock_t *lock)
{
    (void)q;
    if (lock) spin_unlock(lock);
}
int wait_queue_wait_timeout(wait_queue_t *q, spinlock_t *lock, uint64_t deadline)
{
    (void)q; (void)deadline;
    if (lock) spin_unlock(lock);
    return -ETIMEDOUT;
}

typedef struct host_fd_slot
{
    int used;
    object_header_t *obj;
    uint32_t access;
} host_fd_slot_t;

#define HOST_FD_MAX 64
static host_fd_slot_t g_fds[HOST_FD_MAX];

static void fds_reset(void)
{
    for (int i = 0; i < HOST_FD_MAX; i++)
    {
        if (g_fds[i].used && g_fds[i].obj)
        {
            if (g_fds[i].obj->type && g_fds[i].obj->type->handle_remove)
                g_fds[i].obj->type->handle_remove(g_fds[i].obj, g_fds[i].access);
            object_dereference(g_fds[i].obj);
        }
        memset(&g_fds[i], 0, sizeof(g_fds[i]));
    }
}

int fd_install_object(object_header_t *object, uint32_t access)
{
    if (!object) return -EINVAL;
    for (int i = 3; i < HOST_FD_MAX; i++)
    {
        if (!g_fds[i].used)
        {
            g_fds[i].used = 1;
            g_fds[i].obj = object;
            g_fds[i].access = access;
            if (object->type && object->type->handle_add)
                object->type->handle_add(object, access);
            return i;
        }
    }
    return -EMFILE;
}

int fd_get_object_err(int fd, uint32_t required_access, object_header_t **out)
{
    if (fd < 0 || fd >= HOST_FD_MAX || !g_fds[fd].used)
        return -EBADF;
    if ((g_fds[fd].access & required_access) != required_access)
        return -EACCES;
    object_reference(g_fds[fd].obj);
    *out = g_fds[fd].obj;
    return 0;
}

object_header_t *fd_get_object(int fd, uint32_t required_access)
{
    object_header_t *o = NULL;
    return fd_get_object_err(fd, required_access, &o) == 0 ? o : NULL;
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    object_header_t *obj = object_find(dir, name);
    if (!obj) return -ENOENT;
    int fd = fd_install_object(obj, access);
    if (fd < 0) object_dereference(obj);
    return fd;
}

int fd_close(int fd)
{
    if (fd < 0 || fd >= HOST_FD_MAX || !g_fds[fd].used)
        return -EBADF;
    object_header_t *o = g_fds[fd].obj;
    uint32_t acc = g_fds[fd].access;
    g_fds[fd].used = 0;
    g_fds[fd].obj = NULL;
    if (o)
    {
        if (o->type && o->type->handle_remove)
            o->type->handle_remove(o, acc);
        object_dereference(o);
    }
    return 0;
}

phys_addr_t paging_current_dir_phys(void) { return 0x1000; }
bool paging_user_range_free(uintptr_t addr, size_t len) { return addr != 0 && len > 0; }
int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags)
{ (void)vaddr; (void)paddr; (void)flags; return 0; }
bool paging_user_map_page(phys_addr_t d, uintptr_t va, phys_addr_t pa, bool w)
{ (void)d; (void)va; (void)pa; (void)w; return true; }
bool paging_user_map_mmio_page(phys_addr_t d, uintptr_t va, phys_addr_t pa)
{ (void)d; (void)va; (void)pa; return true; }
bool paging_user_unmap_page(phys_addr_t d, uintptr_t va)
{ (void)d; (void)va; return true; }
void paging_user_unmap_range(phys_addr_t d, uintptr_t va, size_t len)
{ (void)d; (void)va; (void)len; }

/* ------------------------------------------------------------------ */
/* Fake PCI config space + Simulated VirtIO-Net hardware               */
/* ------------------------------------------------------------------ */

static uint8_t g_pci_cfg_a[256]; /* 00:03.0 */
static uint8_t g_pci_cfg_b[256]; /* 00:04.0 */
static int g_pci_reads_a = 0;
static int g_pci_reads_b = 0;

int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func,
                         uint16_t off, uint8_t width, uint32_t *out)
{
    const uint8_t *cfg = NULL;
    if (bus == 0 && slot == 3 && func == 0)
    {
        cfg = g_pci_cfg_a;
        g_pci_reads_a++;
    }
    else if (bus == 0 && slot == 4 && func == 0)
    {
        cfg = g_pci_cfg_b;
        g_pci_reads_b++;
    }
    else
    {
        return -1;
    }

    if (off + width > 256u)
        return -1;
    uint32_t v = 0;
    for (uint8_t i = 0; i < width; i++)
        v |= ((uint32_t)cfg[off + i]) << (i * 8u);
    *out = v;
    return 0;
}

typedef struct sim_virtq
{
    uint16_t qsize;
    uint16_t ready;
    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
    uint16_t last_avail;
    uint16_t used_idx;
} sim_virtq_t;

typedef struct sim_vnet
{
    int mode; /* 1=mmio_v2, 2=mmio_v1, 3=pci_modern, 4=pci_legacy */
    uint8_t status;
    uint8_t isr;
    uint8_t mac[6];
    uint16_t link_status;
    uint32_t dev_feat_sel;
    uint32_t drv_feat_sel;
    uint32_t drv_feat_lo;
    uint32_t drv_feat_hi;
    uint16_t q_sel;
    uint32_t guest_page_size;
    sim_virtq_t q[2];

    /* Non-default PCI modern offsets to prove real PCI cap parsing */
    uint32_t common_off;
    uint32_t isr_off;
    uint32_t devcfg_off;
    uint32_t notify_off;
    uint32_t notify_mult;

    /* Fault injection flags */
    int hang_reset;
    int hang_tx;
    int defer_tx;
    int complete_on_wait;

    uint32_t irq;
    uint32_t irqs_fired;

    /* Captured TX frame + injected RX frame */
    uint8_t last_tx[2048];
    size_t  last_tx_len;
    int     tx_count;
} sim_vnet_t;

static sim_vnet_t g_sim;

static void sim_vnet_init_state(int mode, uint32_t irq)
{
    memset(&g_sim, 0, sizeof(g_sim));
    g_sim.mode = mode;
    g_sim.irq = irq;
    g_sim.mac[0] = 0x52; g_sim.mac[1] = 0x54; g_sim.mac[2] = 0x00;
    g_sim.mac[3] = 0x12; g_sim.mac[4] = 0x34; g_sim.mac[5] = (uint8_t)(0x50 + mode);
    g_sim.link_status = 1u; /* LINK_UP */
    g_sim.q[0].qsize = (mode == 4) ? 64u : 32u;
    g_sim.q[1].qsize = (mode == 4) ? 64u : 32u;
    g_sim.common_off = 0x0400u;
    g_sim.isr_off = 0x1800u;
    g_sim.devcfg_off = 0x2400u;
    g_sim.notify_off = 0x3200u;
    g_sim.notify_mult = 8u;
}

/* Raise the simulated device interrupt line (edge, latched by the kernel). */
static void sim_vnet_irq(void)
{
    g_sim.isr = 1u;
    if (g_sim.irq != 0)
    {
        g_sim.irqs_fired++;
        device_irq_dispatch(g_sim.irq);
    }
}

static void sim_vnet_inject_rx(const uint8_t *frame, size_t len)
{
    sim_virtq_t *rxq = &g_sim.q[0];
    const uint32_t hdr_len = (g_sim.mode == 1 || g_sim.mode == 3) ? 12u : 10u;
    uint8_t *desc_base = (uint8_t *)test_phys_to_virt((phys_addr_t)rxq->desc_pa);
    uint8_t *avail_base = (uint8_t *)test_phys_to_virt((phys_addr_t)rxq->avail_pa);
    uint8_t *used_base = (uint8_t *)test_phys_to_virt((phys_addr_t)rxq->used_pa);
    if (!desc_base || !avail_base || !used_base)
        return;

    const uint16_t avail_idx = *(volatile uint16_t *)(avail_base + 2);
    if (rxq->last_avail == avail_idx)
        return;

    const uint16_t *avail_ring = (const uint16_t *)(avail_base + 4);
    const uint16_t head = avail_ring[rxq->last_avail & (rxq->qsize - 1u)];
    rxq->last_avail++;

    const vnet_virtq_desc_t *d = &((const vnet_virtq_desc_t *)desc_base)[head];
    uint8_t *dst = (uint8_t *)test_phys_to_virt((phys_addr_t)d->addr);
    if (!dst || hdr_len + len > d->len)
        return;

    memset(dst, 0, hdr_len);
    memcpy(dst + hdr_len, frame, len);

    vnet_virtq_used_elem_t *used_ring = (vnet_virtq_used_elem_t *)(used_base + 4);
    used_ring[rxq->used_idx & (rxq->qsize - 1u)].id = head;
    used_ring[rxq->used_idx & (rxq->qsize - 1u)].len = (uint32_t)(hdr_len + len);
    rxq->used_idx++;
    *(volatile uint16_t *)(used_base + 2) = rxq->used_idx;
    sim_vnet_irq();
}

static void sim_vnet_handle_tx_notify(void)
{
    if (g_sim.hang_tx || g_sim.defer_tx)
        return;
    sim_virtq_t *txq = &g_sim.q[1];
    const uint32_t hdr_len = (g_sim.mode == 1 || g_sim.mode == 3) ? 12u : 10u;
    uint8_t *desc_base = (uint8_t *)test_phys_to_virt((phys_addr_t)txq->desc_pa);
    uint8_t *avail_base = (uint8_t *)test_phys_to_virt((phys_addr_t)txq->avail_pa);
    uint8_t *used_base = (uint8_t *)test_phys_to_virt((phys_addr_t)txq->used_pa);
    if (!desc_base || !avail_base || !used_base)
        return;

    const uint16_t avail_idx = *(volatile uint16_t *)(avail_base + 2);
    const uint16_t *avail_ring = (const uint16_t *)(avail_base + 4);
    vnet_virtq_used_elem_t *used_ring = (vnet_virtq_used_elem_t *)(used_base + 4);

    while (txq->last_avail != avail_idx)
    {
        const uint16_t head = avail_ring[txq->last_avail & (txq->qsize - 1u)];
        txq->last_avail++;
        const vnet_virtq_desc_t *d = &((const vnet_virtq_desc_t *)desc_base)[head];
        const uint8_t *src = (const uint8_t *)test_phys_to_virt((phys_addr_t)d->addr);
        if (src && d->len > hdr_len && d->len - hdr_len <= sizeof(g_sim.last_tx))
        {
            g_sim.last_tx_len = d->len - hdr_len;
            memcpy(g_sim.last_tx, src + hdr_len, g_sim.last_tx_len);
            g_sim.tx_count++;
        }
        used_ring[txq->used_idx & (txq->qsize - 1u)].id = head;
        used_ring[txq->used_idx & (txq->qsize - 1u)].len = 0;
        txq->used_idx++;
        *(volatile uint16_t *)(used_base + 2) = txq->used_idx;
        sim_vnet_irq();
    }
}

static void sim_set_legacy_pfn(sim_virtq_t *q, uint32_t pfn)
{
    const uint64_t base = ((uint64_t)pfn) << 12;
    const size_t avail_off = (size_t)q->qsize * sizeof(vnet_virtq_desc_t);
    const size_t used_off = (avail_off + 6u + (size_t)q->qsize * 2u + 4095u) & ~4095u;
    q->desc_pa = base;
    q->avail_pa = base + avail_off;
    q->used_pa = base + used_off;
    q->ready = 1;
}

/* ------------------------------------------------------------------ */
/* Driver SDK host bridge wired to REAL kernel/device/device.c         */
/* ------------------------------------------------------------------ */

static int g_dma_map_fds[32];
static void *g_dma_map_vas[32];

static int map_errno(int rc)
{
    if (rc < 0) { HOST_ERRNO = -rc; return -1; }
    return rc;
}

int sdk_device_info(int dev_fd, struct mupix_device_info *out)
{
    return map_errno(device_get_info(dev_fd, out));
}
int sdk_mmio_map(int dev_fd, void *vaddr)
{
    return map_errno(device_mmio_map(dev_fd, (uintptr_t)vaddr));
}
int sdk_device_mmio_unmap(int dev_fd, void *vaddr)
{
    return map_errno(device_mmio_unmap(dev_fd, (uintptr_t)vaddr));
}
int sdk_device_dma_alloc(int dev_fd, size_t size, uint32_t flags)
{
    return map_errno(device_dma_alloc(dev_fd, size, flags));
}
int sdk_device_dma_quiesce(int dev_fd)
{
    return map_errno(device_dma_quiesce(dev_fd));
}
uintptr_t sdk_dma_phys(int fd)
{
    phys_addr_t pa = 0;
    int rc = dma_phys(fd, &pa);
    if (rc < 0) { HOST_ERRNO = -rc; return (uintptr_t)-1; }
    return (uintptr_t)pa;
}
void *sdk_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    (void)addr; (void)len; (void)prot; (void)flags; (void)fd; (void)off;
    static uintptr_t bump = 0x20000000u;
    void *va = (void *)bump;
    bump += (len + 4095u) & ~4095u;
    return va;
}
int sdk_munmap(void *addr, size_t len) { (void)addr; (void)len; return 0; }
int sdk_shm_map(int fd, void *vaddr, uint32_t flags)
{
    (void)flags;
    phys_addr_t pa = 0;
    if (dma_phys(fd, &pa) < 0) { HOST_ERRNO = EINVAL; return -1; }
    void *host_ptr = test_phys_to_virt(pa);
    if (!host_ptr) { HOST_ERRNO = ENOMEM; return -1; }
    for (int i = 0; i < 32; i++)
    {
        if (g_dma_map_vas[i] == NULL)
        {
            g_dma_map_fds[i] = fd;
            g_dma_map_vas[i] = vaddr;
            break;
        }
    }
    return 0;
}
int sdk_shm_unmap(void *vaddr)
{
    for (int i = 0; i < 32; i++)
    {
        if (g_dma_map_vas[i] == vaddr)
        {
            g_dma_map_vas[i] = NULL;
            g_dma_map_fds[i] = -1;
            return 0;
        }
    }
    return 0;
}
int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    if (g_sim.complete_on_wait)
    {
        g_sim.complete_on_wait = 0;
        g_sim.defer_tx = 0;
        sim_vnet_handle_tx_notify();
    }
    return map_errno(device_irq_wait(dev_fd, timeout_ms, count_out));
}
int sdk_device_irq_ack(int dev_fd) { return map_errno(device_irq_ack(dev_fd)); }
int sdk_device_release(int dev_fd) { return map_errno(device_release(dev_fd)); }
int sdk_device_pci_read(int dev_fd, uint32_t offset, uint32_t width, uint32_t *val_out)
{
    return map_errno(device_pci_read(dev_fd, offset, width, val_out));
}
int sdk_service_open(const char *name, unsigned int access)
{ (void)name; (void)access; HOST_ERRNO = ENOENT; return -1; }
int sdk_ipc_call_v2(int ep_fd, struct mupix_ipc_msg *msg)
{ (void)ep_fd; (void)msg; HOST_ERRNO = ENOENT; return -1; }
int sdk_close(int fd) { return map_errno(fd_close(fd)); }
ssize_t sdk_read(int fd, void *buf, size_t count)
{ (void)fd; (void)buf; (void)count; HOST_ERRNO = EAGAIN; return -1; }

/* Override mupix_drv_dma_alloc? No — remap virt inside sdk_mmap so virt == host_ptr! */
/* Wait: sdk_shm_map is called AFTER sdk_mmap, so let's make sdk_dma_alloc return real host virt: */
int sdk_io_in(int dev_fd, uint32_t port, uint32_t width)
{
    mupix_device_info_t info;
    if (device_get_info(dev_fd, &info) < 0) { HOST_ERRNO = ENODEV; return -1; }
    if (port < info.io_base || port + width > info.io_base + info.io_size)
    { HOST_ERRNO = EINVAL; return -1; }
    const uint32_t off = port - info.io_base;

    if (off == 0x00u && width == 4) return (int)((1u << 5) | (1u << 16));
    if (off == 0x0Cu && width == 2) return g_sim.q_sel < 2 ? g_sim.q[g_sim.q_sel].qsize : 0;
    if (off == 0x12u && width == 1) return g_sim.status;
    if (off == 0x13u && width == 1) { int r = g_sim.isr; g_sim.isr = 0; return r; }
    if (off >= 0x14u && off < 0x1Au && width == 1) return g_sim.mac[off - 0x14u];
    if (off == 0x1Au && width == 2) return g_sim.link_status;
    return 0;
}

int sdk_io_out(int dev_fd, uint32_t port, uint32_t val, uint32_t width)
{
    mupix_device_info_t info;
    if (device_get_info(dev_fd, &info) < 0) { HOST_ERRNO = ENODEV; return -1; }
    if (port < info.io_base || port + width > info.io_base + info.io_size)
    { HOST_ERRNO = EINVAL; return -1; }
    const uint32_t off = port - info.io_base;

    if (off == 0x04u && width == 4) { g_sim.drv_feat_lo = val; return 0; }
    if (off == 0x08u && width == 4 && g_sim.q_sel < 2)
    {
        sim_set_legacy_pfn(&g_sim.q[g_sim.q_sel], val);
        return 0;
    }
    if (off == 0x0Eu && width == 2) { g_sim.q_sel = (uint16_t)val; return 0; }
    if (off == 0x10u && width == 2)
    {
        if (val == 1u) sim_vnet_handle_tx_notify();
        return 0;
    }
    if (off == 0x12u && width == 1)
    {
        if (val == 0 && g_sim.hang_reset)
            g_sim.status = 0x04u;
        else
            g_sim.status = (uint8_t)val;
        return 0;
    }
    return 0;
}

/* Intercept MMIO read/write from virtio_net_core.c to drive g_sim! */
int mupix_drv_mmio_read8(const mupix_drv_ctx_t *ctx, size_t off, uint8_t *out)
{
    if (!ctx || !ctx->mmio_mapped || off >= ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 3)
    {
        if (off == g_sim.common_off + 0x14u) { *out = g_sim.status; return 0; }
        if (off == g_sim.isr_off) { *out = g_sim.isr; g_sim.isr = 0; return 0; }
        if (off >= g_sim.devcfg_off && off < g_sim.devcfg_off + 6u)
        { *out = g_sim.mac[off - g_sim.devcfg_off]; return 0; }
    }
    *out = 0;
    return 0;
}

int mupix_drv_mmio_read16(const mupix_drv_ctx_t *ctx, size_t off, uint16_t *out)
{
    if (!ctx || !ctx->mmio_mapped || (off & 1u) || off + 2 > ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 3)
    {
        if (off == g_sim.common_off + 0x18u)
        { *out = g_sim.q_sel < 2 ? g_sim.q[g_sim.q_sel].qsize : 0; return 0; }
        if (off == g_sim.common_off + 0x1Eu)
        { *out = g_sim.q_sel; return 0; } /* notify_off == queue index */
        if (off == g_sim.devcfg_off + 6u)
        { *out = g_sim.link_status; return 0; }
    }
    *out = 0;
    return 0;
}

int mupix_drv_mmio_read32(const mupix_drv_ctx_t *ctx, size_t off, uint32_t *out)
{
    if (!ctx || !ctx->mmio_mapped || (off & 3u) || off + 4 > ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 1 || g_sim.mode == 2)
    {
        switch (off)
        {
        case 0x000u: *out = 0x74726976u; return 0;
        case 0x004u: *out = (g_sim.mode == 1) ? 2u : 1u; return 0;
        case 0x008u: *out = 1u; return 0;
        case 0x00Cu: *out = 0x1AF4u; return 0;
        case 0x010u:
            *out = (g_sim.dev_feat_sel == 0) ? ((1u << 5) | (1u << 16))
                                             : (g_sim.mode == 1 ? 1u : 0u);
            return 0;
        case 0x034u: *out = g_sim.q_sel < 2 ? g_sim.q[g_sim.q_sel].qsize : 0u; return 0;
        case 0x060u: *out = g_sim.isr; return 0;
        case 0x070u: *out = g_sim.status; return 0;
        case 0x100u:
            *out = (uint32_t)g_sim.mac[0] | ((uint32_t)g_sim.mac[1] << 8) |
                   ((uint32_t)g_sim.mac[2] << 16) | ((uint32_t)g_sim.mac[3] << 24);
            return 0;
        case 0x104u:
            *out = (uint32_t)g_sim.mac[4] | ((uint32_t)g_sim.mac[5] << 8) |
                   ((uint32_t)g_sim.link_status << 16);
            return 0;
        default: *out = 0; return 0;
        }
    }
    if (g_sim.mode == 3)
    {
        if (off == g_sim.common_off + 0x04u)
        {
            *out = (g_sim.dev_feat_sel == 0) ? ((1u << 5) | (1u << 16)) : 1u;
            return 0;
        }
    }
    *out = 0;
    return 0;
}

int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t off, uint8_t val)
{
    if (!ctx || !ctx->mmio_mapped || off >= ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 3 && off == g_sim.common_off + 0x14u)
    {
        if (val == 0 && g_sim.hang_reset)
            g_sim.status = 0x04u;
        else
            g_sim.status = val;
        return 0;
    }
    return 0;
}

int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t off, uint16_t val)
{
    if (!ctx || !ctx->mmio_mapped || (off & 1u) || off + 2 > ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 3)
    {
        if (off == g_sim.common_off + 0x16u) { g_sim.q_sel = val; return 0; }
        if (off == g_sim.common_off + 0x18u && g_sim.q_sel < 2) { g_sim.q[g_sim.q_sel].qsize = val; return 0; }
        if (off == g_sim.common_off + 0x1Cu && g_sim.q_sel < 2) { g_sim.q[g_sim.q_sel].ready = val; return 0; }
        if (off == g_sim.notify_off + (size_t)val * g_sim.notify_mult)
        {
            if (val == 1u) sim_vnet_handle_tx_notify();
            return 0;
        }
    }
    return 0;
}

int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t off, uint32_t val)
{
    if (!ctx || !ctx->mmio_mapped || (off & 3u) || off + 4 > ctx->info.mmio_size) { HOST_ERRNO = EINVAL; return -1; }
    if (g_sim.mode == 1 || g_sim.mode == 2)
    {
        switch (off)
        {
        case 0x014u: g_sim.dev_feat_sel = val; return 0;
        case 0x024u: g_sim.drv_feat_sel = val; return 0;
        case 0x020u:
            if (g_sim.drv_feat_sel == 0) g_sim.drv_feat_lo = val;
            else g_sim.drv_feat_hi = val;
            return 0;
        case 0x028u: g_sim.guest_page_size = val; return 0;
        case 0x030u: g_sim.q_sel = (uint16_t)val; return 0;
        case 0x038u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].qsize = (uint16_t)val; return 0;
        case 0x040u: if (g_sim.q_sel < 2) sim_set_legacy_pfn(&g_sim.q[g_sim.q_sel], val); return 0;
        case 0x044u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].ready = (uint16_t)val; return 0;
        case 0x050u: if (val == 1u) sim_vnet_handle_tx_notify(); return 0;
        case 0x064u: g_sim.isr &= (uint8_t)~val; return 0;
        case 0x070u:
            if (val == 0 && g_sim.hang_reset)
                g_sim.status = 0x04u;
            else
                g_sim.status = (uint8_t)val;
            return 0;
        case 0x080u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].desc_pa = (g_sim.q[g_sim.q_sel].desc_pa & 0xFFFFFFFF00000000ULL) | val; return 0;
        case 0x084u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].desc_pa = (g_sim.q[g_sim.q_sel].desc_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); return 0;
        case 0x090u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].avail_pa = (g_sim.q[g_sim.q_sel].avail_pa & 0xFFFFFFFF00000000ULL) | val; return 0;
        case 0x094u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].avail_pa = (g_sim.q[g_sim.q_sel].avail_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); return 0;
        case 0x0A0u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].used_pa = (g_sim.q[g_sim.q_sel].used_pa & 0xFFFFFFFF00000000ULL) | val; return 0;
        case 0x0A4u: if (g_sim.q_sel < 2) g_sim.q[g_sim.q_sel].used_pa = (g_sim.q[g_sim.q_sel].used_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); return 0;
        default: return 0;
        }
    }
    if (g_sim.mode == 3)
    {
        const size_t c = g_sim.common_off;
        if (off == c + 0x00u) { g_sim.dev_feat_sel = val; return 0; }
        if (off == c + 0x08u) { g_sim.drv_feat_sel = val; return 0; }
        if (off == c + 0x0Cu)
        {
            if (g_sim.drv_feat_sel == 0) g_sim.drv_feat_lo = val;
            else g_sim.drv_feat_hi = val;
            return 0;
        }
        if (g_sim.q_sel < 2)
        {
            if (off == c + 0x20u) g_sim.q[g_sim.q_sel].desc_pa = (g_sim.q[g_sim.q_sel].desc_pa & 0xFFFFFFFF00000000ULL) | val;
            else if (off == c + 0x24u) g_sim.q[g_sim.q_sel].desc_pa = (g_sim.q[g_sim.q_sel].desc_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            else if (off == c + 0x28u) g_sim.q[g_sim.q_sel].avail_pa = (g_sim.q[g_sim.q_sel].avail_pa & 0xFFFFFFFF00000000ULL) | val;
            else if (off == c + 0x2Cu) g_sim.q[g_sim.q_sel].avail_pa = (g_sim.q[g_sim.q_sel].avail_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            else if (off == c + 0x30u) g_sim.q[g_sim.q_sel].used_pa = (g_sim.q[g_sim.q_sel].used_pa & 0xFFFFFFFF00000000ULL) | val;
            else if (off == c + 0x34u) g_sim.q[g_sim.q_sel].used_pa = (g_sim.q[g_sim.q_sel].used_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
        }
    }
    return 0;
}

/* Override mupix_drv_dma_alloc/free so virt points straight to PMM host arena! */
int mupix_drv_dma_alloc(mupix_drv_ctx_t *ctx, size_t size, mupix_drv_dma_buf_t *out)
{
    const size_t rounded = (size + 4095u) & ~4095u;
    const int fd = device_dma_alloc(ctx->dev_fd, rounded, 0u);
    if (fd < 0) { HOST_ERRNO = -fd; return -1; }
    phys_addr_t pa = 0;
    if (dma_phys(fd, &pa) < 0) { fd_close(fd); return -1; }
    void *va = test_phys_to_virt(pa);
    if (!va) { fd_close(fd); return -1; }
    ctx->dma_quiesced = 0;
    out->fd = fd;
    out->virt = va;
    out->phys = (uint64_t)pa;
    out->size = rounded;
    return 0;
}

int mupix_drv_dma_free(mupix_drv_ctx_t *ctx, mupix_drv_dma_buf_t *buf)
{
    (void)ctx;
    if (!buf) return -1;
    if (buf->fd >= 0) fd_close(buf->fd);
    buf->fd = -1;
    buf->virt = NULL;
    buf->phys = 0;
    buf->size = 0;
    return 0;
}

static void write_le16(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v)
{ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void build_virtio_pci_caps(uint8_t cfg[256], uint8_t bar,
                                  uint32_t common_off, uint32_t common_len,
                                  uint32_t notify_off, uint32_t notify_len, uint32_t notify_mult,
                                  uint32_t isr_off, uint32_t isr_len,
                                  uint32_t devcfg_off, uint32_t devcfg_len)
{
    memset(cfg, 0, 256);
    write_le16(cfg + 0x00, 0x1AF4u);
    write_le16(cfg + 0x02, 0x1041u);
    write_le16(cfg + 0x06, 0x0010u); /* CAP_LIST */
    cfg[0x34] = 0x40u;

    /* Cap 1: COMMON_CFG @ 0x40 (16B) */
    cfg[0x40] = 0x09u; cfg[0x41] = 0x50u; cfg[0x42] = 16u; cfg[0x43] = 1u; cfg[0x44] = bar;
    write_le32(cfg + 0x48, common_off); write_le32(cfg + 0x4C, common_len);

    /* Cap 2: NOTIFY_CFG @ 0x50 (20B) */
    cfg[0x50] = 0x09u; cfg[0x51] = 0x64u; cfg[0x52] = 20u; cfg[0x53] = 2u; cfg[0x54] = bar;
    write_le32(cfg + 0x58, notify_off); write_le32(cfg + 0x5C, notify_len);
    write_le32(cfg + 0x60, notify_mult);

    /* Cap 3: ISR_CFG @ 0x64 (16B) */
    cfg[0x64] = 0x09u; cfg[0x65] = 0x74u; cfg[0x66] = 16u; cfg[0x67] = 3u; cfg[0x68] = bar;
    write_le32(cfg + 0x6C, isr_off); write_le32(cfg + 0x70, isr_len);

    /* Cap 4: DEVICE_CFG @ 0x74 (16B) */
    cfg[0x74] = 0x09u; cfg[0x75] = 0x00u; cfg[0x76] = 16u; cfg[0x77] = 4u; cfg[0x78] = bar;
    write_le32(cfg + 0x7C, devcfg_off); write_le32(cfg + 0x80, devcfg_len);
}

/* ------------------------------------------------------------------ */
/* Suite 1 & 2: Scoped PCI read + VirtIO-Net driver core               */
/* ------------------------------------------------------------------ */

static void test_scoped_pci_and_virtio_net_core(void)
{
    printf("Testing: Suite 1 (scoped device_pci_read) & Suite 2 (real virtio_net_core.c)...\n");

    pmm_reset();
    fds_reset();
    memset(&g_proc, 0, sizeof(g_proc));
    g_proc.pid = 77;
    g_proc.cred = cred_alloc_initial();
    if (!g_proc.cred)
        abort();
    cred_set_caps(g_proc.cred, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, 0);
    g_proc.cred_lock = (spinlock_t)SPINLOCK_INIT;
    memset(&g_task, 0, sizeof(g_task));
    g_task.pid = 77;
    g_task.proc = &g_proc;

    object_init();
    TEST_ASSERT_EQ(device_init(), 0, "device_init succeeds");

    /* Pure offset/width validator checks */
    TEST_ASSERT(device_pci_offset_ok(0, 1) == 1, "pci off=0 w=1 ok");
    TEST_ASSERT(device_pci_offset_ok(254, 2) == 1, "pci off=254 w=2 ok");
    TEST_ASSERT(device_pci_offset_ok(252, 4) == 1, "pci off=252 w=4 ok");
    TEST_ASSERT(device_pci_offset_ok(1, 2) == 0, "pci misaligned w=2 rejected");
    TEST_ASSERT(device_pci_offset_ok(2, 4) == 0, "pci misaligned w=4 rejected");
    TEST_ASSERT(device_pci_offset_ok(255, 2) == 0, "pci overflow 256 rejected");
    TEST_ASSERT(device_pci_offset_ok(256, 1) == 0, "pci off=256 rejected");
    TEST_ASSERT(device_pci_offset_ok(0, 3) == 0, "pci bad width=3 rejected");
    TEST_ASSERT(device_pci_offset_ok(0, 8) == 0, "pci bad width=8 rejected");

    build_virtio_pci_caps(g_pci_cfg_a, 4u, 0x0400u, 0x100u, 0x3200u, 0x100u, 8u,
                          0x1800u, 0x10u, 0x2400u, 0x20u);
    memset(g_pci_cfg_b, 0xBB, sizeof(g_pci_cfg_b));
    write_le16(g_pci_cfg_b + 0x00, 0x8086u);
    g_pci_reads_a = 0;
    g_pci_reads_b = 0;

    uint32_t pci_a_id = 0, pci_a_gen = 0;
    device_desc_t desc_a = {
        .name = "pci-00.03.0",
        .kind = DEVICE_KIND_NET,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u,
        .device_id = 0x1041u,
        .class_code = 0x020000u,
        .bus_addr = device_pci_addr(0, 0, 3, 0),
        .mmio_base = 0xFE000000u,
        .mmio_size = 0x4000u,
        .io_base = 0xC000u,
        .io_size = 0x20u,
        .irq = 11u,
    };
    TEST_ASSERT_EQ(device_register_ex(&desc_a, &pci_a_id, &pci_a_gen), 0,
                   "register PCI NIC A");

    uint32_t mmio_id = 0, mmio_gen = 0;
    device_desc_t desc_m = {
        .name = "virtio-net",
        .kind = DEVICE_KIND_NET,
        .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u,
        .device_id = 1u,
        .class_code = 0x020000u,
        .bus_addr = 0x10008000u,
        .mmio_base = 0x10008000u,
        .mmio_size = 0x1000u,
        .irq = 8u,
    };
    TEST_ASSERT_EQ(device_register_ex(&desc_m, &mmio_id, &mmio_gen), 0,
                   "register VirtIO-MMIO NIC");

    /* A namespace handle may inspect read-only PCI config space. */
    int ns_fd = device_open("pci-00.03.0", OBJECT_ACCESS_READ);
    TEST_ASSERT(ns_fd >= 0, "device_open namespace handle ok");
    uint32_t v = 0;
    TEST_ASSERT_EQ(device_pci_read(ns_fd, 0, 2, &v), 0,
                   "namespace handle can inspect PCI config");
    TEST_ASSERT_EQ(v, 0x1AF4u, "namespace read returns device A vendor id");
    fd_close(ns_fd);

    /* Claim PCI A: second claim must fail -EBUSY. */
    uint32_t ogen = 0;
    int claim_fd = device_claim(pci_a_id, pci_a_gen,
                                OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ogen);
    TEST_ASSERT(claim_fd >= 0, "claim PCI NIC A succeeds");
    TEST_ASSERT_EQ(device_claim(pci_a_id, pci_a_gen, OBJECT_ACCESS_READ, NULL),
                   -EBUSY, "second claim on owned NIC returns -EBUSY");

    /* Scoped read reads ONLY BDF 00:03.0, never 00:04.0! */
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0x00u, 2u, &v), 0, "pci read vendor ok");
    TEST_ASSERT_EQ(v, 0x1AF4u, "pci vendor matches device A");
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0x02u, 2u, &v), 0, "pci read device ok");
    TEST_ASSERT_EQ(v, 0x1041u, "pci device matches device A");
    TEST_ASSERT(g_pci_reads_a >= 2, "scoped PCI reads hit device A");
    TEST_ASSERT_EQ(g_pci_reads_b, 0, "sibling PCI device B never touched");
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0x100u, 4u, &v), -EINVAL,
                   "extended PCI offset >= 256 rejected");
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0x01u, 2u, &v), -EINVAL,
                   "unaligned PCI read rejected");

    /* 2A: VirtIO-PCI Modern MMIO via real PCI capability walk (non-default offsets!) */
    sim_vnet_init_state(3, 11u);
    mupix_drv_ctx_t sdk;
    vnet_dev_t vnet;
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk, claim_fd, pci_a_id, pci_a_gen, ogen),
                   0, "mupix_drv_init_from_fd PCI modern");
    TEST_ASSERT_EQ(vnet_init(&vnet, &sdk), 0, "vnet_init PCI modern succeeds");
    TEST_ASSERT_EQ(vnet.transport, VNET_TRANSPORT_PCI_MODERN, "transport == PCI_MODERN");
    TEST_ASSERT_EQ(vnet.hdr_len, 12u, "PCI modern hdr_len == 12");
    TEST_ASSERT_EQ(vnet.pci_caps.common_off, 0x0400u, "parsed non-default COMMON_CFG offset");
    TEST_ASSERT_EQ(vnet.pci_caps.notify_off, 0x3200u, "parsed non-default NOTIFY_CFG offset");
    TEST_ASSERT_EQ(vnet.pci_caps.notify_mult, 8u, "parsed real notify_off_multiplier == 8");
    TEST_ASSERT_EQ(vnet.mac[5], 0x53u, "MAC read from non-default DEVICE_CFG");
    TEST_ASSERT((vnet_query_flags(&vnet) & NET_V2_FLAG_LINK_UP) != 0, "link up reported");

    /* TX & RX frame round-trip on PCI Modern.  The first TX is deferred by
     * hardware and completed from inside the IRQ wait: a lost wakeup would
     * time out instead of succeeding. */
    uint8_t tx_frame[60];
    memset(tx_frame, 0x42, sizeof(tx_frame));
    g_sim.defer_tx = 1;
    g_sim.complete_on_wait = 1;
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), 0,
                   "PCI modern TX frame succeeds");
    TEST_ASSERT_EQ(vnet.use_irq, 1, "PCI modern runs IRQ-assisted");
    TEST_ASSERT(vnet.irq_events >= 1,
                "TX wait consumed the deferred interrupt");
    TEST_ASSERT_EQ(g_sim.tx_count, 1, "device received 1 TX frame");
    TEST_ASSERT_EQ(g_sim.last_tx_len, sizeof(tx_frame), "TX length matches");
    TEST_ASSERT(memcmp(g_sim.last_tx, tx_frame, sizeof(tx_frame)) == 0, "TX payload matches");

    uint8_t rx_in[64], rx_out[64];
    size_t rx_len = 0;
    memset(rx_in, 0xA7, sizeof(rx_in));
    TEST_ASSERT_EQ(vnet_recv_frame(&vnet, rx_out, sizeof(rx_out), &rx_len), -EAGAIN,
                   "empty RX ring returns -EAGAIN");
    sim_vnet_inject_rx(rx_in, sizeof(rx_in));
    TEST_ASSERT_EQ(vnet_recv_frame(&vnet, rx_out, sizeof(rx_out), &rx_len), 0,
                   "PCI modern RX frame received");
    TEST_ASSERT_EQ(rx_len, sizeof(rx_in), "RX length matches");
    TEST_ASSERT(memcmp(rx_out, rx_in, sizeof(rx_in)) == 0, "RX payload matches");

    /* Clean shutdown -> quiesced, zero PMM leaks, device returns UNBOUND! */
    vnet_shutdown(&vnet);
    TEST_ASSERT_EQ(vnet.dma_quiesced_ok, 1, "clean reset marks dma_quiesced_ok == 1");
    mupix_drv_shutdown(&sdk, vnet.dma_quiesced_ok);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0, "all DMA frames returned to PMM after clean quiesce");
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0, 2, &v), -EBADF,
                   "closed claim fd rejected by device_pci_read");

    /* 2B: Bad PCI cap offset -> falls back to VirtIO-PCI Legacy PIO (hdr_len=10) */
    build_virtio_pci_caps(g_pci_cfg_a, 4u, 0x0400u, 0x100u, 0x3FF0u, 0x100u /* OOB! */, 4u,
                          0x1800u, 0x10u, 0x2400u, 0x20u);
    sim_vnet_init_state(4, 11u);
    claim_fd = device_claim(pci_a_id, pci_a_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ogen);
    TEST_ASSERT(claim_fd >= 0, "re-claim PCI A after clean shutdown succeeds");
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk, claim_fd, pci_a_id, pci_a_gen, ogen), 0, "init sdk legacy");
    TEST_ASSERT_EQ(vnet_init(&vnet, &sdk), 0, "OOB modern cap falls back to legacy PIO");
    TEST_ASSERT_EQ(vnet.transport, VNET_TRANSPORT_PCI_LEGACY, "transport == PCI_LEGACY");
    TEST_ASSERT_EQ(vnet.hdr_len, 10u, "PCI legacy hdr_len == 10");
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), 0, "PCI legacy TX ok");
    sim_vnet_inject_rx(rx_in, sizeof(rx_in));
    TEST_ASSERT_EQ(vnet_recv_frame(&vnet, rx_out, sizeof(rx_out), &rx_len), 0, "PCI legacy RX ok");
    vnet_shutdown(&vnet);
    mupix_drv_shutdown(&sdk, vnet.dma_quiesced_ok);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0, "zero PMM leaks after legacy PIO shutdown");

    /* 2C: VirtIO-MMIO v2 (modern) + non-PCI device_pci_read returns -ENODEV */
    sim_vnet_init_state(1, 8u);
    claim_fd = device_claim(mmio_id, mmio_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ogen);
    TEST_ASSERT(claim_fd >= 0, "claim VirtIO-MMIO NIC succeeds");
    TEST_ASSERT_EQ(device_pci_read(claim_fd, 0, 2, &v), -ENODEV,
                   "non-PCI device rejected by device_pci_read (-ENODEV)");
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk, claim_fd, mmio_id, mmio_gen, ogen), 0, "init sdk mmio v2");
    TEST_ASSERT_EQ(vnet_init(&vnet, &sdk), 0, "vnet_init MMIO v2 succeeds");
    TEST_ASSERT_EQ(vnet.transport, VNET_TRANSPORT_MMIO, "transport == MMIO");
    TEST_ASSERT_EQ(vnet.hdr_len, 12u, "MMIO v2 hdr_len == 12");
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), 0, "MMIO v2 TX ok");
    sim_vnet_inject_rx(rx_in, sizeof(rx_in));
    TEST_ASSERT_EQ(vnet_recv_frame(&vnet, rx_out, sizeof(rx_out), &rx_len), 0, "MMIO v2 RX ok");
    vnet_shutdown(&vnet);
    mupix_drv_shutdown(&sdk, vnet.dma_quiesced_ok);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0, "zero PMM leaks after MMIO v2 shutdown");

    /* 2C2: same MMIO transport without a delegated IRQ -> polling fallback. */
    uint32_t mmio2_id = 0, mmio2_gen = 0;
    device_desc_t desc_m2 = {
        .name = "virtio-net-poll",
        .kind = DEVICE_KIND_NET,
        .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u,
        .device_id = 1u,
        .class_code = 0x020000u,
        .bus_addr = 0x10009000u,
        .mmio_base = 0x10009000u,
        .mmio_size = 0x1000u,
        .irq = 0u,
    };
    TEST_ASSERT_EQ(device_register_ex(&desc_m2, &mmio2_id, &mmio2_gen), 0,
                   "register IRQ-less VirtIO-MMIO NIC");
    sim_vnet_init_state(1, 0u);
    claim_fd = device_claim(mmio2_id, mmio2_gen,
                            OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ogen);
    TEST_ASSERT(claim_fd >= 0, "claim IRQ-less VirtIO-MMIO NIC");
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk, claim_fd, mmio2_id, mmio2_gen,
                                          ogen),
                   0, "init sdk for IRQ-less NIC");
    TEST_ASSERT_EQ(vnet_init(&vnet, &sdk), 0, "vnet_init without IRQ succeeds");
    TEST_ASSERT_EQ(vnet.use_irq, 0, "IRQ-less NIC stays in polling mode");
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), 0,
                   "IRQ-less TX succeeds via bounded polling");
    sim_vnet_inject_rx(rx_in, sizeof(rx_in));
    TEST_ASSERT_EQ(vnet_recv_frame(&vnet, rx_out, sizeof(rx_out), &rx_len), 0,
                   "IRQ-less RX succeeds via bounded polling");
    vnet_shutdown(&vnet);
    mupix_drv_shutdown(&sdk, vnet.dma_quiesced_ok);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0,
                   "zero PMM leaks after IRQ-less shutdown");

    /* 2D: VirtIO-MMIO v1 (legacy) + TX timeout fault + failed reset -> QUARANTINE! */
    sim_vnet_init_state(2, 8u);
    claim_fd = device_claim(mmio_id, mmio_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ogen);
    TEST_ASSERT(claim_fd >= 0, "re-claim VirtIO-MMIO NIC for v1");
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk, claim_fd, mmio_id, mmio_gen, ogen), 0, "init sdk mmio v1");
    TEST_ASSERT_EQ(vnet_init(&vnet, &sdk), 0, "vnet_init MMIO v1 succeeds");
    TEST_ASSERT_EQ(vnet.hdr_len, 10u, "MMIO v1 hdr_len == 10");

    /* TX timeout marks device faulted and refuses descriptor reuse! */
    g_sim.hang_tx = 1;
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), -ETIMEDOUT,
                   "hung TX returns -ETIMEDOUT");
    TEST_ASSERT_EQ(vnet.faulted, 1, "hung TX sets faulted flag");
    TEST_ASSERT_EQ(vnet_send_frame(&vnet, tx_frame, sizeof(tx_frame)), -ENODEV,
                   "faulted NIC refuses subsequent TX (no descriptor reuse)");

    /* Shutdown on faulted / hung-reset device MUST quarantine DMA frames! */
    g_sim.hang_reset = 1;
    const int pages_before = g_pmm_live_pages;
    TEST_ASSERT(pages_before > 0, "DMA frames allocated before faulted shutdown");
    vnet_shutdown(&vnet);
    TEST_ASSERT_EQ(vnet.dma_quiesced_ok, 0, "faulted shutdown does NOT claim dma_quiesced_ok");
    mupix_drv_shutdown(&sdk, vnet.dma_quiesced_ok);
    TEST_ASSERT_EQ(g_pmm_live_pages, pages_before,
                   "quarantined DMA frames kept out of PMM free list");
    TEST_ASSERT_EQ(device_claim(mmio_id, mmio_gen, OBJECT_ACCESS_READ, NULL), -ENODEV,
                   "quarantined NIC slot refuses subsequent claim");
}

/* ------------------------------------------------------------------ */
/* Suite 3: Real netclient.c <-> netsrv_core.c <-> libnet end-to-end   */
/* ------------------------------------------------------------------ */

static uint64_t g_net_ticks = 100;
static uint32_t g_rng = 0x12345678u;
static netsrv_core_t g_srv_core;
static int g_inject_ipc_err = 0;
static int g_srv_open_fail = 0;

uint64_t net_monotonic_ns(void) { return g_net_ticks * 10000000ULL; }
static uint64_t fake_net_ticks(void) { return g_net_ticks; }
uint32_t net_random_u32(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* Host netclient hooks driving REAL netsrv_core_handle() */
int mupix_netclient_test_open(void)
{
    return g_srv_open_fail ? -1 : 99;
}

void mupix_netclient_test_close(int ep) { (void)ep; }

int mupix_netclient_test_call(int ep, mupix_ipc_msg_t *msg, uint8_t *page)
{
    (void)ep;
    if (g_inject_ipc_err != 0)
    {
        HOST_ERRNO = g_inject_ipc_err;
        return -1;
    }
    mupix_ipc_msg_t rep;
    const size_t plen = (msg->cap_fd >= 0) ? NET_IPC_BUF_SIZE : 0u;
    uint8_t *p = (msg->cap_fd >= 0) ? page : NULL;
    netsrv_core_handle(&g_srv_core, msg, p, plen, &rep);
    *msg = rep;
    return 0;
}

/* Synthetic peer network simulator (ARP + ICMP + DNS + UDP echo + TCP HTTP) */
static const uint8_t PEER_MAC[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02 };
static const uint8_t GUEST_MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
#define GUEST_IP NET_IP4(10, 0, 2, 15)
#define GW_IP    NET_IP4(10, 0, 2, 2)

#define PEER_RXQ_CAP 16
static struct {
    uint8_t data[NET_MAX_FRAME];
    size_t len;
} g_peer_rxq[PEER_RXQ_CAP];
static unsigned g_peer_rx_head, g_peer_rx_tail;

static void peer_enqueue_frame(const uint8_t *f, size_t len)
{
    if (g_peer_rx_head - g_peer_rx_tail >= PEER_RXQ_CAP || len > NET_MAX_FRAME)
        return;
    memcpy(g_peer_rxq[g_peer_rx_head % PEER_RXQ_CAP].data, f, len);
    g_peer_rxq[g_peer_rx_head % PEER_RXQ_CAP].len = len;
    g_peer_rx_head++;
}

static uint16_t rd_be16(const uint8_t *p)
{ return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr_be32(uint8_t *p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void peer_send_ipv4(uint8_t proto, uint32_t src, uint32_t dst,
                           const uint8_t *payload, size_t plen)
{
    uint8_t frame[NET_MAX_FRAME];
    size_t elen = eth_build(frame, sizeof(frame), GUEST_MAC, PEER_MAC, NET_ETH_TYPE_IPV4);
    size_t ilen = ipv4_build(frame + elen, sizeof(frame) - elen, src, dst, proto,
                             64, 0x1234, payload, plen);
    if (elen && ilen)
        peer_enqueue_frame(frame, elen + ilen);
}

static void peer_send_udp(uint32_t src_ip, uint16_t sport, uint32_t dst_ip,
                          uint16_t dport, const uint8_t *data, size_t dlen)
{
    uint8_t udp[NET_UDP_HLEN + 1472];
    wr_be16(udp + 0, sport);
    wr_be16(udp + 2, dport);
    wr_be16(udp + 4, (uint16_t)(NET_UDP_HLEN + dlen));
    wr_be16(udp + 6, 0);
    if (dlen) memcpy(udp + NET_UDP_HLEN, data, dlen);
    uint16_t cs = udp_checksum(src_ip, dst_ip, udp, NET_UDP_HLEN + dlen);
    wr_be16(udp + 6, cs);
    peer_send_ipv4(NET_IP_PROTO_UDP, src_ip, dst_ip, udp, NET_UDP_HLEN + dlen);
}

static void peer_send_tcp(uint32_t src_ip, uint16_t sport, uint32_t dst_ip,
                          uint16_t dport, uint32_t seq, uint32_t ack,
                          uint8_t flags, const uint8_t *data, size_t dlen)
{
    uint8_t seg[NET_TCP_HLEN + 1024];
    size_t hlen = tcp_build_header(seg, sizeof(seg), sport, dport, seq, ack,
                                   flags, 8192u, NULL, 0);
    if (dlen) memcpy(seg + hlen, data, dlen);
    uint16_t cs = tcp_checksum(src_ip, dst_ip, seg, hlen + dlen);
    wr_be16(seg + 16, cs);
    peer_send_ipv4(NET_IP_PROTO_TCP, src_ip, dst_ip, seg, hlen + dlen);
}

static uint32_t g_peer_tcp_seq = 0x50000000u;

static int fake_netdev_send(netdev_t *dev, const void *frame_v, size_t len)
{
    (void)dev;
    const uint8_t *frame = (const uint8_t *)frame_v;
    eth_hdr_t eh;
    if (eth_parse(frame, len, &eh) != 0)
        return 0;

    if (eh.type == NET_ETH_TYPE_ARP)
    {
        arp_pkt_t ap;
        if (arp_parse(frame + NET_ETH_HLEN, len - NET_ETH_HLEN, &ap) == 0 &&
            ap.op == NET_ARP_OP_REQUEST && ap.tpa == GW_IP)
        {
            uint8_t out[NET_ETH_HLEN + NET_ARP_PKT_LEN];
            eth_build(out, sizeof(out), ap.sha, PEER_MAC, NET_ETH_TYPE_ARP);
            arp_build(out + NET_ETH_HLEN, NET_ARP_PKT_LEN, NET_ARP_OP_REPLY,
                      PEER_MAC, GW_IP, ap.sha, ap.spa);
            peer_enqueue_frame(out, sizeof(out));
        }
        return 0;
    }

    if (eh.type != NET_ETH_TYPE_IPV4)
        return 0;
    ipv4_pkt_t ip;
    if (ipv4_parse(frame, len, &ip) != 0)
        return 0;

    if (ip.proto == NET_IP_PROTO_ICMP && ip.payload_len >= 8 &&
        ip.payload[0] == NET_ICMP_ECHO_REQUEST)
    {
        uint8_t rep[128];
        if (ip.payload_len <= sizeof(rep))
        {
            memcpy(rep, ip.payload, ip.payload_len);
            rep[0] = NET_ICMP_ECHO_REPLY;
            rep[2] = 0; rep[3] = 0;
            uint16_t cs = net_checksum(rep, ip.payload_len);
            wr_be16(rep + 2, cs);
            peer_send_ipv4(NET_IP_PROTO_ICMP, ip.dst, ip.src, rep, ip.payload_len);
        }
    }
    else if (ip.proto == NET_IP_PROTO_UDP && ip.payload_len >= NET_UDP_HLEN)
    {
        const uint16_t sport = rd_be16(ip.payload + 0);
        const uint16_t dport = rd_be16(ip.payload + 2);
        const uint16_t ulen = rd_be16(ip.payload + 4);
        if (ulen >= NET_UDP_HLEN && ulen <= ip.payload_len)
        {
            const uint8_t *udata = ip.payload + NET_UDP_HLEN;
            const size_t udlen = (size_t)(ulen - NET_UDP_HLEN);
            if (dport == 9999u)
            {
                /* UDP Echo */
                peer_send_udp(ip.dst, dport, ip.src, sport, udata, udlen);
            }
            else if (dport == 15353u && udlen >= 12)
            {
                /* Minimal RFC 1035 DNS responder */
                const uint16_t txid = rd_be16(udata + 0);
                size_t qend = 12;
                while (qend < udlen && udata[qend] != 0)
                    qend += 1u + udata[qend];
                if (qend + 5 <= udlen)
                {
                    const size_t qlen = (qend + 5) - 12;
                    uint8_t resp[256];
                    const int is_mupix =
                        (qlen >= 13 && udata[12] == 5 &&
                         memcmp(udata + 13, "mupix", 5) == 0);
                    wr_be16(resp + 0, txid);
                    wr_be16(resp + 2, is_mupix ? 0x8180u : 0x8183u);
                    wr_be16(resp + 4, 1u);
                    wr_be16(resp + 6, is_mupix ? 1u : 0u);
                    wr_be16(resp + 8, 0u);
                    wr_be16(resp + 10, 0u);
                    memcpy(resp + 12, udata + 12, qlen);
                    size_t rlen = 12 + qlen;
                    if (is_mupix)
                    {
                        wr_be16(resp + rlen + 0, 0xC00Cu);
                        wr_be16(resp + rlen + 2, 1u);
                        wr_be16(resp + rlen + 4, 1u);
                        wr_be32(resp + rlen + 6, 60u);
                        wr_be16(resp + rlen + 10, 4u);
                        wr_be32(resp + rlen + 12, GW_IP);
                        rlen += 16;
                    }
                    peer_send_udp(ip.dst, dport, ip.src, sport, resp, rlen);
                }
            }
        }
    }
    else if (ip.proto == NET_IP_PROTO_TCP)
    {
        tcp_hdr_t th;
        if (tcp_parse_header(ip.payload, ip.payload_len, &th) == 0 &&
            th.dst_port == 8080u)
        {
            if (th.flags & NET_TCP_SYN)
            {
                g_peer_tcp_seq = 0x50000000u;
                peer_send_tcp(ip.dst, th.dst_port, ip.src, th.src_port,
                              g_peer_tcp_seq, th.seq + 1u,
                              NET_TCP_SYN | NET_TCP_ACK, NULL, 0);
                g_peer_tcp_seq++;
            }
            else if (th.data_len > 0)
            {
                static const char body[] = "HTTP/1.0 200 OK\r\n\r\nhello-09d\n";
                const size_t blen = sizeof(body) - 1u;
                peer_send_tcp(ip.dst, th.dst_port, ip.src, th.src_port,
                              g_peer_tcp_seq, th.seq + (uint32_t)th.data_len,
                              NET_TCP_PSH | NET_TCP_ACK | NET_TCP_FIN,
                              (const uint8_t *)body, blen);
                g_peer_tcp_seq += (uint32_t)blen + 1u;
            }
            else if (th.flags & NET_TCP_FIN)
            {
                peer_send_tcp(ip.dst, th.dst_port, ip.src, th.src_port,
                              g_peer_tcp_seq, th.seq + 1u,
                              NET_TCP_ACK, NULL, 0);
            }
        }
    }
    return 0;
}

static int fake_netdev_poll(netdev_t *dev)
{
    int n = 0;
    g_net_ticks++;
    while (g_peer_rx_tail != g_peer_rx_head)
    {
        const unsigned idx = g_peer_rx_tail % PEER_RXQ_CAP;
        uint8_t copy[NET_MAX_FRAME];
        const size_t flen = g_peer_rxq[idx].len;
        memcpy(copy, g_peer_rxq[idx].data, flen);
        g_peer_rx_tail++;
        net_receive(dev, copy, flen);
        n++;
    }
    return n;
}

static void test_netclient_netsrv_e2e(void)
{
    printf("Testing: Suite 3 (real netclient.c <-> netsrv_core.c <-> libnet)...\n");

    net_set_tick_source(fake_net_ticks);
    dns_set_server(NET_IP4(10, 0, 2, 3));
    dns_set_server_port(53u);
    g_inject_ipc_err = 0;
    g_srv_open_fail = 0;
    g_peer_rx_head = g_peer_rx_tail = 0;

    netsrv_reset();
    netsrv_core_init(&g_srv_core, 10u);

    /* 3A: Server absent -> ENODEV */
    g_srv_open_fail = 1;
    TEST_ASSERT_EQ(netsrv_available(), 0, "netsrv_available == 0 when service missing");
    uint32_t rtt = 0;
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 1, &rtt), -1, "ping fails when service missing");
    TEST_ASSERT_EQ(HOST_ERRNO, ENODEV, "errno == ENODEV when service missing");

    /* 3B: Server present, NO NIC attached -> INFO flags=0, ops return ENODEV */
    g_srv_open_fail = 0;
    TEST_ASSERT_EQ(netsrv_available(), 1, "netsrv_available == 1 when service up");
    uint32_t ip = 0, mask = 0, gw = 0, did = 0, flags = 99;
    TEST_ASSERT_EQ(netsrv_info(&ip, &mask, &gw, &did, &flags), 0, "netsrv_info works without NIC");
    TEST_ASSERT_EQ(flags, 0u, "NIC_UP flag clear without NIC");
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 1, &rtt), -1, "ping fails without NIC");
    TEST_ASSERT_EQ(HOST_ERRNO, ENODEV, "ping without NIC -> ENODEV");
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_socket(NET_AF_INET, NET_SOCK_STREAM), -1, "socket fails without NIC");
    TEST_ASSERT_EQ(HOST_ERRNO, ENODEV, "socket without NIC -> ENODEV");

    /* 3C: Attach synthetic netdev_t */
    netdev_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.name = "eth0";
    memcpy(dev.mac, GUEST_MAC, NET_MAC_LEN);
    dev.ip = GUEST_IP;
    dev.netmask = NET_IP4(255, 255, 255, 0);
    dev.gateway = GW_IP;
    dev.send = fake_netdev_send;
    dev.poll = fake_netdev_poll;

    TEST_ASSERT_EQ(netsrv_core_attach(&g_srv_core, &dev, 5u, NET_INFO_FLAG_NET_V2),
                   0, "netsrv_core_attach succeeds");
    TEST_ASSERT_EQ(netsrv_info(&ip, &mask, &gw, &did, &flags), 0, "netsrv_info with NIC");
    TEST_ASSERT_EQ(ip, GUEST_IP, "reported IP matches");
    TEST_ASSERT_EQ(did, 5u, "reported dev_id matches");
    TEST_ASSERT_EQ(flags, NET_INFO_FLAG_NIC_UP | NET_INFO_FLAG_NET_V2, "reported NIC+net.v2 flags");

    /* 3D: ICMP Ping (ARP + Echo Reply) */
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 1u, &rtt), 0, "ICMP ping succeeds via netsrv");
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 2u, &rtt), 0, "second ICMP ping succeeds");

    /* 3E: DNS A lookup + NXDOMAIN on custom port 15353 */
    uint32_t res_ip = 0;
    TEST_ASSERT_EQ(netsrv_resolve_at("mupix.local", GW_IP, 15353u, &res_ip), 0,
                   "DNS A lookup mupix.local succeeds");
    TEST_ASSERT_EQ(res_ip, GW_IP, "DNS A record == 10.0.2.2");
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_resolve_at("nope.local", GW_IP, 15353u, &res_ip), -1,
                   "DNS NXDOMAIN returns -1");
    TEST_ASSERT_EQ(HOST_ERRNO, ENOENT, "DNS NXDOMAIN -> ENOENT");

    /* 3F: UDP BIND + SENDTO + RECVFROM echo + stale socket handle rejection */
    int ufd = netsrv_socket(NET_AF_INET, NET_SOCK_DGRAM);
    TEST_ASSERT(ufd > 0, "UDP socket created");
    TEST_ASSERT_EQ(netsrv_bind(ufd, 41234u), 0, "UDP bind 41234 succeeds");
    static const char umsg[] = "hello-udp-09d";
    TEST_ASSERT_EQ(netsrv_sendto_fd(ufd, GW_IP, 9999u, umsg, sizeof(umsg) - 1u), 0,
                   "UDP sendto_fd succeeds");
    char ubuf[64];
    uint32_t src_ip = 0;
    uint16_t src_port = 0;
    int un = netsrv_recvfrom_timeout(ufd, ubuf, sizeof(ubuf), 200u, &src_ip, &src_port);
    TEST_ASSERT_EQ(un, (int)(sizeof(umsg) - 1u), "UDP recvfrom byte count matches");
    ubuf[un > 0 ? un : 0] = '\0';
    TEST_ASSERT(strcmp(ubuf, umsg) == 0, "UDP echoed payload matches");
    TEST_ASSERT_EQ(src_ip, GW_IP, "UDP sender IP == 10.0.2.2");
    TEST_ASSERT_EQ(src_port, 9999u, "UDP sender port == 9999");
    TEST_ASSERT_EQ(netsrv_close(ufd), 0, "UDP close succeeds");

    /* Reusing closed socket handle must return -EBADF even after slot is reallocated! */
    int ufd2 = netsrv_socket(NET_AF_INET, NET_SOCK_DGRAM);
    TEST_ASSERT(ufd2 > 0 && ufd2 != ufd, "reallocated socket gets fresh generation");
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_bind(ufd, 41235u), -1, "stale socket handle rejected");
    TEST_ASSERT_EQ(HOST_ERRNO, EBADF, "stale socket handle -> EBADF");
    TEST_ASSERT_EQ(netsrv_close(ufd2), 0, "close ufd2");

    /* 3G: TCP CONNECT + SEND + RECV + EOF + CLOSE */
    int tfd = netsrv_socket(NET_AF_INET, NET_SOCK_STREAM);
    TEST_ASSERT(tfd > 0, "TCP socket created");
    TEST_ASSERT_EQ(netsrv_connect(tfd, GW_IP, 8080u), 0, "TCP connect 10.0.2.2:8080");
    static const char req[] = "GET /hello.txt HTTP/1.0\r\n\r\n";
    TEST_ASSERT_EQ(netsrv_send(tfd, req, sizeof(req) - 1u), (int)(sizeof(req) - 1u),
                   "TCP send full request");
    char hbuf[128];
    int hn = netsrv_recv_timeout(tfd, hbuf, sizeof(hbuf) - 1u, 200u);
    TEST_ASSERT(hn > 0, "TCP recv received HTTP response");
    hbuf[hn > 0 ? hn : 0] = '\0';
    TEST_ASSERT(strstr(hbuf, "200 OK") != NULL && strstr(hbuf, "hello-09d") != NULL,
                "TCP HTTP payload matches");
    TEST_ASSERT_EQ(netsrv_recv_timeout(tfd, hbuf, sizeof(hbuf), 50u), 0,
                   "TCP orderly EOF returns 0");
    TEST_ASSERT_EQ(netsrv_close(tfd), 0, "TCP close succeeds");

    /* 3H: NIC detach mid-life bumps server_gen -> old sockets get -ENODEV */
    int stale_s = netsrv_socket(NET_AF_INET, NET_SOCK_DGRAM);
    TEST_ASSERT(stale_s > 0, "allocate socket before NIC detach");
    netsrv_core_detach(&g_srv_core);
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_bind(stale_s, 42000u), -1, "bind on detached NIC fails");
    TEST_ASSERT_EQ(HOST_ERRNO, ENODEV, "detached NIC bumps server_gen -> ENODEV");

    /* Re-attach NIC: old socket STILL rejected (new server_gen), new socket works! */
    TEST_ASSERT_EQ(netsrv_core_attach(&g_srv_core, &dev, 6u, NET_INFO_FLAG_NET_V2),
                   0, "re-attach NIC succeeds");
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_bind(stale_s, 42000u), -1, "pre-detach handle still rejected after re-attach");
    TEST_ASSERT_EQ(HOST_ERRNO, ENODEV, "pre-detach handle -> ENODEV");
    int fresh_s = netsrv_socket(NET_AF_INET, NET_SOCK_DGRAM);
    TEST_ASSERT(fresh_s > 0, "fresh socket succeeds after NIC re-attach");
    TEST_ASSERT_EQ(netsrv_close(fresh_s), 0, "close fresh socket");

    /* 3I: Server crash (-EPIPE) resets client + timeout (-ETIMEDOUT) */
    g_inject_ipc_err = EPIPE;
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 3u, &rtt), -1, "server crash returns -1");
    TEST_ASSERT_EQ(HOST_ERRNO, EPIPE, "server crash -> EPIPE");

    g_inject_ipc_err = ETIMEDOUT;
    HOST_ERRNO = 0;
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 4u, &rtt), -1, "server stall returns -1");
    TEST_ASSERT_EQ(HOST_ERRNO, ETIMEDOUT, "server stall -> ETIMEDOUT");

    g_inject_ipc_err = 0;
    TEST_ASSERT_EQ(netsrv_ping(GW_IP, 5u, &rtt), 0,
                   "client transparently reconnects after -EPIPE reset");
}

int main(void)
{
    printf("=== MUPIX 0.9-D Userspace Network Stack & Scoped PCI Tests ===\n");
    test_scoped_pci_and_virtio_net_core();
    test_netclient_netsrv_e2e();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
