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
 * Real-code end-to-end host integration test for MUPIX 0.8-A:
 *   Standalone Modular NVMe 1.4/2.0 PCIe Driver (drivers/nvme)
 *
 * Compiles and links the REAL:
 *   - drivers/nvme/nvme_core.c        (strictly public SDK headers, ZERO kernel headers!)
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
#include "user/drvmgr/drvmgr_core.h"
#include "drivers/nvme/nvme_core.h"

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

#define HOST_PMM_PAGES    1024u
#define SIM_PMM_PHYS_BASE 0x100000000ULL /* Above 4 GiB to exercise 64-bit PRPs! */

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
/* Simulated NVMe 1.4/2.0 Hardware Controller                          */
/* ------------------------------------------------------------------ */

#define SIM_NVME_MAX       8
#define SIM_NVME_MMIO_SIZE 0x4000u
#define SIM_NVME_STOR_CAP  (256u * 1024u) /* 256 KiB per simulated SSD */

typedef struct sim_nvme_hw
{
    int           in_use;
    uint64_t      mmio_base;
    uint32_t      mmio_size;
    uint32_t      irq;

    /* Configurable controller properties. */
    uint64_t      cap;
    uint32_t      vs;
    uint32_t      dstrd;
    uint8_t       mdts;
    uint32_t      nsid;
    uint32_t      sector_size;
    uint8_t       lbads;
    uint16_t      ms_bytes;
    uint64_t      sector_count;
    char          model[41];
    char          serial[21];

    /* Live controller register state. */
    uint32_t      cc;
    uint32_t      csts;
    uint32_t      aqa;
    uint64_t      asq_pa;
    uint64_t      acq_pa;

    /* Queue state. */
    uint16_t      asq_depth, acq_depth;
    uint16_t      asq_head, acq_tail;
    uint8_t       acq_phase;

    int           io_cq_ready, io_sq_ready;
    uint64_t      iosq_pa, iocq_pa;
    uint16_t      iosq_depth, iocq_depth;
    uint16_t      iosq_head, iocq_tail;
    uint8_t       iocq_phase;
    uint8_t       iocq_ien;

    /* Diagnostics & fault-injection switches. */
    uint32_t      enable_count;
    uint32_t      disable_count;
    uint32_t      normal_shn_count;
    uint32_t      admin_cmds;
    uint32_t      io_reads;
    uint32_t      io_writes;
    uint32_t      io_flushes;
    uint32_t      prp_list_uses;
    uint32_t      irqs_fired;

    uint8_t       hang_disable;
    uint8_t       drop_next_io;
    uint8_t       inject_cfs;
    uint8_t       inject_bad_cid;
    uint8_t       inject_ro_err;
    uint8_t       inject_oob_err;
    uint64_t      seen_lbas[16];
    uint32_t      seen_lba_count;

    pthread_mutex_t lock;
    uint8_t       mmio_regs[SIM_NVME_MMIO_SIZE] __attribute__((aligned(4096)));
    uint8_t       storage[SIM_NVME_STOR_CAP];
} sim_nvme_hw_t;

static sim_nvme_hw_t g_nvme[SIM_NVME_MAX];

static void wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off + 0] = (uint8_t)(v & 0xFFu);
    buf[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    buf[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    buf[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64_le(uint8_t *buf, size_t off, uint64_t v)
{
    wr32_le(buf, off, (uint32_t)(v & 0xFFFFFFFFu));
    wr32_le(buf, off + 4, (uint32_t)(v >> 32));
}

static void nvme_sync_regs(sim_nvme_hw_t *h)
{
    wr64_le(h->mmio_regs, NVME_REG_CAP, h->cap);
    wr32_le(h->mmio_regs, NVME_REG_VS, h->vs);
    wr32_le(h->mmio_regs, NVME_REG_CC, h->cc);
    wr32_le(h->mmio_regs, NVME_REG_CSTS, h->csts);
    wr32_le(h->mmio_regs, NVME_REG_AQA, h->aqa);
    wr64_le(h->mmio_regs, NVME_REG_ASQ, h->asq_pa);
    wr64_le(h->mmio_regs, NVME_REG_ACQ, h->acq_pa);
}

static sim_nvme_hw_t *nvme_hw_create(uint64_t mmio_base, uint32_t irq,
                                     uint32_t dstrd, uint8_t mdts,
                                     uint32_t nsid, uint8_t lbads,
                                     uint64_t sector_count, const char *model)
{
    for (int i = 0; i < SIM_NVME_MAX; i++)
    {
        if (!g_nvme[i].in_use)
        {
            sim_nvme_hw_t *h = &g_nvme[i];
            memset(h, 0, sizeof(*h));
            pthread_mutex_init(&h->lock, NULL);
            h->in_use = 1;
            h->mmio_base = mmio_base;
            h->mmio_size = SIM_NVME_MMIO_SIZE;
            h->irq = irq;
            h->dstrd = dstrd;
            h->mdts = mdts;
            h->nsid = nsid;
            h->lbads = lbads;
            h->sector_size = 1u << lbads;
            h->sector_count = sector_count;
            snprintf(h->model, sizeof(h->model), "%s", model ? model : "MUPIX-NVME-SIM");
            snprintf(h->serial, sizeof(h->serial), "SN-NVME-%02d", i + 1);

            /* MQES=127 (128 entries), TO=10 (5s), DSTRD, CSS=NVM(1), MPSMIN=0, MPSMAX=4. */
            h->cap = 127ULL | (10ULL << 24) | ((uint64_t)dstrd << 32) |
                     (1ULL << 37) | (0ULL << 48) | (4ULL << 52);
            h->vs = 0x00010400u; /* NVMe 1.4.0 */
            nvme_sync_regs(h);
            return h;
        }
    }
    return NULL;
}

static void nvme_hw_reset_all(void)
{
    for (int i = 0; i < SIM_NVME_MAX; i++)
    {
        if (g_nvme[i].in_use)
            pthread_mutex_destroy(&g_nvme[i].lock);
        g_nvme[i].in_use = 0;
    }
}

static sim_nvme_hw_t *nvme_hw_find(uint64_t mmio_base)
{
    for (int i = 0; i < SIM_NVME_MAX; i++)
    {
        if (g_nvme[i].in_use && g_nvme[i].mmio_base == mmio_base)
            return &g_nvme[i];
    }
    return NULL;
}

static void nvme_hw_post_cqe(uint64_t cq_pa, uint16_t cq_depth,
                             uint16_t *cq_tail, uint8_t *cq_phase,
                             uint16_t sq_id, uint16_t sq_head,
                             uint16_t cid, uint16_t sf, uint32_t dw0)
{
    nvme_cqe_t *cq = (nvme_cqe_t *)test_phys_to_virt((phys_addr_t)cq_pa);
    if (!cq || cq_depth == 0)
        return;

    nvme_cqe_t *e = &cq[*cq_tail];
    e->dw0 = dw0;
    e->dw1 = 0;
    e->sq_head = sq_head;
    e->sq_id = sq_id;
    e->cid = cid;
    __atomic_store_n(&e->status, (uint16_t)((sf << 1) | (*cq_phase & 1u)),
                     __ATOMIC_RELEASE);

    (*cq_tail)++;
    if (*cq_tail >= cq_depth)
    {
        *cq_tail = 0;
        *cq_phase ^= 1u;
    }
}

/* Transfer @bytes between guest PRP1/PRP2 (including PRP list) and @disk_buf. */
static int nvme_hw_prp_xfer(sim_nvme_hw_t *h, uint64_t prp1, uint64_t prp2,
                            uint8_t *disk_buf, uint32_t bytes, int is_write)
{
    uint32_t off = 0;
    const uint32_t p1_off = (uint32_t)(prp1 & 0xFFFu);
    uint32_t n = 4096u - p1_off;
    if (n > bytes)
        n = bytes;

    uint8_t *p1 = (uint8_t *)test_phys_to_virt((phys_addr_t)prp1);
    if (!p1)
        return -1;
    if (is_write)
        memcpy(disk_buf, p1, n);
    else
        memcpy(p1, disk_buf, n);
    off += n;
    if (off == bytes)
        return 0;

    const uint32_t rem = bytes - off;
    const uint32_t extra_pages = (rem + 4095u) >> 12;
    if (extra_pages == 1u)
    {
        if (prp2 == 0 || (prp2 & 0xFFFu) != 0)
            return -1;
        uint8_t *p2 = (uint8_t *)test_phys_to_virt((phys_addr_t)prp2);
        if (!p2)
            return -1;
        if (is_write)
            memcpy(disk_buf + off, p2, rem);
        else
            memcpy(p2, disk_buf + off, rem);
        return 0;
    }

    /* Multi-page PRP list at prp2. */
    if (prp2 == 0 || (prp2 & 0xFFFu) != 0 || extra_pages > 512u)
        return -1;
    const uint64_t *list = (const uint64_t *)test_phys_to_virt((phys_addr_t)prp2);
    if (!list)
        return -1;
    h->prp_list_uses++;

    for (uint32_t i = 0; i < extra_pages; i++)
    {
        const uint64_t pa = list[i];
        if (pa == 0 || (pa & 0xFFFu) != 0)
            return -1;
        uint8_t *pg = (uint8_t *)test_phys_to_virt((phys_addr_t)pa);
        if (!pg)
            return -1;
        uint32_t chunk = bytes - off;
        if (chunk > 4096u)
            chunk = 4096u;
        if (is_write)
            memcpy(disk_buf + off, pg, chunk);
        else
            memcpy(pg, disk_buf + off, chunk);
        off += chunk;
    }
    return 0;
}

static void nvme_hw_exec_admin(sim_nvme_hw_t *h, uint16_t new_tail)
{
    nvme_sqe_t *sq = (nvme_sqe_t *)test_phys_to_virt((phys_addr_t)h->asq_pa);
    if (!sq || h->asq_depth == 0)
        return;

    while (h->asq_head != new_tail)
    {
        const nvme_sqe_t cmd = sq[h->asq_head];
        h->asq_head = (uint16_t)((h->asq_head + 1u) % h->asq_depth);
        h->admin_cmds++;

        uint16_t sf = 0;
        switch (cmd.opc)
        {
        case NVME_ADM_IDENTIFY:
        {
            uint8_t *dst = (uint8_t *)test_phys_to_virt((phys_addr_t)cmd.prp1);
            if (!dst)
            {
                sf = 0x0002u; /* Invalid Field */
                break;
            }
            memset(dst, 0, 4096u);
            const uint32_t cns = cmd.cdw10 & 0xFFu;
            if (cns == NVME_CNS_CONTROLLER)
            {
                dst[0] = 0x86u; dst[1] = 0x80u; /* VID */
                memset(dst + 4, ' ', 20);
                memcpy(dst + 4, h->serial, strlen(h->serial));
                memset(dst + 24, ' ', 40);
                memcpy(dst + 24, h->model, strlen(h->model));
                dst[77] = h->mdts;
                wr32_le(dst, 516, h->nsid); /* NN */
                dst[525] = 1u; /* VWC present */
            }
            else if (cns == NVME_CNS_ACTIVE_NSLIST)
            {
                if (h->nsid != 0)
                    wr32_le(dst, 0, h->nsid);
            }
            else if (cns == NVME_CNS_NAMESPACE)
            {
                if (cmd.nsid != h->nsid)
                {
                    sf = 0x000Bu; /* Invalid Namespace */
                    break;
                }
                wr64_le(dst, 0, h->sector_count); /* NSZE */
                wr64_le(dst, 8, h->sector_count); /* NCAP */
                wr64_le(dst, 16, h->sector_count); /* NUSE */
                dst[25] = 1u; /* NLBAF = 1 (2 formats: 0 and 1) */
                dst[26] = 1u; /* FLBAS = format index 1 */
                wr32_le(dst, 128u, (9u << 16)); /* LBAF[0]: 512B */
                wr32_le(dst, 132u, ((uint32_t)h->lbads << 16) | h->ms_bytes); /* LBAF[1] */
            }
            else
            {
                sf = 0x0002u;
            }
            break;
        }

        case NVME_ADM_CREATE_IOCQ:
        {
            const uint16_t qid = (uint16_t)(cmd.cdw10 & 0xFFFFu);
            const uint16_t qsize = (uint16_t)((cmd.cdw10 >> 16) & 0xFFFFu);
            if (qid != 1u || (cmd.cdw11 & 1u) == 0 || cmd.prp1 == 0)
            {
                sf = 0x0101u;
                break;
            }
            h->iocq_pa = cmd.prp1;
            h->iocq_depth = (uint16_t)(qsize + 1u);
            h->iocq_tail = 0;
            h->iocq_phase = 1u;
            h->iocq_ien = (uint8_t)((cmd.cdw11 >> 1) & 1u);
            h->io_cq_ready = 1;
            break;
        }

        case NVME_ADM_CREATE_IOSQ:
        {
            const uint16_t qid = (uint16_t)(cmd.cdw10 & 0xFFFFu);
            const uint16_t qsize = (uint16_t)((cmd.cdw10 >> 16) & 0xFFFFu);
            const uint16_t cqid = (uint16_t)((cmd.cdw11 >> 16) & 0xFFFFu);
            if (qid != 1u || cqid != 1u || !h->io_cq_ready ||
                (cmd.cdw11 & 1u) == 0 || cmd.prp1 == 0)
            {
                sf = 0x0101u;
                break;
            }
            h->iosq_pa = cmd.prp1;
            h->iosq_depth = (uint16_t)(qsize + 1u);
            h->iosq_head = 0;
            h->io_sq_ready = 1;
            break;
        }

        default:
            sf = 0x0001u; /* Invalid Opcode */
            break;
        }

        nvme_hw_post_cqe(h->acq_pa, h->acq_depth, &h->acq_tail, &h->acq_phase,
                         0, h->asq_head, cmd.cid, sf, 0);
    }
}

static void nvme_hw_exec_io(sim_nvme_hw_t *h, uint16_t new_tail,
                            int *fire_irq_out)
{
    nvme_sqe_t *sq = (nvme_sqe_t *)test_phys_to_virt((phys_addr_t)h->iosq_pa);
    if (!sq || !h->io_sq_ready || !h->io_cq_ready || h->iosq_depth == 0)
        return;

    while (h->iosq_head != new_tail)
    {
        const nvme_sqe_t cmd = sq[h->iosq_head];
        h->iosq_head = (uint16_t)((h->iosq_head + 1u) % h->iosq_depth);

        if (h->inject_cfs)
        {
            h->csts |= NVME_CSTS_CFS;
            nvme_sync_regs(h);
            return;
        }

        if (h->drop_next_io)
        {
            h->drop_next_io = 0;
            /* Record LBA seen, but do NOT post CQE (triggers timeout). */
            if (h->seen_lba_count < 16u)
                h->seen_lbas[h->seen_lba_count++] =
                    (uint64_t)cmd.cdw10 | ((uint64_t)cmd.cdw11 << 32);
            return;
        }

        uint16_t sf = 0;
        const uint64_t slba = (uint64_t)cmd.cdw10 | ((uint64_t)cmd.cdw11 << 32);
        const uint32_t nlb = (cmd.cdw12 & 0xFFFFu) + 1u;

        if (cmd.opc == NVME_IO_READ || cmd.opc == NVME_IO_WRITE)
        {
            if (h->seen_lba_count < 16u)
                h->seen_lbas[h->seen_lba_count++] = slba;

            const uint64_t byte_off = slba << h->lbads;
            const uint64_t byte_len = (uint64_t)nlb << h->lbads;

            if (h->inject_oob_err)
            {
                h->inject_oob_err = 0;
                sf = (0u << 8) | 0x80u; /* SCT=0 Generic, SC=0x80 LBA OOB */
            }
            else if (cmd.opc == NVME_IO_WRITE && h->inject_ro_err)
            {
                h->inject_ro_err = 0;
                sf = (1u << 8) | 0x82u; /* SCT=1 Cmd-Specific, SC=0x82 RO */
            }
            else if (cmd.nsid != h->nsid ||
                     slba >= h->sector_count ||
                     nlb > h->sector_count - slba ||
                     byte_off + byte_len > SIM_NVME_STOR_CAP)
            {
                sf = (0u << 8) | 0x80u;
            }
            else if (h->mdts != 0 && byte_len > (4096ULL << h->mdts))
            {
                sf = 0x0002u; /* Exceeds MDTS! */
            }
            else
            {
                const int is_write = (cmd.opc == NVME_IO_WRITE);
                if (nvme_hw_prp_xfer(h, cmd.prp1, cmd.prp2,
                                     h->storage + byte_off, (uint32_t)byte_len,
                                     is_write) != 0)
                {
                    sf = 0x0004u; /* Data transfer error */
                }
                else if (is_write)
                {
                    h->io_writes++;
                }
                else
                {
                    h->io_reads++;
                }
            }
        }
        else if (cmd.opc == NVME_IO_FLUSH)
        {
            if (cmd.nsid != h->nsid)
                sf = 0x000Bu;
            else
                h->io_flushes++;
        }
        else
        {
            sf = 0x0001u;
        }

        uint16_t rep_cid = cmd.cid;
        if (h->inject_bad_cid)
        {
            h->inject_bad_cid = 0;
            rep_cid = (uint16_t)(cmd.cid ^ 0x55AAu);
        }

        nvme_hw_post_cqe(h->iocq_pa, h->iocq_depth, &h->iocq_tail,
                         &h->iocq_phase, 1u, h->iosq_head, rep_cid, sf, 0);
        if (h->iocq_ien && h->irq != 0)
            *fire_irq_out = 1;
    }
}

static void nvme_hw_on_mmio_write(sim_nvme_hw_t *h, size_t off, uint32_t val)
{
    int fire_irq = 0;
    uint32_t irq_num = 0;

    pthread_mutex_lock(&h->lock);

    const uint32_t stride = 4u << h->dstrd;
    const uint32_t asq_db = NVME_REG_DBS;
    const uint32_t acq_db = NVME_REG_DBS + stride;
    const uint32_t iosq_db = NVME_REG_DBS + 2u * stride;
    const uint32_t iocq_db = NVME_REG_DBS + 3u * stride;

    if (off == NVME_REG_AQA)
    {
        h->aqa = val;
        h->asq_depth = (uint16_t)((val & 0xFFFu) + 1u);
        h->acq_depth = (uint16_t)(((val >> 16) & 0xFFFu) + 1u);
    }
    else if (off == NVME_REG_ASQ)
    {
        h->asq_pa = (h->asq_pa & 0xFFFFFFFF00000000ULL) | (uint64_t)val;
    }
    else if (off == NVME_REG_ASQ + 4u)
    {
        h->asq_pa = (h->asq_pa & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
    }
    else if (off == NVME_REG_ACQ)
    {
        h->acq_pa = (h->acq_pa & 0xFFFFFFFF00000000ULL) | (uint64_t)val;
    }
    else if (off == NVME_REG_ACQ + 4u)
    {
        h->acq_pa = (h->acq_pa & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
    }
    else if (off == NVME_REG_CC)
    {
        const uint32_t old_cc = h->cc;
        h->cc = val;

        if ((val & NVME_CC_SHN_MASK) == NVME_CC_SHN_NORMAL &&
            (old_cc & NVME_CC_SHN_MASK) != NVME_CC_SHN_NORMAL)
        {
            h->normal_shn_count++;
            h->csts = (h->csts & ~NVME_CSTS_SHST_MASK) | NVME_CSTS_SHST_DONE;
        }

        if ((val & NVME_CC_EN) && !(old_cc & NVME_CC_EN))
        {
            h->enable_count++;
            h->asq_head = 0;
            h->acq_tail = 0;
            h->acq_phase = 1u;
            h->io_cq_ready = 0;
            h->io_sq_ready = 0;
            h->csts = NVME_CSTS_RDY;
        }
        else if (!(val & NVME_CC_EN) && (old_cc & NVME_CC_EN))
        {
            h->disable_count++;
            if (!h->hang_disable)
            {
                h->csts &= ~NVME_CSTS_RDY;
                h->io_cq_ready = 0;
                h->io_sq_ready = 0;
            }
        }
    }
    else if (off == asq_db && (h->csts & NVME_CSTS_RDY))
    {
        nvme_hw_exec_admin(h, (uint16_t)(val & 0xFFFFu));
    }
    else if (off == iosq_db && (h->csts & NVME_CSTS_RDY))
    {
        nvme_hw_exec_io(h, (uint16_t)(val & 0xFFFFu), &fire_irq);
    }
    else if (off == acq_db || off == iocq_db)
    {
        /* CQ head doorbell acknowledged. */
    }

    nvme_sync_regs(h);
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

int sdk_device_info(int dev_fd, mupix_device_info_t *out)
{
    return xlat(device_get_info(dev_fd, out));
}

int sdk_mmio_map(int dev_fd, void *vaddr)
{
    return xlat(device_mmio_map(dev_fd, (uintptr_t)vaddr));
}

int sdk_device_mmio_unmap(int dev_fd, void *vaddr)
{
    return xlat(device_mmio_unmap(dev_fd, (uintptr_t)vaddr));
}

int sdk_io_in(int dev_fd, uint32_t port, uint32_t width)
{
    return xlat(device_io_in(dev_fd, port, width));
}

int sdk_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    return xlat(device_io_out(dev_fd, port, value, width));
}

int sdk_device_dma_alloc(int dev_fd, size_t size, uint32_t flags)
{
    return xlat(device_dma_alloc(dev_fd, size, flags));
}

int sdk_device_dma_quiesce(int dev_fd)
{
    return xlat(device_dma_quiesce(dev_fd));
}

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

int sdk_shm_map(int fd, void *vaddr, uint32_t flags)
{
    return xlat(shm_map(fd, (uintptr_t)vaddr, flags));
}

int sdk_shm_unmap(void *vaddr)
{
    return xlat(shm_unmap((uintptr_t)vaddr));
}

int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    return xlat(device_irq_wait(dev_fd, timeout_ms, count_out));
}

int sdk_device_irq_ack(int dev_fd)
{
    return xlat(device_irq_ack(dev_fd));
}

int sdk_device_release(int dev_fd)
{
    return xlat(device_release(dev_fd));
}

int sdk_service_open(const char *name, unsigned int access)
{
    (void)name; (void)access;
    return 55;
}

int sdk_ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    (void)ep_fd; (void)msg;
    return 0;
}

int sdk_close(int fd)
{
    if (fd == 55)
        return 0;
    return xlat(host_close_fd(current_proc(), fd));
}

ssize_t sdk_read(int fd, void *buf, size_t count)
{
    (void)fd; (void)buf; (void)count;
    HOST_ERRNO = EAGAIN;
    return -1;
}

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

int sdk_munmap(void *addr, size_t len)
{
    (void)addr; (void)len;
    return 0;
}

static const mupix_drv_ctx_t *prep_mmio_ctx(const mupix_drv_ctx_t *ctx,
                                            mupix_drv_ctx_t *copy,
                                            sim_nvme_hw_t **hw_out)
{
    *copy = *ctx;
    sim_nvme_hw_t *h = nvme_hw_find(ctx->info.mmio_base);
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
    sim_nvme_hw_t *h = NULL;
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
    sim_nvme_hw_t *h = NULL;
    const int rc = sdk_real_mmio_write32(prep_mmio_ctx(ctx, &tmp, &h), offset, val);
    if (rc == 0 && h)
        nvme_hw_on_mmio_write(h, offset, val);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Helpers to register and claim an NVMe device                        */
/* ------------------------------------------------------------------ */

static int register_nvme_dev(const char *name, uint8_t bus, sim_nvme_hw_t *h,
                             uint32_t *id_out, uint32_t *gen_out)
{
    device_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.name = name;
    desc.kind = DEVICE_KIND_BLOCK;
    desc.bus_type = DEVICE_BUS_PCI;
    desc.vendor_id = 0x8086u;
    desc.device_id = 0x5845u;
    desc.class_code = 0x010802u; /* Mass Storage / NVM / NVMe */
    desc.bus_addr = device_pci_addr(0, bus, 0, 0);
    desc.mmio_base = (phys_addr_t)h->mmio_base;
    desc.mmio_size = h->mmio_size;
    desc.irq = h->irq;
    desc.flags = 0u; /* Exclusive MSI */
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
/* Test 1: Merged manifest upgrade & PCI class 01:08:02 matching       */
/* ------------------------------------------------------------------ */

static void test_manifest_matching(void)
{
    TEST_BEGIN("Merged profiles/drivers.conf + drivers/nvme/manifest.conf matching");

    size_t len1 = 0, len2 = 0;
    char *base = read_entire_file("profiles/drivers.conf", &len1);
    char *nvme = read_entire_file("drivers/nvme/manifest.conf", &len2);
    TEST_ASSERT(base != NULL && nvme != NULL, "read manifest files");
    if (!base || !nvme)
    {
        free(base);
        free(nvme);
        return;
    }

    char *merged = malloc(len1 + len2 + 2u);
    memcpy(merged, base, len1);
    merged[len1] = '\n';
    memcpy(merged + len1 + 1u, nvme, len2 + 1u);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, NULL, NULL);
    const int n = drvmgr_parse_manifests(&mgr, merged, len1 + 1u + len2);
    TEST_ASSERT(n > 0, "merged manifests parsed cleanly");

    mupix_device_info_t info;
    memset(&info, 0, sizeof(info));
    info.dev_id = 1;
    info.dev_gen = 1;
    info.bus_type = DEVICE_BUS_PCI;
    info.kind = DEVICE_KIND_BLOCK;
    info.vendor_id = 0x144Du; /* Samsung */
    info.device_id = 0xA80Au; /* PM9A1 NVMe */
    info.class_code = 0x010802u;
    info.mmio_base = 0x3800000000ULL;
    info.mmio_size = 0x4000u;
    info.irq = 32u;
    snprintf(info.name, sizeof(info.name), "pci-01.00.0");

    drv_match_result_t res;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT(res.manifest_idx >= 0 && res.error == DRV_ERR_NONE,
                "NVMe PCI class 01:08:02 matches manifest");
    if (res.manifest_idx >= 0)
    {
        const drv_manifest_t *m = &mgr.manifests[res.manifest_idx];
        TEST_ASSERT(strcmp(m->name, "nvme") == 0, "upgraded placeholder name is nvme");
        TEST_ASSERT(strcmp(m->exec_path, "/drv_nvme") == 0, "exec path is /drv_nvme");
        TEST_ASSERT(strcmp(m->iface, "block.v2") == 0, "interface upgraded to block.v2");
        TEST_ASSERT((m->flags & DRV_MANIFEST_ENABLED) != 0, "upgraded manifest is enabled");
        TEST_ASSERT_EQ(m->priority, 200, "priority upgraded to 200");
    }

    /* Non-NVMe class (AHCI 01:06:01) must NOT match NVMe manifest. */
    info.class_code = 0x010601u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "AHCI class 01:06:01 does not match NVMe manifest");

    free(merged);
    free(base);
    free(nvme);
}

/* ------------------------------------------------------------------ */
/* Test 2: Full 512B NVMe 1.4 I/O, PRP2/PRP-list, MDTS, MSI & rebind  */
/* ------------------------------------------------------------------ */

static void test_nvme_512b_full_lifecycle(void)
{
    TEST_BEGIN("NVMe 512B full lifecycle (64-bit BAR, DSTRD=1, NSID=2, MDTS=2, PRP-list, MSI, rebind)");

    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    process_t *p = make_proc(101, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    /* 512B sectors, 512 sectors (256 KiB), DSTRD=1 (8B stride), MDTS=2 (16 KiB max/cmd), NSID=2, MSI IRQ 32. */
    sim_nvme_hw_t *hw = nvme_hw_create(0x3800000000ULL, 32u, 1u, 2u, 2u, 9u,
                                       512u, "ASUS-VivoBook-NVMe");
    TEST_ASSERT(hw != NULL, "create simulated NVMe controller");

    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(register_nvme_dev("pci-01.00.0", 1, hw, &dev_id, &dev_gen),
                   0, "register 64-bit BAR NVMe device");

    mupix_drv_ctx_t sdk;
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim & init SDK");

    nvme_dev_t ndev;
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "nvme_init succeeds");
    TEST_ASSERT_EQ(ndev.nsid, 2u, "discovered active non-1 namespace NSID=2");
    TEST_ASSERT_EQ(ndev.sector_size, 512u, "sector_size == 512");
    TEST_ASSERT_EQ(ndev.lba_shift, 9u, "lba_shift == 9");
    TEST_ASSERT_EQ(ndev.sector_count, 512u, "sector_count == 512");
    TEST_ASSERT_EQ(ndev.max_xfer_bytes, 16384u, "MDTS=2 caps max_xfer_bytes to 16 KiB");
    TEST_ASSERT(strcmp(ndev.model, "ASUS-VivoBook-NVMe") == 0, "model string decoded");
    TEST_ASSERT_EQ(hw->enable_count, 1u, "controller enabled once");

    /* 1. Single-sector write & readback. */
    uint8_t wbuf[65536];
    uint8_t rbuf[65536];
    for (size_t i = 0; i < sizeof(wbuf); i++)
        wbuf[i] = (uint8_t)((i * 37u + 0x5Au) & 0xFFu);

    TEST_ASSERT_EQ(nvme_write(&ndev, 0, 1, wbuf), 0, "1-sector write");
    memset(rbuf, 0, 512);
    TEST_ASSERT_EQ(nvme_read(&ndev, 0, 1, rbuf), 0, "1-sector read");
    TEST_ASSERT(memcmp(wbuf, rbuf, 512) == 0, "1-sector data matches");

    /* 2. 2-page (8 KiB = 16 sectors) transfer -> PRP1 + PRP2 direct. */
    TEST_ASSERT_EQ(nvme_write(&ndev, 16, 16, wbuf + 1024), 0, "8 KiB write (PRP1+PRP2)");
    memset(rbuf, 0, 8192);
    TEST_ASSERT_EQ(nvme_read(&ndev, 16, 16, rbuf), 0, "8 KiB read (PRP1+PRP2)");
    TEST_ASSERT(memcmp(wbuf + 1024, rbuf, 8192) == 0, "8 KiB data matches");

    /* 3. Full 64 KiB (128 sectors) transfer -> PRP-list + MDTS=2 4-chunk split! */
    const uint32_t prp_before = hw->prp_list_uses;
    TEST_ASSERT_EQ(nvme_write(&ndev, 64, 128, wbuf), 0, "64 KiB write (PRP-list + MDTS chunking)");
    memset(rbuf, 0, 65536);
    TEST_ASSERT_EQ(nvme_read(&ndev, 64, 128, rbuf), 0, "64 KiB read (PRP-list + MDTS chunking)");
    TEST_ASSERT(memcmp(wbuf, rbuf, 65536) == 0, "64 KiB data byte-identical");
    TEST_ASSERT(hw->prp_list_uses > prp_before, "PRP list path exercised");

    /* 4. Zero-copy physical DMA with NON-PAGE-ALIGNED start offset (+512B straddling pages!). */
    mupix_drv_dma_buf_t zc_buf;
    TEST_ASSERT_EQ(mupix_drv_dma_alloc(&sdk, 16384u, &zc_buf), 0, "alloc 16 KiB zero-copy DMA");
    uint8_t *zc_ptr = (uint8_t *)zc_buf.virt + 512u;
    for (size_t i = 0; i < 12288u; i++)
        zc_ptr[i] = (uint8_t)((i * 19u + 0xA3u) & 0xFFu);
    TEST_ASSERT_EQ(nvme_write_phys(&ndev, 200, 24, zc_buf.phys + 512u), 0,
                   "unaligned +512B zero-copy 12 KiB write");
    memset(zc_ptr, 0, 12288u);
    TEST_ASSERT_EQ(nvme_read_phys(&ndev, 200, 24, zc_buf.phys + 512u), 0,
                   "unaligned +512B zero-copy 12 KiB read");
    int unaligned_ok = 1;
    for (size_t i = 0; i < 12288u; i++)
    {
        if (zc_ptr[i] != (uint8_t)((i * 19u + 0xA3u) & 0xFFu))
        {
            unaligned_ok = 0;
            break;
        }
    }
    TEST_ASSERT(unaligned_ok, "unaligned zero-copy PRP1+PRP-list transfer byte-identical");
    TEST_ASSERT_EQ(mupix_drv_dma_free(&sdk, &zc_buf), 0, "free zero-copy DMA");

    /* 5. FLUSH command. */
    TEST_ASSERT_EQ(nvme_flush(&ndev), 0, "nvme_flush succeeds");
    TEST_ASSERT_EQ(hw->io_flushes, 1u, "controller executed FLUSH");

    /* 6. CQE phase-bit wraparound (> 140 commands wraps depth-64 ring > 2x). */
    int wrap_ok = 1;
    for (uint32_t i = 0; i < 140u; i++)
    {
        uint8_t sec[512];
        if (nvme_read(&ndev, i & 0x3Fu, 1, sec) != 0)
        {
            wrap_ok = 0;
            break;
        }
    }
    TEST_ASSERT(wrap_ok, "140 sequential commands wrap SQ/CQ & invert CQE phase cleanly");
    TEST_ASSERT(hw->irqs_fired >= 140u, "MSI interrupts dispatched for I/O completions");

    /* 7. Controller-reported status errors do NOT fault healthy controller. */
    hw->inject_ro_err = 1;
    TEST_ASSERT_EQ(nvme_write(&ndev, 0, 1, wbuf), -EROFS, "NVMe RO status maps to -EROFS");
    hw->inject_oob_err = 1;
    TEST_ASSERT_EQ(nvme_read(&ndev, 0, 1, rbuf), -ERANGE, "NVMe LBA OOB status maps to -ERANGE");
    TEST_ASSERT_EQ(ndev.faulted, 0, "non-fatal media errors do not fault controller");
    TEST_ASSERT_EQ(nvme_read(&ndev, 0, 1, rbuf), 0, "subsequent I/O succeeds after media error");
    TEST_ASSERT(memcmp(wbuf, rbuf, 512) == 0, "LBA 0 preserved");

    /* Range check before hardware submission. */
    TEST_ASSERT_EQ(nvme_read(&ndev, 512, 1, rbuf), -ERANGE, "driver rejects out-of-range LBA");

    /* 8. Graceful shutdown: normal SHN=1 -> SHST=2, disable CC.EN=0, quiesce, 0 PMM leaks. */
    nvme_shutdown(&ndev);
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 1, "clean shutdown verified DMA quiesced");
    TEST_ASSERT_EQ(hw->normal_shn_count, 1u, "normal shutdown notification sent");
    TEST_ASSERT_EQ(hw->disable_count, 1u, "controller disabled cleanly");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM pages leaked after clean shutdown");

    /* 9. Rebind at owner_gen+1 and verify data persisted on the SSD! */
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "rebind claim succeeds");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "nvme_init on rebind succeeds");
    memset(rbuf, 0, 65536);
    TEST_ASSERT_EQ(nvme_read(&ndev, 64, 128, rbuf), 0, "read back 64 KiB after rebind");
    TEST_ASSERT(memcmp(wbuf, rbuf, 65536) == 0, "data persisted intact across rebind");

    nvme_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM pages leaked after rebind shutdown");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

/* ------------------------------------------------------------------ */
/* Test 3: Native 4Kn (4096-byte sector) NVMe namespace                */
/* ------------------------------------------------------------------ */

static void test_nvme_4kn_namespace(void)
{
    TEST_BEGIN("NVMe 4Kn (4096-byte sector) namespace");

    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    process_t *p = make_proc(102, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    /* LBADS=12 -> 4096B sectors, 64 blocks = 256 KiB, polling mode (irq=0). */
    sim_nvme_hw_t *hw = nvme_hw_create(0x3800020000ULL, 0u, 0u, 0u, 1u, 12u,
                                       64u, "NVMe-4Kn-Drive");
    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(register_nvme_dev("pci-02.00.0", 2, hw, &dev_id, &dev_gen), 0,
                   "register 4Kn NVMe");

    mupix_drv_ctx_t sdk;
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim 4Kn NVMe");

    nvme_dev_t ndev;
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "nvme_init 4Kn succeeds");
    TEST_ASSERT_EQ(ndev.sector_size, 4096u, "4Kn sector_size == 4096");
    TEST_ASSERT_EQ(ndev.lba_shift, 12u, "4Kn lba_shift == 12");
    TEST_ASSERT_EQ(ndev.sector_count, 64u, "4Kn sector_count == 64");

    uint8_t wbuf[16384], rbuf[16384];
    for (size_t i = 0; i < sizeof(wbuf); i++)
        wbuf[i] = (uint8_t)((i * 13u + 7u) & 0xFFu);

    TEST_ASSERT_EQ(nvme_write(&ndev, 10, 4, wbuf), 0, "4Kn 4-block (16 KiB) write");
    memset(rbuf, 0, sizeof(rbuf));
    TEST_ASSERT_EQ(nvme_read(&ndev, 10, 4, rbuf), 0, "4Kn 4-block (16 KiB) read");
    TEST_ASSERT(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0, "4Kn data byte-identical");
    TEST_ASSERT_EQ(nvme_flush(&ndev), 0, "4Kn flush succeeds");

    nvme_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "4Kn zero PMM leaks");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

/* ------------------------------------------------------------------ */
/* Test 4: Dual concurrent NVMe controllers under pthreads             */
/* ------------------------------------------------------------------ */

typedef struct dual_worker_arg
{
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t pid;
    uint8_t  seed;
    int      ok;
} dual_worker_arg_t;

static void *dual_nvme_worker(void *raw)
{
    dual_worker_arg_t *a = (dual_worker_arg_t *)raw;
    process_t *p = make_proc(a->pid, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    mupix_drv_ctx_t sdk;
    nvme_dev_t ndev;
    int ok = 1;

    if (claim_and_init_sdk(a->dev_id, a->dev_gen, &sdk) != 0)
        ok = 0;
    else if (nvme_init(&ndev, &sdk) != 0)
    {
        mupix_drv_shutdown(&sdk, 1);
        ok = 0;
    }
    else
    {
        uint8_t wbuf[8192], rbuf[8192];
        for (uint32_t round = 0; round < 32u && ok; round++)
        {
            for (size_t i = 0; i < sizeof(wbuf); i++)
                wbuf[i] = (uint8_t)(a->seed + round + (i & 0xFFu));
            const uint64_t lba = (round * 16u) % 256u;
            if (nvme_write(&ndev, lba, 16, wbuf) != 0 ||
                nvme_read(&ndev, lba, 16, rbuf) != 0 ||
                memcmp(wbuf, rbuf, sizeof(wbuf)) != 0)
            {
                ok = 0;
            }
        }
        if (ok && nvme_flush(&ndev) != 0)
            ok = 0;
        nvme_shutdown(&ndev);
        if (!ndev.dma_quiesced_ok)
            ok = 0;
        mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    }

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
    a->ok = ok;
    return NULL;
}

static void test_dual_concurrent_nvme(void)
{
    TEST_BEGIN("Dual concurrent NVMe controllers under pthreads (zero global state)");

    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    sim_nvme_hw_t *hw1 = nvme_hw_create(0x3800100000ULL, 33u, 0u, 3u, 1u, 9u,
                                        512u, "NVMe-Slot-A");
    sim_nvme_hw_t *hw2 = nvme_hw_create(0x3800200000ULL, 34u, 2u, 2u, 1u, 9u,
                                        512u, "NVMe-Slot-B");

    dual_worker_arg_t w1 = { .pid = 201, .seed = 0x11u };
    dual_worker_arg_t w2 = { .pid = 202, .seed = 0x99u };

    TEST_ASSERT_EQ(register_nvme_dev("pci-03.00.0", 3, hw1, &w1.dev_id, &w1.dev_gen),
                   0, "register controller A");
    TEST_ASSERT_EQ(register_nvme_dev("pci-04.00.0", 4, hw2, &w2.dev_id, &w2.dev_gen),
                   0, "register controller B");

    pthread_t th1, th2;
    TEST_ASSERT_EQ(pthread_create(&th1, NULL, dual_nvme_worker, &w1), 0, "spawn worker A");
    TEST_ASSERT_EQ(pthread_create(&th2, NULL, dual_nvme_worker, &w2), 0, "spawn worker B");
    pthread_join(th1, NULL);
    pthread_join(th2, NULL);

    TEST_ASSERT_EQ(w1.ok, 1, "controller A concurrent I/O & teardown passed");
    TEST_ASSERT_EQ(w2.ok, 1, "controller B concurrent I/O & teardown passed");
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after dual concurrent NVMe");
}

/* ------------------------------------------------------------------ */
/* Test 5: Fault-injection hardening (quarantine, timeout, CFS, CID)   */
/* ------------------------------------------------------------------ */

static void test_nvme_fault_hardening(void)
{
    TEST_BEGIN("NVMe fault hardening (failed disable quarantine, timeout isolation, CFS, CID mismatch)");

    /* --- 5A: Failed controller disable MUST quarantine device & ALL DMA pages --- */
    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    process_t *p = make_proc(301, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    sim_nvme_hw_t *hw = nvme_hw_create(0x3800300000ULL, 0u, 0u, 0u, 1u, 9u,
                                       128u, "NVMe-HangDisable");
    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(register_nvme_dev("pci-05.00.0", 5, hw, &dev_id, &dev_gen), 0,
                   "register hang-disable NVMe");

    mupix_drv_ctx_t sdk;
    nvme_dev_t ndev;
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim hang-disable NVMe");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "init hang-disable NVMe");
    const int pages_allocated = pmm_live_count();
    TEST_ASSERT(pages_allocated >= 22, "NVMe allocated >= 22 DMA pages (4 queues + aux + bounce)");

    hw->hang_disable = 1; /* Controller refuses to clear CSTS.RDY! */
    nvme_shutdown(&ndev);
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 0, "failed disable does NOT claim DMA quiesced");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);

    /* Every single DMA page MUST stay quarantined (never returned to PMM!). */
    TEST_ASSERT_EQ(pmm_live_count(), pages_allocated,
                   "all NVMe DMA pages quarantined on failed disable");

    mupix_device_info_t list[8];
    int nlist = device_list(list, 8, NULL);
    int found_quarantined = 0;
    for (int i = 0; i < nlist; i++)
    {
        if (list[i].dev_id == dev_id && list[i].state == DEVICE_STATE_QUARANTINED)
            found_quarantined = 1;
    }
    TEST_ASSERT(found_quarantined, "device transitioned to DEVICE_STATE_QUARANTINED");

    /* Reclaim must be rejected with -ENODEV. */
    uint32_t og = 0;
    TEST_ASSERT_EQ(device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &og),
                   -ENODEV, "quarantined NVMe rejects reclaim");

    /* --- 5B: Command timeout must fault controller and prevent request mixing --- */
    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    hw = nvme_hw_create(0x3800400000ULL, 0u, 0u, 0u, 1u, 9u, 128u, "NVMe-Timeout");
    TEST_ASSERT_EQ(register_nvme_dev("pci-06.00.0", 6, hw, &dev_id, &dev_gen), 0,
                   "register timeout NVMe");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim timeout NVMe");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "init timeout NVMe");

    uint8_t sec[512];
    memset(sec, 0xCC, sizeof(sec));
    hw->drop_next_io = 1;
    TEST_ASSERT_EQ(nvme_write(&ndev, 51, 1, sec), -ETIMEDOUT,
                   "dropped I/O returns -ETIMEDOUT");
    TEST_ASSERT_EQ(ndev.faulted, 1, "timeout latches faulted=1");
    TEST_ASSERT_EQ(ndev.initialized, 0, "timeout clears initialized=0");
    TEST_ASSERT_EQ(hw->disable_count, 1u, "timeout immediately disables controller");

    /* Follow-up write MUST be rejected cleanly without reaching hardware! */
    TEST_ASSERT_EQ(nvme_write(&ndev, 52, 1, sec), -EIO,
                   "post-timeout write rejected without touching queue");
    TEST_ASSERT_EQ(hw->seen_lba_count, 1u, "controller never saw mixed LBA 52");
    TEST_ASSERT_EQ(hw->seen_lbas[0], 51u, "only original LBA 51 reached hardware");

    nvme_shutdown(&ndev);
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 1, "already-disabled controller still quiesces cleanly");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after clean post-timeout teardown");

    /* --- 5C: Controller Fatal Status (CSTS.CFS) aborts immediately --- */
    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    hw = nvme_hw_create(0x3800500000ULL, 0u, 0u, 0u, 1u, 9u, 128u, "NVMe-CFS");
    TEST_ASSERT_EQ(register_nvme_dev("pci-07.00.0", 7, hw, &dev_id, &dev_gen), 0,
                   "register CFS NVMe");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim CFS NVMe");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "init CFS NVMe");

    hw->inject_cfs = 1;
    TEST_ASSERT_EQ(nvme_read(&ndev, 0, 1, sec), -EIO, "CSTS.CFS aborts with -EIO");
    TEST_ASSERT_EQ(ndev.faulted, 1, "CSTS.CFS latches faulted=1");
    nvme_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after CFS teardown");

    /* --- 5D: Mismatched CQE CID detects protocol desync --- */
    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    hw = nvme_hw_create(0x3800600000ULL, 0u, 0u, 0u, 1u, 9u, 128u, "NVMe-BadCID");
    TEST_ASSERT_EQ(register_nvme_dev("pci-08.00.0", 8, hw, &dev_id, &dev_gen), 0,
                   "register bad-CID NVMe");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim bad-CID NVMe");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), 0, "init bad-CID NVMe");

    hw->inject_bad_cid = 1;
    TEST_ASSERT_EQ(nvme_read(&ndev, 0, 1, sec), -EIO, "mismatched CID returns -EIO");
    TEST_ASSERT_EQ(ndev.faulted, 1, "mismatched CID latches faulted=1");
    nvme_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after CID desync teardown");

    /* --- 5E: Unsupported capabilities / metadata cleanly roll back --- */
    pmm_reset();
    nvme_hw_reset_all();
    object_init();
    device_init();

    hw = nvme_hw_create(0x3800700000ULL, 0u, 0u, 0u, 1u, 9u, 128u, "NVMe-BadMeta");
    hw->ms_bytes = 8u; /* Unsupported non-zero metadata size */
    TEST_ASSERT_EQ(register_nvme_dev("pci-09.00.0", 9, hw, &dev_id, &dev_gen), 0,
                   "register unsupported-metadata NVMe");
    TEST_ASSERT_EQ(claim_and_init_sdk(dev_id, dev_gen, &sdk), 0, "claim unsupported-metadata NVMe");
    TEST_ASSERT_EQ(nvme_init(&ndev, &sdk), -ENODEV, "non-zero metadata format rejected");
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 1, "partial init rollback quiesces DMA");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks on init rollback");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

int main(void)
{
    printf("=== MUPIX 0.8-A Standalone NVMe Driver Integration Tests ===\n\n");

    test_manifest_matching();
    test_nvme_512b_full_lifecycle();
    test_nvme_4kn_namespace();
    test_dual_concurrent_nvme();
    test_nvme_fault_hardening();

    printf("\n=== Summary: %d passed, %d failed ===\n",
           tests_passed, tests_failed);
    return tests_failed != 0 ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
