// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int *__errno_location(void);
#define HOST_ERRNO (*__errno_location())

/*
 * Real-code end-to-end host integration test for MUPIX 0.8-B:
 *   Standalone Modular xHCI 1.1/1.2 Host Controller & USB Core (drivers/xhci)
 *
 * Compiles and links the REAL:
 *   - drivers/xhci/xhci_core.c        (strictly public SDK headers, ZERO kernel headers!)
 *   - libc/src/usb_core.c             (USB Core descriptor & string parser)
 *   - libc/src/driver_sdk.c           (Driver SDK runtime)
 *   - user/drvmgr/drvmgr_core.c       (Driver Manager manifest upgrade & matching)
 *   - kernel/device/device.c          (Dynamic Device Manager, claims, IRQ, DMA quarantine)
 *   - kernel/mm/shmem.c               (Device-scoped DMA & quarantine)
 *   - kernel/object/object.c          (Object handles & refcounting)
 *   - kernel/mm/vma.c                 (VMA list)
 *   - kernel/time/time_math.c         (Tick math)
 *   - kernel/syscall/errno.c          (Errno mapping)
 */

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
#include <svc_ipc.h>
#include <mupix_driver.h>
#include <usb_core.h>
#include "user/drvmgr/drvmgr_core.h"
#include "drivers/xhci/xhci_core.h"

extern int sdk_real_mmio_read8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t *out);
extern int sdk_real_mmio_read16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t *out);
extern int sdk_real_mmio_read32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t *out);
extern int sdk_real_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val);
extern int sdk_real_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val);
extern int sdk_real_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val);

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_BEGIN(name) printf("Testing: %s...\n", name)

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
/* Synthetic 64-bit guest-physical PMM arena                           */
/* ------------------------------------------------------------------ */

#define HOST_PMM_PAGES    2048u
#define SIM_PMM_PHYS_BASE 0x200000000ULL /* Above 4 GiB to exercise 64-bit TRB/DCBAA PAs! */

static uint8_t g_pmm_arena[HOST_PMM_PAGES * 4096u] __attribute__((aligned(4096)));
static uint8_t g_pmm_used[HOST_PMM_PAGES];
static pthread_mutex_t g_pmm_mtx = PTHREAD_MUTEX_INITIALIZER;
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
    pthread_mutex_lock(&g_pmm_mtx);
    memset(g_pmm_used, 0, sizeof(g_pmm_used));
    memset(g_pmm_arena, 0, sizeof(g_pmm_arena));
    g_pmm_live_pages = 0;
    pthread_mutex_unlock(&g_pmm_mtx);
}

static int pmm_live_count(void)
{
    pthread_mutex_lock(&g_pmm_mtx);
    int n = g_pmm_live_pages;
    pthread_mutex_unlock(&g_pmm_mtx);
    return n;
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
    pthread_mutex_lock(&g_pmm_mtx);
    for (size_t start = 0; start + count <= HOST_PMM_PAGES; start++)
    {
        bool ok = true;
        for (size_t i = 0; i < count; i++)
        {
            if (g_pmm_used[start + i])
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            for (size_t i = 0; i < count; i++)
                g_pmm_used[start + i] = 1;
            g_pmm_live_pages += (int)count;
            *out_base = (phys_addr_t)(SIM_PMM_PHYS_BASE + start * 4096ULL);
            pthread_mutex_unlock(&g_pmm_mtx);
            return true;
        }
    }
    pthread_mutex_unlock(&g_pmm_mtx);
    return false;
}

bool pmm_free(phys_addr_t addr)
{
    const uint64_t p = (uint64_t)addr;
    if (p < SIM_PMM_PHYS_BASE ||
        p >= SIM_PMM_PHYS_BASE + (uint64_t)sizeof(g_pmm_arena) ||
        ((p - SIM_PMM_PHYS_BASE) & 4095ULL) != 0)
        return false;
    const size_t idx = (size_t)((p - SIM_PMM_PHYS_BASE) / 4096ULL);
    pthread_mutex_lock(&g_pmm_mtx);
    bool freed = false;
    if (g_pmm_used[idx])
    {
        g_pmm_used[idx] = 0;
        g_pmm_live_pages--;
        freed = true;
    }
    pthread_mutex_unlock(&g_pmm_mtx);
    return freed;
}

/* ------------------------------------------------------------------ */
/* Kernel allocator, paging, scheduler & process/FD stubs              */
/* ------------------------------------------------------------------ */

static int g_live_kmallocs = 0;

void *kmalloc(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (p)
        __atomic_add_fetch(&g_live_kmallocs, 1, __ATOMIC_ACQ_REL);
    return p;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    __atomic_sub_fetch(&g_live_kmallocs, 1, __ATOMIC_ACQ_REL);
    free(ptr);
}

void panic(const char *msg)
{
    fprintf(stderr, "KERNEL PANIC: %s\n", msg ? msg : "(null)");
    abort();
}

void console_puts(const char *s) { (void)s; }
void console_putdec(uint32_t v) { (void)v; }
void console_put_hex(uintptr_t v) { (void)v; }

phys_addr_t paging_current_dir_phys(void) { return 0x1000u; }
bool paging_user_range_ok(uintptr_t addr, size_t len, bool write)
{
    (void)write;
    return addr != 0 && len > 0;
}
bool paging_user_range_free(uintptr_t addr, size_t len)
{
    return addr != 0 && len > 0;
}
int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags)
{
    (void)vaddr; (void)paddr; (void)flags;
    return 0;
}
void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    (void)dir_phys; (void)vaddr; (void)len;
}

static _Thread_local sched_task_t *g_current_task = NULL;
static _Thread_local uint64_t g_tls_last_dma_pa = 0;

sched_task_t *sched_get_current(void) { return g_current_task; }
task_t *task_get_current(void) { return g_current_task; }
process_t *current_proc(void) { return g_current_task ? g_current_task->proc : NULL; }

void sched_block_prepare(wait_queue_t *wq) { (void)wq; }
void sched_block_timeout(wait_queue_t *wq, uint32_t ticks) { (void)wq; (void)ticks; }
int sched_block_finish(void) { return -ETIMEDOUT; }
sched_task_t *sched_wq_pop(wait_queue_t *wq) { (void)wq; return NULL; }
void sched_wake(sched_task_t *t, int status) { (void)t; (void)status; }

static process_t *make_proc(uint32_t pid, uint32_t uid)
{
    process_t *p = calloc(1, sizeof(*p));
    p->pid = pid;
    p->cred = cred_alloc_initial();
    if (!p->cred)
        abort();
    p->cred->uid = p->cred->euid = p->cred->suid = uid;
    if (uid == 0)
        cred_set_caps(p->cred, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, 0);
    p->cred_lock = (spinlock_t)SPINLOCK_INIT;
    p->refcount = 1;
    p->fd_lock = (spinlock_t)SPINLOCK_INIT;
    p->mm_lock = (spinlock_t)SPINLOCK_INIT;
    p->objects = calloc(1, sizeof(object_handle_table_t));
    object_handle_table_init(p->objects);
    return p;
}

static void destroy_proc(process_t *p)
{
    if (!p)
        return;
    p->has_exited = 1;
    if (p->objects)
    {
        object_handle_table_destroy(p->objects);
        free(p->objects);
        p->objects = NULL;
    }
    while (p->vmas)
    {
        vma_t *n = p->vmas;
        p->vmas = n->next;
        if (n->kind == VMA_KIND_DEVICE && n->object)
            device_mmio_on_vma_release(n->object, p);
        if (n->object)
            object_dereference(n->object);
        kfree(n);
    }
    cred_put(p->cred);
    p->cred = NULL;
    free(p);
}

static sched_task_t *make_task(process_t *p)
{
    sched_task_t *t = calloc(1, sizeof(*t));
    t->pid = p->pid;
    t->proc = p;
    return t;
}

static int fd_slot_alloc(const process_t *p)
{
    for (int i = 0; i < FD_MAX; i++)
        if (p->fd_map[i] == OBJECT_HANDLE_INVALID)
            return i;
    return -1;
}

int fd_get_object_err(int fd, uint32_t access, object_header_t **out)
{
    process_t *p = current_proc();
    object_header_t *obj = NULL;
    uint32_t granted = 0;

    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!p || !p->objects || fd < 0 || fd >= FD_MAX)
        return -EBADF;
    spin_lock(&p->fd_lock);
    if (p->fd_map[fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock(&p->fd_lock);
        return -EBADF;
    }
    if (object_handle_lookup(p->objects, p->fd_map[fd], &obj, &granted) != OBJ_OK || !obj)
    {
        spin_unlock(&p->fd_lock);
        return -EBADF;
    }
    if ((access & ~granted) != 0)
    {
        spin_unlock(&p->fd_lock);
        return -EACCES;
    }
    object_reference(obj);
    spin_unlock(&p->fd_lock);
    *out = obj;
    return 0;
}

object_header_t *fd_get_object(int fd, uint32_t access)
{
    object_header_t *obj = NULL;
    return fd_get_object_err(fd, access, &obj) == 0 ? obj : NULL;
}

int fd_install_object(object_header_t *object, uint32_t granted_access)
{
    process_t *p = current_proc();
    handle_t h = OBJECT_HANDLE_INVALID;
    int fd;

    if (!p || !p->objects || !object)
        return -EINVAL;
    spin_lock(&p->fd_lock);
    fd = fd_slot_alloc(p);
    if (fd < 0)
    {
        spin_unlock(&p->fd_lock);
        return -EMFILE;
    }
    int rc = object_handle_insert_granted(p->objects, object, granted_access, &h);
    if (rc != OBJ_OK)
    {
        spin_unlock(&p->fd_lock);
        return (rc == OBJ_ERR_NO_MEMORY) ? -EMFILE : errno_from_object(rc);
    }
    p->fd_map[fd] = h;
    spin_unlock(&p->fd_lock);
    return fd;
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    process_t *p = current_proc();
    handle_t h = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;
    int fd;

    if (!p || !p->objects || !dir || !name)
        return -EBADF;
    spin_lock(&p->fd_lock);
    fd = fd_slot_alloc(p);
    if (fd < 0)
    {
        spin_unlock(&p->fd_lock);
        return -EMFILE;
    }
    int rc = object_open(dir, name, access, p->cred, p->objects, &h, &granted);
    if (rc != OBJ_OK)
    {
        spin_unlock(&p->fd_lock);
        return errno_from_object(rc);
    }
    p->fd_map[fd] = h;
    spin_unlock(&p->fd_lock);
    return fd;
}

static int host_close_fd(process_t *p, int fd)
{
    object_header_t *obj = NULL;
    uint32_t granted = 0;

    if (!p || !p->objects || fd < 0 || fd >= FD_MAX)
        return -EBADF;
    spin_lock(&p->fd_lock);
    if (p->fd_map[fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock(&p->fd_lock);
        return -EBADF;
    }
    int rc = object_close_detach(p->objects, p->fd_map[fd], &obj, &granted);
    p->fd_map[fd] = OBJECT_HANDLE_INVALID;
    spin_unlock(&p->fd_lock);
    if (rc != OBJ_OK)
        return errno_from_object(rc);
    object_close_finish(obj, granted);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Simulated xHCI 1.2 Hardware Controller + Virtual USB Devices        */
/* ------------------------------------------------------------------ */

#define SIM_XHCI_MAX       6
#define SIM_XHCI_MMIO_SIZE 0x4000u
#define SIM_XHCI_CAP_LEN   0x40u
#define SIM_XHCI_RTS_OFF   0x1000u
#define SIM_XHCI_DB_OFF    0x2000u
#define SIM_XHCI_XECP_OFF  0x3000u
#define SIM_XHCI_PORTS     4u
#define SIM_XHCI_SLOTS     16u

typedef struct sim_usb_dev
{
    int               attached;
    uint8_t           speed;
    usb_device_desc_t dev_desc;
    uint8_t           cfg_desc[256];
    uint16_t          cfg_len;
    char              mfg[32];
    char              prod[32];

    uint8_t           configured;
    uint8_t           hid_report[8];
    uint8_t           bulk_buf[4096];
    uint32_t          bulk_len;
    uint8_t           stall_next_bulk;
    uint8_t           halted_dci[32];
    uint8_t           short_pkt_len;
} sim_usb_dev_t;

typedef struct sim_xhci_ep_ring
{
    int      active;
    uint64_t deq_pa;
    uint8_t  cycle;
    uint16_t max_packet;
} sim_xhci_ep_ring_t;

typedef struct sim_xhci_slot
{
    int                 allocated;
    uint8_t             port;
    sim_xhci_ep_ring_t  eps[32];
} sim_xhci_slot_t;

typedef struct sim_xhci_hw
{
    int             in_use;
    uint64_t        mmio_base;
    uint32_t        mmio_size;
    uint32_t        irq;
    uint32_t        ctx_size; /* 32 or 64 */
    uint32_t        max_scratchpads;
    uint32_t        pagesize_reg;
    uint32_t        legsup_reg;
    uint32_t        legctlsts_reg;

    /* Operational / Runtime state. */
    uint32_t        usbcmd;
    uint32_t        usbsts;
    uint32_t        config_reg;
    uint64_t        dcbaap;
    uint64_t        crcr;
    uint64_t        cmd_deq_pa;
    uint8_t         cmd_cycle;

    uint32_t        iman;
    uint32_t        erstsz;
    uint64_t        erstba;
    uint64_t        erdp;
    uint64_t        ev_ring_base;
    uint32_t        ev_ring_size;
    uint32_t        ev_enqueue;
    uint8_t         ev_cycle;

    uint32_t        portsc[SIM_XHCI_PORTS + 1u];
    sim_usb_dev_t   ports[SIM_XHCI_PORTS + 1u];
    sim_xhci_slot_t slots[SIM_XHCI_SLOTS + 1u];

    /* Diagnostics & fault-injection flags. */
    uint32_t        reset_count;
    uint32_t        eval_ctx_count;
    uint32_t        config_ep_count;
    uint32_t        reset_ep_count;
    uint32_t        disable_slot_count;
    uint32_t        irqs_fired;
    uint8_t         inject_psc_once;
    uint8_t         hang_reset;
    uint8_t         drop_next_xfer;
    uint8_t         inject_hse;

    pthread_mutex_t lock;
    uint8_t         mmio_regs[SIM_XHCI_MMIO_SIZE] __attribute__((aligned(4096)));
} sim_xhci_hw_t;

static sim_xhci_hw_t g_xhci[SIM_XHCI_MAX];

static void wr32_le(uint8_t *b, size_t off, uint32_t v)
{
    b[off + 0] = (uint8_t)(v & 0xFFu);
    b[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    b[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    b[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64_le(uint8_t *b, size_t off, uint64_t v)
{
    wr32_le(b, off, (uint32_t)(v & 0xFFFFFFFFu));
    wr32_le(b, off + 4, (uint32_t)(v >> 32));
}

static void xhci_sync_regs(sim_xhci_hw_t *h)
{
    const uint32_t hcs1 = (SIM_XHCI_PORTS << 24) | (1u << 8) | SIM_XHCI_SLOTS;
    const uint32_t sp_hi = (h->max_scratchpads >> 5) & 0x1Fu;
    const uint32_t sp_lo = h->max_scratchpads & 0x1Fu;
    const uint32_t hcs2 = (sp_hi << 21) | (sp_lo << 27);
    const uint32_t hcc1 = 1u | (h->ctx_size == 64u ? (1u << 2) : 0u) |
                          ((SIM_XHCI_XECP_OFF >> 2) << 16);

    wr32_le(h->mmio_regs, XHCI_CAP_CAPLENGTH, (0x0120u << 16) | SIM_XHCI_CAP_LEN);
    wr32_le(h->mmio_regs, XHCI_CAP_HCSPARAMS1, hcs1);
    wr32_le(h->mmio_regs, XHCI_CAP_HCSPARAMS2, hcs2);
    wr32_le(h->mmio_regs, XHCI_CAP_HCCPARAMS1, hcc1);
    wr32_le(h->mmio_regs, XHCI_CAP_DBOFF, SIM_XHCI_DB_OFF);
    wr32_le(h->mmio_regs, XHCI_CAP_RTSOFF, SIM_XHCI_RTS_OFF);

    wr32_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_USBCMD, h->usbcmd);
    wr32_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_USBSTS, h->usbsts);
    wr32_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_PAGESIZE, h->pagesize_reg);
    wr64_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_CRCR, h->crcr);
    wr64_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_DCBAAP, h->dcbaap);
    wr32_le(h->mmio_regs, SIM_XHCI_CAP_LEN + XHCI_OP_CONFIG, h->config_reg);

    for (uint32_t p = 1u; p <= SIM_XHCI_PORTS; p++)
    {
        wr32_le(h->mmio_regs,
                SIM_XHCI_CAP_LEN + XHCI_OP_PORTSC_BASE + (p - 1u) * XHCI_OP_PORT_STRIDE,
                h->portsc[p]);
    }

    const uint32_t ir0 = SIM_XHCI_RTS_OFF + XHCI_IR0_OFF;
    wr32_le(h->mmio_regs, ir0 + XHCI_IR_IMAN, h->iman);
    wr32_le(h->mmio_regs, ir0 + XHCI_IR_ERSTSZ, h->erstsz);
    wr64_le(h->mmio_regs, ir0 + XHCI_IR_ERSTBA, h->erstba);
    wr64_le(h->mmio_regs, ir0 + XHCI_IR_ERDP, h->erdp);

    wr32_le(h->mmio_regs, SIM_XHCI_XECP_OFF, h->legsup_reg);
    wr32_le(h->mmio_regs, SIM_XHCI_XECP_OFF + 4u, h->legctlsts_reg);
}

static sim_xhci_hw_t *xhci_hw_create(uint64_t mmio_base, uint32_t irq,
                                     uint32_t ctx_size, uint32_t scratchpads,
                                     int bios_owned)
{
    for (int i = 0; i < SIM_XHCI_MAX; i++)
    {
        if (!g_xhci[i].in_use)
        {
            sim_xhci_hw_t *h = &g_xhci[i];
            memset(h, 0, sizeof(*h));
            pthread_mutex_init(&h->lock, NULL);
            h->in_use = 1;
            h->mmio_base = mmio_base;
            h->mmio_size = SIM_XHCI_MMIO_SIZE;
            h->irq = irq;
            h->ctx_size = ctx_size;
            h->max_scratchpads = scratchpads;
            h->pagesize_reg = 1u; /* 4 KiB supported */
            h->usbsts = XHCI_STS_HCH;
            h->legsup_reg = XHCI_XECP_LEGSUP | (bios_owned ? XHCI_LEGSUP_BIOS : 0u);
            h->legctlsts_reg = bios_owned ? 0x00000001u : 0u;
            for (uint32_t p = 1u; p <= SIM_XHCI_PORTS; p++)
                h->portsc[p] = XHCI_PORTSC_PP;
            xhci_sync_regs(h);
            return h;
        }
    }
    return NULL;
}

static void xhci_hw_reset_all(void)
{
    for (int i = 0; i < SIM_XHCI_MAX; i++)
    {
        if (g_xhci[i].in_use)
            pthread_mutex_destroy(&g_xhci[i].lock);
        g_xhci[i].in_use = 0;
    }
}

static sim_xhci_hw_t *xhci_hw_find(uint64_t mmio_base)
{
    for (int i = 0; i < SIM_XHCI_MAX; i++)
    {
        if (g_xhci[i].in_use && g_xhci[i].mmio_base == mmio_base)
            return &g_xhci[i];
    }
    return NULL;
}

static void sim_attach_hid_kbd(sim_xhci_hw_t *h, uint32_t port)
{
    sim_usb_dev_t *d = &h->ports[port];
    memset(d, 0, sizeof(*d));
    d->attached = 1;
    d->speed = USB_SPEED_FULL;
    d->dev_desc.bLength = 18;
    d->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    d->dev_desc.bcdUSB = 0x0200u;
    d->dev_desc.bMaxPacketSize0 = 64u; /* Forces FS Evaluate Context upgrade from 8 -> 64! */
    d->dev_desc.idVendor = 0x046Du;
    d->dev_desc.idProduct = 0xC31Cu;
    d->dev_desc.bcdDevice = 0x0100u;
    d->dev_desc.iManufacturer = 1;
    d->dev_desc.iProduct = 2;
    d->dev_desc.bNumConfigurations = 1;
    snprintf(d->mfg, sizeof(d->mfg), "Logitech");
    snprintf(d->prod, sizeof(d->prod), "USB Keyboard");

    /* Config (9) + Interface (9, 03:01:01) + HID (9) + Endpoint 0x81 INTR IN (7) = 34 bytes. */
    const uint8_t cfg[] = {
        9, USB_DESC_CONFIG, 34, 0, 1, 1, 0, 0xA0, 50,
        9, USB_DESC_INTERFACE, 0, 0, 1, 0x03, 0x01, 0x01, 0,
        9, USB_DESC_HID, 0x11, 0x01, 0, 1, 0x22, 63, 0,
        7, USB_DESC_ENDPOINT, 0x81, USB_EP_TYPE_INTR, 8, 0, 10,
    };
    memcpy(d->cfg_desc, cfg, sizeof(cfg));
    d->cfg_len = sizeof(cfg);
    /* Sample HID boot keyboard report: Left-Shift + 'A' (0x04). */
    d->hid_report[0] = 0x02u;
    d->hid_report[2] = 0x04u;

    /* USB 2.0 FS port: connected (CCS=1), NOT enabled until Port Reset (PR)! */
    h->portsc[port] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | XHCI_PORTSC_CSC |
                      ((uint32_t)USB_SPEED_FULL << 10);
    xhci_sync_regs(h);
}

static void sim_attach_ss_msc(sim_xhci_hw_t *h, uint32_t port)
{
    sim_usb_dev_t *d = &h->ports[port];
    memset(d, 0, sizeof(*d));
    d->attached = 1;
    d->speed = USB_SPEED_SUPER;
    d->dev_desc.bLength = 18;
    d->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    d->dev_desc.bcdUSB = 0x0300u;
    d->dev_desc.bMaxPacketSize0 = 9u; /* 2^9 = 512 for USB 3.0 */
    d->dev_desc.idVendor = 0x0781u;
    d->dev_desc.idProduct = 0x5583u;
    d->dev_desc.bcdDevice = 0x0100u;
    d->dev_desc.iManufacturer = 1;
    d->dev_desc.iProduct = 2;
    d->dev_desc.bNumConfigurations = 1;
    snprintf(d->mfg, sizeof(d->mfg), "SanDisk");
    snprintf(d->prod, sizeof(d->prod), "Ultra Fit USB 3.0");

    /* Config (9) + Interface (9, 08:06:50) + EP 0x02 BULK OUT (7) + EP 0x82 BULK IN (7) = 32 bytes. */
    const uint8_t cfg[] = {
        9, USB_DESC_CONFIG, 32, 0, 1, 1, 0, 0x80, 100,
        9, USB_DESC_INTERFACE, 0, 0, 2, 0x08, 0x06, 0x50, 0,
        7, USB_DESC_ENDPOINT, 0x02, USB_EP_TYPE_BULK, 0x00, 0x04, 0, /* mps=1024 */
        7, USB_DESC_ENDPOINT, 0x82, USB_EP_TYPE_BULK, 0x00, 0x04, 0, /* mps=1024 */
    };
    memcpy(d->cfg_desc, cfg, sizeof(cfg));
    d->cfg_len = sizeof(cfg);

    /* USB 3.0 SS port: auto-enabled on attach (CCS=1, PED=1)! */
    h->portsc[port] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | XHCI_PORTSC_PED |
                      XHCI_PORTSC_CSC | ((uint32_t)USB_SPEED_SUPER << 10);
    xhci_sync_regs(h);
}

static void sim_attach_hid_mouse(sim_xhci_hw_t *h, uint32_t port)
{
    sim_usb_dev_t *d = &h->ports[port];
    memset(d, 0, sizeof(*d));
    d->attached = 1;
    d->speed = USB_SPEED_LOW;
    d->dev_desc.bLength = 18;
    d->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    d->dev_desc.bcdUSB = 0x0110u;
    d->dev_desc.bMaxPacketSize0 = 8u;
    d->dev_desc.idVendor = 0x046Du;
    d->dev_desc.idProduct = 0xC077u;
    d->dev_desc.iManufacturer = 1;
    d->dev_desc.iProduct = 2;
    d->dev_desc.bNumConfigurations = 1;
    snprintf(d->mfg, sizeof(d->mfg), "Logitech");
    snprintf(d->prod, sizeof(d->prod), "Optical Mouse");

    const uint8_t cfg[] = {
        9, USB_DESC_CONFIG, 25, 0, 1, 1, 0, 0xA0, 50,
        9, USB_DESC_INTERFACE, 0, 0, 1, 0x03, 0x01, 0x02, 0,
        7, USB_DESC_ENDPOINT, 0x81, USB_EP_TYPE_INTR, 4, 0, 10,
    };
    memcpy(d->cfg_desc, cfg, sizeof(cfg));
    d->cfg_len = sizeof(cfg);

    h->portsc[port] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | XHCI_PORTSC_CSC |
                      ((uint32_t)USB_SPEED_LOW << 10);
    xhci_sync_regs(h);
}

static void sim_detach_port(sim_xhci_hw_t *h, uint32_t port)
{
    pthread_mutex_lock(&h->lock);
    h->ports[port].attached = 0;
    h->portsc[port] = XHCI_PORTSC_PP | XHCI_PORTSC_CSC;
    xhci_sync_regs(h);
    pthread_mutex_unlock(&h->lock);
}

static void xhci_hw_push_event(sim_xhci_hw_t *h, uint64_t param,
                               uint32_t status, uint32_t control)
{
    if (h->ev_ring_base == 0 || h->ev_ring_size == 0)
        return;
    xhci_trb_t *ring = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)h->ev_ring_base);
    if (!ring)
        return;

    xhci_trb_t *e = &ring[h->ev_enqueue];
    e->param = param;
    e->status = status;
    __atomic_store_n(&e->control, (control & ~XHCI_TRB_CYCLE) | (h->ev_cycle & 1u),
                     __ATOMIC_RELEASE);

    h->ev_enqueue++;
    if (h->ev_enqueue >= h->ev_ring_size)
    {
        h->ev_enqueue = 0;
        h->ev_cycle ^= 1u;
    }
    h->usbsts |= XHCI_STS_EINT;
    h->iman |= XHCI_IMAN_IP;
}

static void encode_utf16_desc(const char *s, uint8_t *out, uint32_t max_len,
                              uint32_t *out_len)
{
    size_t slen = strlen(s);
    uint32_t dlen = (uint32_t)(2u + slen * 2u);
    if (dlen > max_len)
    {
        dlen = max_len & ~1u;
        slen = (dlen >= 2u) ? (dlen - 2u) / 2u : 0;
    }
    out[0] = (uint8_t)dlen;
    out[1] = USB_DESC_STRING;
    for (size_t i = 0; i < slen; i++)
    {
        out[2u + i * 2u] = (uint8_t)s[i];
        out[2u + i * 2u + 1u] = 0;
    }
    *out_len = dlen;
}

static void xhci_hw_process_cmd_ring(sim_xhci_hw_t *h, int *fire_irq)
{
    for (uint32_t guard = 0; guard < 64u; guard++)
    {
        xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)h->cmd_deq_pa);
        if (!t)
            return;
        const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
        if ((ctrl & XHCI_TRB_CYCLE) != h->cmd_cycle)
            return;

        const uint64_t trb_pa = h->cmd_deq_pa;
        const uint32_t type = (ctrl >> 10) & 0x3Fu;

        if (type == XHCI_TRB_LINK)
        {
            h->cmd_deq_pa = t->param & ~0xFULL;
            if (ctrl & XHCI_TRB_TC)
                h->cmd_cycle ^= 1u;
            continue;
        }

        h->cmd_deq_pa += 16ULL;

        if (h->inject_psc_once)
        {
            h->inject_psc_once = 0;
            xhci_hw_push_event(h, (1ULL << 24), (XHCI_COMP_SUCCESS << 24),
                               (XHCI_TRB_PORT_STATUS_CHG << 10));
        }

        uint32_t comp = XHCI_COMP_SUCCESS;
        uint8_t rep_slot = (uint8_t)((ctrl >> 24) & 0xFFu);

        switch (type)
        {
        case XHCI_TRB_NOOP_CMD:
            break;

        case XHCI_TRB_ENABLE_SLOT:
            rep_slot = 0;
            for (uint32_t s = 1u; s <= SIM_XHCI_SLOTS; s++)
            {
                if (!h->slots[s].allocated)
                {
                    memset(&h->slots[s], 0, sizeof(h->slots[s]));
                    h->slots[s].allocated = 1;
                    rep_slot = (uint8_t)s;
                    break;
                }
            }
            if (rep_slot == 0)
                comp = 9u; /* No Slots Available */
            break;

        case XHCI_TRB_DISABLE_SLOT:
            if (rep_slot >= 1u && rep_slot <= SIM_XHCI_SLOTS &&
                h->slots[rep_slot].allocated)
            {
                memset(&h->slots[rep_slot], 0, sizeof(h->slots[rep_slot]));
                h->disable_slot_count++;
            }
            else
            {
                comp = 11u; /* Slot Not Enabled */
            }
            break;

        case XHCI_TRB_ADDRESS_DEVICE:
        {
            uint8_t *in_ctx = (uint8_t *)test_phys_to_virt((phys_addr_t)t->param);
            if (!in_ctx || rep_slot == 0 || rep_slot > SIM_XHCI_SLOTS ||
                !h->slots[rep_slot].allocated)
            {
                comp = XHCI_COMP_TRB_ERR;
                break;
            }
            const uint32_t *slot_ctx = (const uint32_t *)(in_ctx + h->ctx_size * 1u);
            const uint32_t *ep0_ctx  = (const uint32_t *)(in_ctx + h->ctx_size * 2u);
            const uint8_t port = (uint8_t)((slot_ctx[1] >> 16) & 0xFFu);
            const uint64_t tr_ptr = (uint64_t)ep0_ctx[2] | ((uint64_t)ep0_ctx[3] << 32);

            h->slots[rep_slot].port = port;
            h->slots[rep_slot].eps[1].active = 1;
            h->slots[rep_slot].eps[1].deq_pa = tr_ptr & ~0xFULL;
            h->slots[rep_slot].eps[1].cycle  = (uint8_t)(tr_ptr & 1u);
            h->slots[rep_slot].eps[1].max_packet = (uint16_t)(ep0_ctx[1] >> 16);
            break;
        }

        case XHCI_TRB_EVAL_CONTEXT:
        {
            uint8_t *in_ctx = (uint8_t *)test_phys_to_virt((phys_addr_t)t->param);
            if (in_ctx && rep_slot >= 1u && rep_slot <= SIM_XHCI_SLOTS)
            {
                const uint32_t *ep0_ctx = (const uint32_t *)(in_ctx + h->ctx_size * 2u);
                h->slots[rep_slot].eps[1].max_packet = (uint16_t)(ep0_ctx[1] >> 16);
                h->eval_ctx_count++;
            }
            break;
        }

        case XHCI_TRB_CONFIG_ENDPOINT:
        {
            uint8_t *in_ctx = (uint8_t *)test_phys_to_virt((phys_addr_t)t->param);
            if (!in_ctx || rep_slot == 0 || rep_slot > SIM_XHCI_SLOTS)
            {
                comp = XHCI_COMP_TRB_ERR;
                break;
            }
            const uint32_t *icc = (const uint32_t *)in_ctx;
            const uint32_t add = icc[1];
            for (uint32_t dci = 2u; dci < 32u; dci++)
            {
                if (!(add & (1u << dci)))
                    continue;
                const uint32_t *ep_ctx = (const uint32_t *)(in_ctx + (1u + dci) * h->ctx_size);
                const uint64_t tr_ptr = (uint64_t)ep_ctx[2] | ((uint64_t)ep_ctx[3] << 32);
                h->slots[rep_slot].eps[dci].active = 1;
                h->slots[rep_slot].eps[dci].deq_pa = tr_ptr & ~0xFULL;
                h->slots[rep_slot].eps[dci].cycle  = (uint8_t)(tr_ptr & 1u);
                h->slots[rep_slot].eps[dci].max_packet = (uint16_t)(ep_ctx[1] >> 16);
            }
            h->config_ep_count++;
            break;
        }

        case XHCI_TRB_RESET_ENDPOINT:
        {
            const uint8_t dci = (uint8_t)((ctrl >> 16) & 0x1Fu);
            if (rep_slot >= 1u && rep_slot <= SIM_XHCI_SLOTS && dci < 32u)
            {
                const uint8_t p = h->slots[rep_slot].port;
                if (p >= 1u && p <= SIM_XHCI_PORTS)
                    h->ports[p].halted_dci[dci] = 0;
                h->reset_ep_count++;
            }
            break;
        }

        case XHCI_TRB_SET_TR_DEQUEUE:
        {
            const uint8_t dci = (uint8_t)((ctrl >> 16) & 0x1Fu);
            if (rep_slot >= 1u && rep_slot <= SIM_XHCI_SLOTS && dci < 32u)
            {
                h->slots[rep_slot].eps[dci].deq_pa = t->param & ~0xFULL;
                h->slots[rep_slot].eps[dci].cycle  = (uint8_t)(t->param & 1u);
            }
            break;
        }

        default:
            comp = XHCI_COMP_TRB_ERR;
            break;
        }

        xhci_hw_push_event(h, trb_pa, (comp << 24),
                           (XHCI_TRB_CMD_COMPLETION << 10) | ((uint32_t)rep_slot << 24));
        if ((h->usbcmd & XHCI_CMD_INTE) && (h->iman & XHCI_IMAN_IE))
            *fire_irq = 1;
    }
}

static void xhci_hw_process_ep_ring(sim_xhci_hw_t *h, uint8_t slot_id,
                                    uint8_t dci, int *fire_irq)
{
    if (slot_id == 0 || slot_id > SIM_XHCI_SLOTS || dci == 0 || dci >= 32u)
        return;
    sim_xhci_slot_t *sl = &h->slots[slot_id];
    if (!sl->allocated || !sl->eps[dci].active)
        return;
    if (sl->port == 0 || sl->port > SIM_XHCI_PORTS)
        return;
    sim_usb_dev_t *udev = &h->ports[sl->port];
    if (!udev->attached)
        return;

    if (h->inject_hse)
    {
        h->inject_hse = 0;
        h->usbsts |= XHCI_STS_HSE;
        return;
    }

    if (h->drop_next_xfer)
    {
        h->drop_next_xfer = 0;
        return; /* Silently drop to trigger timeout! */
    }

    sim_xhci_ep_ring_t *r = &sl->eps[dci];

    if (dci == 1u) /* EP0 Control transfers */
    {
        usb_setup_packet_t setup;
        int have_setup = 0;
        uint64_t data_pa = 0;
        uint32_t data_len = 0;
        int data_in = 0;

        for (uint32_t guard = 0; guard < 16u; guard++)
        {
            xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)r->deq_pa);
            if (!t)
                return;
            const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
            if ((ctrl & XHCI_TRB_CYCLE) != r->cycle)
                return;

            const uint64_t trb_pa = r->deq_pa;
            const uint32_t type = (ctrl >> 10) & 0x3Fu;
            if (type == XHCI_TRB_LINK)
            {
                r->deq_pa = t->param & ~0xFULL;
                if (ctrl & XHCI_TRB_TC)
                    r->cycle ^= 1u;
                continue;
            }
            r->deq_pa += 16ULL;

            if (type == XHCI_TRB_SETUP)
            {
                usb_u64_to_setup(t->param, &setup);
                have_setup = 1;
                data_pa = 0;
                data_len = 0;
            }
            else if (type == XHCI_TRB_DATA)
            {
                data_pa = t->param;
                data_len = t->status & 0x1FFFFu;
                data_in = (ctrl & XHCI_TRB_DIR_IN) != 0;
            }
            else if (type == XHCI_TRB_STATUS && have_setup)
            {
                uint32_t comp = XHCI_COMP_SUCCESS;
                uint32_t residual = 0;
                uint8_t *dst = data_pa ? (uint8_t *)test_phys_to_virt((phys_addr_t)data_pa) : NULL;

                if (setup.bRequest == USB_REQ_GET_DESCRIPTOR && data_in && dst)
                {
                    const uint8_t dtype = (uint8_t)(setup.wValue >> 8);
                    const uint8_t didx  = (uint8_t)(setup.wValue & 0xFFu);
                    uint32_t avail = 0;

                    if (dtype == USB_DESC_DEVICE)
                    {
                        avail = sizeof(udev->dev_desc);
                        if (avail > data_len) avail = data_len;
                        memcpy(dst, &udev->dev_desc, avail);
                    }
                    else if (dtype == USB_DESC_CONFIG)
                    {
                        avail = udev->cfg_len;
                        if (avail > data_len) avail = data_len;
                        memcpy(dst, udev->cfg_desc, avail);
                    }
                    else if (dtype == USB_DESC_STRING)
                    {
                        const char *str = (didx == 1u) ? udev->mfg :
                                          (didx == 2u) ? udev->prod : "";
                        encode_utf16_desc(str, dst, data_len, &avail);
                    }
                    else
                    {
                        comp = XHCI_COMP_STALL;
                    }

                    if (comp == XHCI_COMP_SUCCESS && avail < data_len)
                    {
                        residual = data_len - avail;
                        comp = XHCI_COMP_SHORT_PACKET;
                    }
                }
                else if (setup.bRequest == USB_REQ_SET_CONFIGURATION)
                {
                    udev->configured = (uint8_t)(setup.wValue & 0xFFu);
                }
                else if (setup.bRequest == USB_REQ_GET_STATUS && data_in && dst && data_len >= 2u)
                {
                    dst[0] = 0x01u; /* Self-powered */
                    dst[1] = 0x00u;
                }

                xhci_hw_push_event(h, trb_pa, (comp << 24) | (residual & 0xFFFFFFu),
                                   (XHCI_TRB_TRANSFER_EVENT << 10) |
                                   ((uint32_t)dci << 16) | ((uint32_t)slot_id << 24));
                if ((h->usbcmd & XHCI_CMD_INTE) && (h->iman & XHCI_IMAN_IE))
                    *fire_irq = 1;
                have_setup = 0;
            }
        }
        return;
    }

    /* Non-EP0 Bulk / Interrupt Normal TRBs. */
    for (uint32_t guard = 0; guard < 16u; guard++)
    {
        xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)r->deq_pa);
        if (!t)
            return;
        const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
        if ((ctrl & XHCI_TRB_CYCLE) != r->cycle)
            return;

        const uint64_t trb_pa = r->deq_pa;
        const uint32_t type = (ctrl >> 10) & 0x3Fu;
        if (type == XHCI_TRB_LINK)
        {
            r->deq_pa = t->param & ~0xFULL;
            if (ctrl & XHCI_TRB_TC)
                r->cycle ^= 1u;
            continue;
        }
        r->deq_pa += 16ULL;

        const uint32_t len = t->status & 0x1FFFFu;
        uint8_t *buf = t->param ? (uint8_t *)test_phys_to_virt((phys_addr_t)t->param) : NULL;
        uint32_t comp = XHCI_COMP_SUCCESS;
        uint32_t residual = 0;

        if (udev->halted_dci[dci] || udev->stall_next_bulk)
        {
            udev->stall_next_bulk = 0;
            udev->halted_dci[dci] = 1;
            comp = XHCI_COMP_STALL;
            residual = len;
        }
        else if ((dci & 1u) == 0) /* OUT endpoint (even DCI) */
        {
            if (buf && len <= sizeof(udev->bulk_buf))
            {
                memcpy(udev->bulk_buf, buf, len);
                udev->bulk_len = len;
            }
        }
        else /* IN endpoint (odd DCI) */
        {
            if (dci == 3u && udev->dev_desc.idVendor == 0x046Du) /* EP 0x81 HID IN */
            {
                uint32_t n = len < 8u ? len : 8u;
                if (buf)
                    memcpy(buf, udev->hid_report, n);
                if (n < len)
                {
                    residual = len - n;
                    comp = XHCI_COMP_SHORT_PACKET;
                }
            }
            else /* Bulk IN echoes stored bulk_buf */
            {
                uint32_t n = udev->bulk_len;
                if (udev->short_pkt_len > 0 && udev->short_pkt_len < n)
                {
                    n = udev->short_pkt_len;
                    udev->short_pkt_len = 0;
                }
                if (n > len)
                    n = len;
                if (buf && n > 0)
                    memcpy(buf, udev->bulk_buf, n);
                if (n < len)
                {
                    residual = len - n;
                    comp = XHCI_COMP_SHORT_PACKET;
                }
            }
        }

        xhci_hw_push_event(h, trb_pa, (comp << 24) | (residual & 0xFFFFFFu),
                           (XHCI_TRB_TRANSFER_EVENT << 10) |
                           ((uint32_t)dci << 16) | ((uint32_t)slot_id << 24));
        if ((h->usbcmd & XHCI_CMD_INTE) && (h->iman & XHCI_IMAN_IE))
            *fire_irq = 1;
    }
}

static void xhci_hw_on_mmio_write(sim_xhci_hw_t *h, size_t off, uint32_t val)
{
    int fire_irq = 0;
    uint32_t irq_num = 0;

    pthread_mutex_lock(&h->lock);

    const uint32_t ir0 = SIM_XHCI_RTS_OFF + XHCI_IR0_OFF;

    if (off == SIM_XHCI_XECP_OFF)
    {
        if (val & XHCI_LEGSUP_OS)
            h->legsup_reg = (val & ~XHCI_LEGSUP_BIOS) | XHCI_LEGSUP_OS;
    }
    else if (off == SIM_XHCI_XECP_OFF + 4u)
    {
        h->legctlsts_reg = val & 0x000E0000u;
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_USBCMD)
    {
        if (val & XHCI_CMD_HCRST)
        {
            h->reset_count++;
            if (!h->hang_reset)
            {
                h->usbcmd = 0;
                h->usbsts = XHCI_STS_HCH;
                h->dcbaap = 0;
                h->crcr = 0;
                memset(h->slots, 0, sizeof(h->slots));
            }
            else
            {
                h->usbcmd = val; /* HCRST stays stuck at 1! */
            }
        }
        else
        {
            h->usbcmd = val;
            if (val & XHCI_CMD_RS)
                h->usbsts &= ~XHCI_STS_HCH;
            else if (!h->hang_reset)
                h->usbsts |= XHCI_STS_HCH;
        }
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_USBSTS)
    {
        h->usbsts &= ~(val & (XHCI_STS_EINT | XHCI_STS_PCD | XHCI_STS_HSE));
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_CONFIG)
    {
        h->config_reg = val & 0xFFu;
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_DCBAAP)
    {
        h->dcbaap = (h->dcbaap & 0xFFFFFFFF00000000ULL) | (uint64_t)val;
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_DCBAAP + 4u)
    {
        h->dcbaap = (h->dcbaap & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_CRCR)
    {
        h->crcr = (h->crcr & 0xFFFFFFFF00000000ULL) | (uint64_t)val;
        h->cmd_deq_pa = h->crcr & ~0x3FULL;
        h->cmd_cycle  = (uint8_t)(h->crcr & 1u);
    }
    else if (off == SIM_XHCI_CAP_LEN + XHCI_OP_CRCR + 4u)
    {
        h->crcr = (h->crcr & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
        h->cmd_deq_pa = h->crcr & ~0x3FULL;
    }
    else if (off >= SIM_XHCI_CAP_LEN + XHCI_OP_PORTSC_BASE &&
             off < SIM_XHCI_CAP_LEN + XHCI_OP_PORTSC_BASE +
                       SIM_XHCI_PORTS * XHCI_OP_PORT_STRIDE)
    {
        const uint32_t rel = (uint32_t)(off - (SIM_XHCI_CAP_LEN + XHCI_OP_PORTSC_BASE));
        if ((rel % XHCI_OP_PORT_STRIDE) == 0)
        {
            const uint32_t p = (rel / XHCI_OP_PORT_STRIDE) + 1u;
            /* Clear RW1C change bits. */
            h->portsc[p] &= ~(val & XHCI_PORTSC_CHANGE_MASK);
            /* Port Reset (PR=1) completes and enables attached USB 2.0 device. */
            if ((val & XHCI_PORTSC_PR) && h->ports[p].attached)
            {
                h->portsc[p] &= ~XHCI_PORTSC_PR;
                h->portsc[p] |= XHCI_PORTSC_PED | XHCI_PORTSC_PRC;
            }
        }
    }
    else if (off == ir0 + XHCI_IR_IMAN)
    {
        if (val & XHCI_IMAN_IP)
            h->iman &= ~XHCI_IMAN_IP;
        h->iman = (h->iman & ~XHCI_IMAN_IE) | (val & XHCI_IMAN_IE);
    }
    else if (off == ir0 + XHCI_IR_ERSTSZ)
    {
        h->erstsz = val & 0xFFFFu;
    }
    else if (off == ir0 + XHCI_IR_ERSTBA)
    {
        h->erstba = (h->erstba & 0xFFFFFFFF00000000ULL) | (uint64_t)val;
    }
    else if (off == ir0 + XHCI_IR_ERSTBA + 4u)
    {
        h->erstba = (h->erstba & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
        if (h->erstba != 0 && h->erstsz >= 1u)
        {
            const xhci_erste_t *erst =
                (const xhci_erste_t *)test_phys_to_virt((phys_addr_t)h->erstba);
            if (erst)
            {
                h->ev_ring_base = erst[0].ring_base;
                h->ev_ring_size = erst[0].ring_size;
                h->ev_enqueue   = 0;
                h->ev_cycle     = 1u;
            }
        }
    }
    else if (off == ir0 + XHCI_IR_ERDP)
    {
        h->erdp = (h->erdp & 0xFFFFFFFF00000000ULL) | (uint64_t)(val & ~8u);
    }
    else if (off == ir0 + XHCI_IR_ERDP + 4u)
    {
        h->erdp = (h->erdp & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
    }
    else if (off >= SIM_XHCI_DB_OFF &&
             off < SIM_XHCI_DB_OFF + ((SIM_XHCI_SLOTS + 1u) << 2) &&
             (h->usbcmd & XHCI_CMD_RS))
    {
        const uint8_t slot_id = (uint8_t)((off - SIM_XHCI_DB_OFF) >> 2);
        if (slot_id == 0)
            xhci_hw_process_cmd_ring(h, &fire_irq);
        else
            xhci_hw_process_ep_ring(h, slot_id, (uint8_t)(val & 0xFFu), &fire_irq);
    }

    xhci_sync_regs(h);
    irq_num = h->irq;
    if (fire_irq)
        h->irqs_fired++;
    pthread_mutex_unlock(&h->lock);

    if (fire_irq && irq_num != 0)
        device_irq_dispatch(irq_num);
}

/* ------------------------------------------------------------------ */
/* Driver SDK -> real kernel/device/device.c + shmem.c host bridge     */
/* ------------------------------------------------------------------ */

static int xlat(int rc)
{
    if (rc < 0)
    {
        HOST_ERRNO = -rc;
        return -1;
    }
    return rc;
}

int sdk_device_info(int dev_fd, mupix_device_info_t *out) { return xlat(device_get_info(dev_fd, out)); }
int sdk_mmio_map(int dev_fd, void *vaddr) { return xlat(device_mmio_map(dev_fd, (uintptr_t)vaddr)); }
int sdk_device_mmio_unmap(int dev_fd, void *vaddr) { return xlat(device_mmio_unmap(dev_fd, (uintptr_t)vaddr)); }
int sdk_io_in(int dev_fd, uint32_t port, uint32_t width) { return xlat(device_io_in(dev_fd, port, width)); }
int sdk_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width) { return xlat(device_io_out(dev_fd, port, value, width)); }
int sdk_device_dma_alloc(int dev_fd, size_t size, uint32_t flags) { return xlat(device_dma_alloc(dev_fd, size, flags)); }
int sdk_device_dma_quiesce(int dev_fd) { return xlat(device_dma_quiesce(dev_fd)); }

uintptr_t sdk_dma_phys(int fd)
{
    phys_addr_t pa = 0;
    const int rc = dma_phys(fd, &pa);
    if (rc < 0)
    {
        HOST_ERRNO = -rc;
        return (uintptr_t)-1;
    }
    g_tls_last_dma_pa = (uint64_t)pa;
    return (uintptr_t)pa;
}

int sdk_shm_map(int fd, void *vaddr, uint32_t flags) { return xlat(shm_map(fd, (uintptr_t)vaddr, flags)); }
int sdk_shm_unmap(void *vaddr) { return xlat(shm_unmap((uintptr_t)vaddr)); }
int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out) { return xlat(device_irq_wait(dev_fd, timeout_ms, count_out)); }
int sdk_device_irq_ack(int dev_fd) { return xlat(device_irq_ack(dev_fd)); }
int sdk_device_release(int dev_fd) { return xlat(device_release(dev_fd)); }
int sdk_service_open(const char *name, unsigned int access) { (void)name; (void)access; return 55; }
int sdk_ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg) { (void)ep_fd; (void)msg; return 0; }
int sdk_close(int fd) { return fd == 55 ? 0 : xlat(host_close_fd(current_proc(), fd)); }
ssize_t sdk_read(int fd, void *buf, size_t count) { (void)fd; (void)buf; (void)count; HOST_ERRNO = EAGAIN; return -1; }

void *sdk_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    (void)addr; (void)len; (void)prot; (void)flags; (void)fd; (void)off;
    if (g_tls_last_dma_pa != 0)
    {
        void *va = test_phys_to_virt((phys_addr_t)g_tls_last_dma_pa);
        g_tls_last_dma_pa = 0;
        if (va)
            return va;
    }
    return (void *)-1;
}

int sdk_munmap(void *addr, size_t len) { (void)addr; (void)len; return 0; }

static const mupix_drv_ctx_t *prep_mmio_ctx(const mupix_drv_ctx_t *ctx,
                                            mupix_drv_ctx_t *copy,
                                            sim_xhci_hw_t **hw_out)
{
    *copy = *ctx;
    sim_xhci_hw_t *h = xhci_hw_find(ctx->info.mmio_base);
    if (h && copy->mmio_mapped)
        copy->mmio_virt = h->mmio_regs;
    if (hw_out)
        *hw_out = h;
    return copy;
}

int mupix_drv_mmio_read8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t *out)
{
    mupix_drv_ctx_t tmp;
    return sdk_real_mmio_read8(prep_mmio_ctx(ctx, &tmp, NULL), offset, out);
}

int mupix_drv_mmio_read16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t *out)
{
    mupix_drv_ctx_t tmp;
    return sdk_real_mmio_read16(prep_mmio_ctx(ctx, &tmp, NULL), offset, out);
}

int mupix_drv_mmio_read32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t *out)
{
    mupix_drv_ctx_t tmp;
    sim_xhci_hw_t *h = NULL;
    const mupix_drv_ctx_t *c = prep_mmio_ctx(ctx, &tmp, &h);
    if (h)
        pthread_mutex_lock(&h->lock);
    const int rc = sdk_real_mmio_read32(c, offset, out);
    if (h)
        pthread_mutex_unlock(&h->lock);
    return rc;
}

int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val)
{
    mupix_drv_ctx_t tmp;
    return sdk_real_mmio_write8(prep_mmio_ctx(ctx, &tmp, NULL), offset, val);
}

int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val)
{
    mupix_drv_ctx_t tmp;
    return sdk_real_mmio_write16(prep_mmio_ctx(ctx, &tmp, NULL), offset, val);
}

int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val)
{
    mupix_drv_ctx_t tmp;
    sim_xhci_hw_t *h = NULL;
    const int rc = sdk_real_mmio_write32(prep_mmio_ctx(ctx, &tmp, &h), offset, val);
    if (rc == 0 && h)
        xhci_hw_on_mmio_write(h, offset, val);
    return rc;
}

static int register_xhci_dev(const char *name, uint8_t bus, sim_xhci_hw_t *h,
                             uint32_t *id_out, uint32_t *gen_out)
{
    device_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.name = name;
    desc.kind = DEVICE_KIND_USB;
    desc.bus_type = DEVICE_BUS_PCI;
    desc.vendor_id = 0x8086u;
    desc.device_id = 0xA0EDu; /* Intel Tiger Lake xHCI */
    desc.class_code = 0x0C0330u;
    desc.bus_addr = device_pci_addr(0, bus, 0x14, 0);
    desc.mmio_base = (phys_addr_t)h->mmio_base;
    desc.mmio_size = h->mmio_size;
    desc.irq = h->irq;
    desc.flags = 0u;
    return device_register_ex(&desc, id_out, gen_out);
}

static int claim_and_init_sdk(uint32_t dev_id, uint32_t dev_gen,
                              mupix_drv_ctx_t *sdk)
{
    uint32_t owner_gen = 0;
    const int fd = device_claim(dev_id, dev_gen,
                                OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                                &owner_gen);
    if (fd < 0)
        return fd;
    if (mupix_drv_init_from_fd(sdk, fd, dev_id, dev_gen, owner_gen) < 0)
    {
        host_close_fd(current_proc(), fd);
        return -EIO;
    }
    return 0;
}

static char *read_entire_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1u);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    if (len_out)
        *len_out = n;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Test 1: Pure USB Core descriptor, UTF-16LE, setup & DCI helpers     */
/* ------------------------------------------------------------------ */

static void test_usb_core_parsers(void)
{
    TEST_BEGIN("USB Core descriptor parser, UTF-16LE decoder, DCI & setup packing");

    TEST_ASSERT_EQ(usb_ep_to_dci(0x00), 1, "EP0 -> DCI 1");
    TEST_ASSERT_EQ(usb_ep_to_dci(0x01), 2, "EP1 OUT -> DCI 2");
    TEST_ASSERT_EQ(usb_ep_to_dci(0x81), 3, "EP1 IN -> DCI 3");
    TEST_ASSERT_EQ(usb_ep_to_dci(0x02), 4, "EP2 OUT -> DCI 4");
    TEST_ASSERT_EQ(usb_ep_to_dci(0x82), 5, "EP2 IN -> DCI 5");
    TEST_ASSERT_EQ(usb_ep_to_dci(0x8F), 31, "EP15 IN -> DCI 31");

    usb_setup_packet_t s_in = { 0x80u, 0x06u, 0x0100u, 0x0409u, 0x0012u };
    usb_setup_packet_t s_out;
    usb_u64_to_setup(usb_setup_to_u64(&s_in), &s_out);
    TEST_ASSERT(memcmp(&s_in, &s_out, sizeof(s_in)) == 0, "setup packet 64-bit round-trip");

    /* Valid config with alt0 + alt1 (alt1 endpoints must be skipped!). */
    const uint8_t cfg[] = {
        9, USB_DESC_CONFIG, 48, 0, 1, 2, 0, 0x80, 50,
        9, USB_DESC_INTERFACE, 0, 0, 2, 0x08, 0x06, 0x50, 0,
        7, USB_DESC_ENDPOINT, 0x01, USB_EP_TYPE_BULK, 0x00, 0x02, 0,
        7, USB_DESC_ENDPOINT, 0x81, USB_EP_TYPE_BULK, 0x00, 0x02, 0,
        9, USB_DESC_INTERFACE, 0, 1, 1, 0x08, 0x06, 0x50, 0, /* alt=1 skipped */
        7, USB_DESC_ENDPOINT, 0x83, USB_EP_TYPE_ISOCH, 0x40, 0x00, 1,
    };
    mupix_usb_dev_info_t dev;
    memset(&dev, 0, sizeof(dev));
    TEST_ASSERT_EQ(usb_parse_config_desc(cfg, sizeof(cfg), &dev), 0, "valid config parses");
    TEST_ASSERT_EQ(dev.config_value, 2, "config_value decoded");
    TEST_ASSERT_EQ(dev.iface_class, 0x08, "MSC class decoded");
    TEST_ASSERT_EQ(dev.num_endpoints, 2, "only alt0 endpoints collected");
    TEST_ASSERT_EQ(dev.endpoints[0].addr, 0x01, "EP0 is 0x01 OUT");
    TEST_ASSERT_EQ(dev.endpoints[0].dci, 2, "EP0 DCI is 2");
    TEST_ASSERT_EQ(dev.endpoints[0].max_packet, 512, "EP0 mps=512");
    TEST_ASSERT_EQ(dev.endpoints[1].addr, 0x81, "EP1 is 0x81 IN");
    TEST_ASSERT_EQ(dev.endpoints[1].dci, 3, "EP1 DCI is 3");

    /* Malformed zero-length inner descriptor must terminate cleanly (no hang). */
    const uint8_t bad_zero[] = {
        9, USB_DESC_CONFIG, 16, 0, 1, 1, 0, 0x80, 50,
        0, USB_DESC_INTERFACE, 0, 0, 0, 0, 0,
    };
    TEST_ASSERT_EQ(usb_parse_config_desc(bad_zero, sizeof(bad_zero), &dev), 0,
                   "zero-length inner descriptor safely stops walk");
    TEST_ASSERT_EQ(dev.num_endpoints, 0, "no bogus endpoints from malformed desc");

    /* UTF-16LE string decoder (including non-ASCII & trailing space trim). */
    const uint8_t ustr[] = {
        16, USB_DESC_STRING, 'M', 0, 'U', 0, 'P', 0, 'I', 0, 'X', 0, 0xE9, 0x00, ' ', 0
    };
    char ascii[32];
    usb_utf16le_to_ascii(ustr, sizeof(ustr), ascii, sizeof(ascii));
    TEST_ASSERT(strcmp(ascii, "MUPIX?") == 0, "UTF-16LE decoded, non-ASCII -> '?', trimmed");
}

/* ------------------------------------------------------------------ */
/* Test 2: Merged manifest upgrade & PCI class 0C:03:30 matching       */
/* ------------------------------------------------------------------ */

static void test_manifest_matching(void)
{
    TEST_BEGIN("Merged profiles/drivers.conf + drivers/xhci/manifest.conf matching");

    size_t len1 = 0, len2 = 0;
    char *base = read_entire_file("profiles/drivers.conf", &len1);
    char *xhci = read_entire_file("drivers/xhci/manifest.conf", &len2);
    TEST_ASSERT(base != NULL && xhci != NULL, "read manifest files");
    if (!base || !xhci)
    {
        free(base);
        free(xhci);
        return;
    }

    char *merged = malloc(len1 + len2 + 2u);
    memcpy(merged, base, len1);
    merged[len1] = '\n';
    memcpy(merged + len1 + 1u, xhci, len2 + 1u);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, NULL, NULL);
    TEST_ASSERT(drvmgr_parse_manifests(&mgr, merged, len1 + 1u + len2) > 0,
                "merged manifests parsed");

    mupix_device_info_t info;
    memset(&info, 0, sizeof(info));
    info.dev_id = 1;
    info.dev_gen = 1;
    info.bus_type = DEVICE_BUS_PCI;
    info.kind = DEVICE_KIND_USB;
    info.vendor_id = 0x8086u;
    info.device_id = 0xA0EDu;
    info.class_code = 0x0C0330u; /* xHCI */
    info.mmio_base = 0x3900000000ULL;
    info.mmio_size = 0x10000u;
    info.irq = 35u;
    snprintf(info.name, sizeof(info.name), "pci-00.14.0");

    drv_match_result_t res;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT(res.manifest_idx >= 0 && res.error == DRV_ERR_NONE,
                "xHCI PCI class 0C:03:30 matches manifest");
    if (res.manifest_idx >= 0)
    {
        const drv_manifest_t *m = &mgr.manifests[res.manifest_idx];
        TEST_ASSERT(strcmp(m->name, "xhci") == 0, "upgraded placeholder name is xhci");
        TEST_ASSERT(strcmp(m->exec_path, "/drv_xhci") == 0, "exec path is /drv_xhci");
        TEST_ASSERT(strcmp(m->iface, "usb.v2") == 0, "interface upgraded to usb.v2");
        TEST_ASSERT((m->flags & DRV_MANIFEST_ENABLED) != 0, "manifest enabled");
        TEST_ASSERT_EQ(m->priority, 200, "priority upgraded to 200");
    }

    /* EHCI (0C:03:20) must NOT match xHCI manifest. */
    info.class_code = 0x0C0320u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "EHCI 0C:03:20 does not match xHCI manifest");

    free(merged);
    free(base);
    free(xhci);
}

/* ------------------------------------------------------------------ */
/* Test 3: Full xHCI 1.2 lifecycle (64B CSZ, BIOS handoff, scratchpads, */
/*         HID+MSC enum, Control/Bulk/Intr, stall recovery, hotplug)   */
/* ------------------------------------------------------------------ */

static void test_xhci_full_lifecycle(void)
{
    TEST_BEGIN("xHCI 1.2 full lifecycle (64B ctx, USBLEGSUP, scratchpads, HID+MSC, stall, hotplug, wrap)");

    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    process_t *p = make_proc(101, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    sim_xhci_hw_t *hw = xhci_hw_create(0x3900000000ULL, 35u, 64u, 4u, 1);
    TEST_ASSERT(hw != NULL, "create 64B-ctx xHCI with 4 scratchpads & BIOS handoff");
    sim_attach_hid_kbd(hw, 1u);
    sim_attach_ss_msc(hw, 2u);
    hw->inject_psc_once = 1; /* Inject async Port Status Change Event mid-init! */

    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(register_xhci_dev("pci-00.14.0", 0, hw, &dev_id, &dev_gen), 0,
                   "register 64-bit BAR xHCI device");

    mupix_drv_ctx_t sdk;
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim & init SDK");

    xhci_dev_t xdev;
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), 0, "xhci_init succeeds");
    TEST_ASSERT_EQ(xdev.hci_version, 0x0120u, "HCI version 1.20 decoded");
    TEST_ASSERT_EQ(xdev.ctx_size, 64u, "64-byte context size detected");
    TEST_ASSERT_EQ(xdev.legsup_handoff_done, 1u, "BIOS USBLEGSUP handoff completed");
    TEST_ASSERT((hw->legsup_reg & XHCI_LEGSUP_BIOS) == 0 &&
                (hw->legsup_reg & XHCI_LEGSUP_OS) != 0, "OS owns controller");
    TEST_ASSERT_EQ(hw->legctlsts_reg & 0xFFFFu, 0u, "BIOS SMIs disabled");
    TEST_ASSERT_EQ(hw->eval_ctx_count, 1u, "FS keyboard triggered Evaluate Context (8->64 MPS)");
    TEST_ASSERT_EQ(hw->config_ep_count, 2u, "Configure Endpoint ran for both USB devices");
    TEST_ASSERT_EQ(xdev.attached_count, 2u, "2 attached USB devices enumerated");

    /* Verify scratchpad array populated in DCBAA[0]. */
    const uint64_t *dcbaa = (const uint64_t *)xdev.dcbaa_dma.virt;
    TEST_ASSERT(dcbaa[0] == xdev.scratch_arr_dma.phys && dcbaa[0] != 0,
                "DCBAA[0] points to scratchpad buffer array");
    const uint64_t *sp_arr = (const uint64_t *)xdev.scratch_arr_dma.virt;
    TEST_ASSERT(sp_arr[0] == xdev.scratch_pages_dma.phys &&
                sp_arr[3] == xdev.scratch_pages_dma.phys + 3ULL * 4096ULL,
                "all 4 scratchpad pages programmed");

    /* Inspect enumerated devices via xhci_list_devices(). */
    mupix_usb_dev_info_t devs[8];
    const int n = xhci_list_devices(&xdev, devs, 8);
    TEST_ASSERT_EQ(n, 2, "list returns 2 devices");

    uint8_t kbd_slot = 0, msc_slot = 0;
    for (int i = 0; i < n; i++)
    {
        if (devs[i].vendor_id == 0x046Du && devs[i].product_id == 0xC31Cu)
        {
            kbd_slot = (uint8_t)devs[i].slot_id;
            TEST_ASSERT_EQ(devs[i].port, 1u, "keyboard on port 1");
            TEST_ASSERT_EQ(devs[i].speed, USB_SPEED_FULL, "keyboard is Full Speed");
            TEST_ASSERT_EQ(devs[i].iface_class, USB_CLASS_HID, "keyboard class HID");
            TEST_ASSERT_EQ(devs[i].iface_protocol, 1u, "keyboard Boot Keyboard protocol");
            TEST_ASSERT_EQ(devs[i].num_endpoints, 1u, "keyboard has 1 Interrupt IN EP");
            TEST_ASSERT_EQ(devs[i].endpoints[0].addr, 0x81u, "keyboard EP 0x81");
            TEST_ASSERT(strcmp(devs[i].manufacturer, "Logitech") == 0 &&
                        strcmp(devs[i].product, "USB Keyboard") == 0,
                        "keyboard USB strings decoded");
            TEST_ASSERT((devs[i].flags & USB_DEV_FLAG_CONFIGURED) != 0,
                        "keyboard configured");
        }
        else if (devs[i].vendor_id == 0x0781u && devs[i].product_id == 0x5583u)
        {
            msc_slot = (uint8_t)devs[i].slot_id;
            TEST_ASSERT_EQ(devs[i].port, 2u, "MSC on port 2");
            TEST_ASSERT_EQ(devs[i].speed, USB_SPEED_SUPER, "MSC is SuperSpeed");
            TEST_ASSERT_EQ(devs[i].iface_class, USB_CLASS_MASS_STOR, "MSC class 08");
            TEST_ASSERT_EQ(devs[i].num_endpoints, 2u, "MSC has 2 Bulk EPs");
            TEST_ASSERT(strcmp(devs[i].product, "Ultra Fit USB 3.0") == 0,
                        "MSC product string decoded");
        }
    }
    TEST_ASSERT(kbd_slot != 0 && msc_slot != 0, "both keyboard & MSC slots found");

    /* 1. HID Keyboard Interrupt IN transfer (EP 0x81). */
    uint8_t report[8];
    memset(report, 0, sizeof(report));
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, kbd_slot, 0x81u, report, sizeof(report)), 8,
                   "HID Interrupt IN returns 8-byte boot report");
    TEST_ASSERT(report[0] == 0x02u && report[2] == 0x04u,
                "HID report payload matches Left-Shift + 'A'");

    /* 2. MSC Bulk OUT + Bulk IN round-trip + short-packet handling. */
    uint8_t bulk_tx[1024], bulk_rx[1024];
    for (size_t i = 0; i < sizeof(bulk_tx); i++)
        bulk_tx[i] = (uint8_t)((i * 29u + 0x33u) & 0xFFu);
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, msc_slot, 0x02u, bulk_tx, sizeof(bulk_tx)), 1024,
                   "Bulk OUT 1024B succeeds");
    memset(bulk_rx, 0, sizeof(bulk_rx));
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, msc_slot, 0x82u, bulk_rx, sizeof(bulk_rx)), 1024,
                   "Bulk IN 1024B succeeds");
    TEST_ASSERT(memcmp(bulk_tx, bulk_rx, sizeof(bulk_tx)) == 0, "Bulk data byte-identical");

    /* Short packet: request 1024B, device returns only 36B (like SCSI INQUIRY!). */
    hw->ports[2].short_pkt_len = 36u;
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, msc_slot, 0x82u, bulk_rx, sizeof(bulk_rx)), 36,
                   "COMP_SHORT_PACKET returns exact 36 bytes");

    /* 3. Endpoint STALL (-EPIPE) + xhci_reset_endpoint() recovery! */
    hw->ports[2].stall_next_bulk = 1;
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, msc_slot, 0x82u, bulk_rx, 64), -EPIPE,
                   "STALL returns -EPIPE without faulting controller");
    TEST_ASSERT_EQ(xdev.faulted, 0, "endpoint stall does not fault xHCI");
    TEST_ASSERT_EQ(xhci_reset_endpoint(&xdev, msc_slot, 0x82u), 0,
                   "xhci_reset_endpoint clears halt");
    TEST_ASSERT_EQ(hw->reset_ep_count, 1u, "controller executed Reset Endpoint");
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, msc_slot, 0x82u, bulk_rx, 64), 64,
                   "Bulk IN succeeds after stall recovery");

    /* 4. Control GET_STATUS transfer. */
    uint8_t st_buf[2] = { 0, 0 };
    usb_setup_packet_t getst = {
        USB_REQ_DIR_IN | USB_REQ_TYPE_STANDARD | USB_REQ_RECIP_DEVICE,
        USB_REQ_GET_STATUS, 0, 0, 2
    };
    TEST_ASSERT_EQ(xhci_control_xfer(&xdev, msc_slot, &getst, st_buf, 2), 2,
                   "Control GET_STATUS returns 2 bytes");
    TEST_ASSERT_EQ(st_buf[0], 0x01u, "self-powered bit decoded");

    /* 5. Ring wraparound (> 270 transfers wrap 256-TRB transfer ring & Link TRB!). */
    int wrap_ok = 1;
    for (uint32_t i = 0; i < 270u; i++)
    {
        uint8_t r[8];
        if (xhci_ep_xfer(&xdev, kbd_slot, 0x81u, r, 8) != 8 || r[2] != 0x04u)
        {
            wrap_ok = 0;
            break;
        }
    }
    TEST_ASSERT(wrap_ok, "270 sequential transfers wrap TRB ring + Link TRB + cycle bit");
    TEST_ASSERT(hw->irqs_fired >= 270u, "MSI interrupts delivered for xHCI events");

    /* 6. Runtime Hotplug (attach Mouse on Port 3) & Hot-unplug (detach Port 1 Keyboard)! */
    const int pages_before_hotplug = pmm_live_count();
    pthread_mutex_lock(&hw->lock);
    sim_attach_hid_mouse(hw, 3u);
    pthread_mutex_unlock(&hw->lock);

    TEST_ASSERT_EQ(xhci_rescan_ports(&xdev), 3, "hotplug Mouse on Port 3 enumerated (3 devs)");
    TEST_ASSERT(pmm_live_count() > pages_before_hotplug, "hotplugged slot allocated DMA pages");

    sim_detach_port(hw, 1u); /* Unplug Port 1 Keyboard */
    TEST_ASSERT_EQ(xhci_rescan_ports(&xdev), 2, "hot-unplug Port 1 drops count to 2");
    TEST_ASSERT_EQ(hw->disable_slot_count, 1u, "Disable Slot issued for unplugged keyboard");
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, kbd_slot, 0x81u, report, 8), -ENODEV,
                   "unplugged slot rejects further transfers with -ENODEV");

    /* 7. Clean shutdown -> halt+reset, quiesce, 0 PMM leaks, clean rebind! */
    xhci_shutdown(&xdev);
    TEST_ASSERT_EQ(xdev.dma_quiesced_ok, 1, "clean shutdown confirmed DMA quiesced");
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM pages leaked after xHCI shutdown");

    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "rebind claim succeeds");
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), 0, "rebind xhci_init succeeds");
    TEST_ASSERT_EQ(xdev.attached_count, 2u, "rebind sees remaining 2 devices (MSC + Mouse)");
    xhci_shutdown(&xdev);
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after rebind shutdown");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

/* ------------------------------------------------------------------ */
/* Test 4: Dual concurrent xHCI controllers (32B CSZ=0 & 64B CSZ=1)    */
/* ------------------------------------------------------------------ */

typedef struct dual_xhci_arg
{
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t pid;
    uint32_t exp_ctx_size;
    int      ok;
} dual_xhci_arg_t;

static void *dual_xhci_worker(void *raw)
{
    dual_xhci_arg_t *a = (dual_xhci_arg_t *)raw;
    process_t *p = make_proc(a->pid, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    mupix_drv_ctx_t sdk;
    xhci_dev_t xdev;
    int ok = 1;

    if (claim_and_init_sdk(a->dev_id, a->dev_gen, &sdk) != 0)
        ok = 0;
    else if (xhci_init(&xdev, &sdk) != 0)
    {
        mupix_drv_shutdown(&sdk, 1);
        ok = 0;
    }
    else
    {
        if (xdev.ctx_size != a->exp_ctx_size || xdev.attached_count != 1u)
            ok = 0;
        mupix_usb_dev_info_t d;
        if (ok && xhci_list_devices(&xdev, &d, 1) == 1)
        {
            uint8_t tx[256], rx[256];
            for (uint32_t r = 0; r < 32u && ok; r++)
            {
                for (size_t i = 0; i < sizeof(tx); i++)
                    tx[i] = (uint8_t)(a->pid + r + i);
                if (xhci_ep_xfer(&xdev, (uint8_t)d.slot_id, 0x02u, tx, sizeof(tx)) != 256 ||
                    xhci_ep_xfer(&xdev, (uint8_t)d.slot_id, 0x82u, rx, sizeof(rx)) != 256 ||
                    memcmp(tx, rx, sizeof(tx)) != 0)
                {
                    ok = 0;
                }
            }
        }
        xhci_shutdown(&xdev);
        if (!xdev.dma_quiesced_ok)
            ok = 0;
        mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    }

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
    a->ok = ok;
    return NULL;
}

static void test_dual_concurrent_xhci(void)
{
    TEST_BEGIN("Dual concurrent xHCI controllers (32B qemu-xhci + 64B laptop CSZ) under pthreads");

    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    sim_xhci_hw_t *h1 = xhci_hw_create(0x3900100000ULL, 36u, 32u, 0u, 0);
    sim_xhci_hw_t *h2 = xhci_hw_create(0x3900200000ULL, 37u, 64u, 2u, 1);
    sim_attach_ss_msc(h1, 1u);
    sim_attach_ss_msc(h2, 2u);

    dual_xhci_arg_t a1 = { .pid = 201, .exp_ctx_size = 32u };
    dual_xhci_arg_t a2 = { .pid = 202, .exp_ctx_size = 64u };

    TEST_ASSERT_EQ(register_xhci_dev("pci-10.14.0", 0x10, h1, &a1.dev_id, &a1.dev_gen), 0, "reg xHCI A");
    TEST_ASSERT_EQ(register_xhci_dev("pci-11.14.0", 0x11, h2, &a2.dev_id, &a2.dev_gen), 0, "reg xHCI B");

    pthread_t th1, th2;
    TEST_ASSERT_EQ(pthread_create(&th1, NULL, dual_xhci_worker, &a1), 0, "spawn worker A");
    TEST_ASSERT_EQ(pthread_create(&th2, NULL, dual_xhci_worker, &a2), 0, "spawn worker B");
    pthread_join(th1, NULL);
    pthread_join(th2, NULL);

    TEST_ASSERT_EQ(a1.ok, 1, "32B-ctx xHCI concurrent transfers passed");
    TEST_ASSERT_EQ(a2.ok, 1, "64B-ctx xHCI concurrent transfers passed");
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after dual concurrent xHCI");
}

/* ------------------------------------------------------------------ */
/* Test 5: Fault-injection hardening (quarantine, timeout, HSE, OOM)   */
/* ------------------------------------------------------------------ */

static void test_xhci_fault_hardening(void)
{
    TEST_BEGIN("xHCI fault hardening (failed reset quarantine, timeout, HSE, bad PAGESIZE rollback)");

    /* --- 5A: Failed halt/reset MUST quarantine device & ALL DMA pages --- */
    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    process_t *p = make_proc(301, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    sim_xhci_hw_t *hw = xhci_hw_create(0x3900300000ULL, 0u, 32u, 2u, 0);
    sim_attach_hid_kbd(hw, 1u);
    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(register_xhci_dev("pci-02.14.0", 2, hw, &dev_id, &dev_gen), 0, "reg hang xHCI");

    mupix_drv_ctx_t sdk;
    xhci_dev_t xdev;
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim hang xHCI");
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), 0, "init hang xHCI");
    const int alloc_pages = pmm_live_count();
    TEST_ASSERT(alloc_pages >= 14, "xHCI allocated >= 14 DMA pages");

    hw->hang_reset = 1;
    xhci_shutdown(&xdev);
    TEST_ASSERT_EQ(xdev.dma_quiesced_ok, 0, "failed reset does NOT mark DMA quiesced");
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), alloc_pages,
                   "all xHCI DMA pages quarantined out of PMM on failed reset");

    uint32_t og = 0;
    TEST_ASSERT_EQ(device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &og),
                   -ENODEV, "quarantined xHCI refuses reclaim");

    /* --- 5B: Transfer timeout latches faulted & halts controller --- */
    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    hw = xhci_hw_create(0x3900400000ULL, 0u, 32u, 0u, 0);
    sim_attach_hid_kbd(hw, 1u);
    TEST_ASSERT_EQ(register_xhci_dev("pci-03.14.0", 3, hw, &dev_id, &dev_gen), 0, "reg timeout xHCI");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim timeout xHCI");
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), 0, "init timeout xHCI");

    mupix_usb_dev_info_t d;
    TEST_ASSERT_EQ(xhci_list_devices(&xdev, &d, 1), 1, "1 keyboard attached");
    uint8_t r[8];
    hw->drop_next_xfer = 1;
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, (uint8_t)d.slot_id, 0x81u, r, 8), -ETIMEDOUT,
                   "dropped transfer returns -ETIMEDOUT");
    TEST_ASSERT_EQ(xdev.faulted, 1, "timeout latches faulted=1");
    TEST_ASSERT_EQ(xdev.initialized, 0, "timeout clears initialized=0");
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, (uint8_t)d.slot_id, 0x81u, r, 8), -EIO,
                   "post-timeout transfer rejected cleanly");
    xhci_shutdown(&xdev);
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after timeout teardown");

    /* --- 5C: Host System Error (USBSTS.HSE) immediately aborts --- */
    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    hw = xhci_hw_create(0x3900500000ULL, 0u, 32u, 0u, 0);
    sim_attach_hid_kbd(hw, 1u);
    TEST_ASSERT_EQ(register_xhci_dev("pci-04.14.0", 4, hw, &dev_id, &dev_gen), 0, "reg HSE xHCI");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim HSE xHCI");
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), 0, "init HSE xHCI");
    TEST_ASSERT_EQ(xhci_list_devices(&xdev, &d, 1), 1, "1 keyboard attached");

    hw->inject_hse = 1;
    TEST_ASSERT_EQ(xhci_ep_xfer(&xdev, (uint8_t)d.slot_id, 0x81u, r, 8), -EIO,
                   "USBSTS.HSE aborts with -EIO");
    TEST_ASSERT_EQ(xdev.faulted, 1, "HSE latches faulted=1");
    xhci_shutdown(&xdev);
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after HSE teardown");

    /* --- 5D: Unsupported PAGESIZE rolls back cleanly --- */
    pmm_reset();
    xhci_hw_reset_all();
    object_init();
    device_init();

    hw = xhci_hw_create(0x3900600000ULL, 0u, 32u, 0u, 0);
    hw->pagesize_reg = 0u; /* No 4 KiB page support */
    xhci_sync_regs(hw);
    TEST_ASSERT_EQ(register_xhci_dev("pci-05.14.0", 5, hw, &dev_id, &dev_gen), 0, "reg bad-page xHCI");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim bad-page xHCI");
    TEST_ASSERT_EQ(xhci_init(&xdev, &sdk), -ENODEV, "unsupported PAGESIZE rejected");
    TEST_ASSERT_EQ(xdev.dma_quiesced_ok, 1, "rollback sets dma_quiesced_ok=1");
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks on init rollback");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

int main(void)
{
    printf("=== MUPIX 0.8-B Standalone xHCI & USB Core Integration Tests ===\n\n");

    test_usb_core_parsers();
    test_manifest_matching();
    test_xhci_full_lifecycle();
    test_dual_concurrent_xhci();
    test_xhci_fault_hardening();

    printf("\n=== Summary: %d passed, %d failed ===\n",
           tests_passed, tests_failed);
    return tests_failed != 0 ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
