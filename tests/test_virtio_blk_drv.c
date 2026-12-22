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
 * Real-code end-to-end host integration test for MUPIX 0.7-H:
 *   Standalone Modular VirtIO Block Driver (drivers/virtio_blk)
 *
 * Compiles and links the REAL:
 *   - drivers/virtio_blk/virtio_blk_core.c  (public SDK headers only!)
 *   - libc/src/driver_sdk.c                 (Driver SDK runtime)
 *   - user/drvmgr/drvmgr_core.c             (Driver Manager matching & lifecycle)
 *   - kernel/device/device.c                (Dynamic Device Manager, claims, DMA/IRQ)
 *   - kernel/mm/shmem.c                     (Device-scoped DMA & quarantine)
 *   - kernel/object/object.c                (Object handles & refcounting)
 *   - kernel/mm/vma.c                       (VMA list)
 *   - kernel/time/time_math.c               (Tick math)
 *   - kernel/syscall/errno.c                (Errno mapping)
 *
 * Drives 4 simulated VirtIO Block hardware devices (MMIO v2, MMIO v1,
 * PCI legacy PIO, and PCI modern MMIO) executing real VirtIO split-virtqueue
 * descriptor chains over real PMM-allocated DMA memory.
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

/* Avoid redeclaring identical ABI structs already included from <kernel/device.h>. */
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
#include "drivers/virtio_blk/virtio_blk_core.h"

/* Real bounds-checked MMIO accessors compiled inside libc/src/driver_sdk.c. */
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
/* Synthetic 32-bit guest-physical PMM arena (fits 32-bit legacy PFN!) */
/* ------------------------------------------------------------------ */

#define HOST_PMM_PAGES    1024u
#define SIM_PMM_PHYS_BASE 0x10000000ULL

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
/* Kernel allocator, paging, scheduler & process/FD table stubs        */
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

static int host_transfer_fd(process_t *src, int src_fd, process_t *dst,
                            uint32_t rights)
{
    object_header_t *obj = NULL;
    uint32_t granted = 0;

    if (!src || !dst || !src->objects || !dst->objects ||
        src_fd < 0 || src_fd >= FD_MAX)
        return -EBADF;
    spin_lock(&src->fd_lock);
    if (src->fd_map[src_fd] == OBJECT_HANDLE_INVALID ||
        object_handle_lookup(src->objects, src->fd_map[src_fd], &obj,
                             &granted) != OBJ_OK || !obj)
    {
        spin_unlock(&src->fd_lock);
        return -EBADF;
    }
    if ((granted & OBJECT_ACCESS_TRANSFER) == 0)
    {
        spin_unlock(&src->fd_lock);
        return -EACCES;
    }
    object_reference(obj);
    spin_unlock(&src->fd_lock);

    sched_task_t *saved = g_current_task;
    sched_task_t tmp = { .pid = dst->pid, .proc = dst };
    g_current_task = &tmp;
    int dst_fd = fd_install_object(obj, rights & granted);
    if (dst_fd < 0)
        object_dereference(obj);
    g_current_task = saved;
    return dst_fd;
}

/* ------------------------------------------------------------------ */
/* Simulated VirtIO Block Hardware Devices (MMIO v1/v2, PCI PIO/MMIO)  */
/* ------------------------------------------------------------------ */

#define SIM_MAX_DISKS      8
#define SIM_DISK_SECTORS   64u
#define SIM_DISK_BYTES     (SIM_DISK_SECTORS * 512u)

typedef enum sim_hw_kind
{
    SIM_HW_MMIO_V2     = 1,
    SIM_HW_MMIO_V1     = 2,
    SIM_HW_PCI_LEGACY  = 3,
    SIM_HW_PCI_MODERN  = 4,
} sim_hw_kind_t;

typedef struct sim_vblk_hw
{
    int           in_use;
    sim_hw_kind_t kind;
    uint64_t      mmio_base;
    uint32_t      mmio_size;
    uint32_t      io_base;
    uint32_t      io_size;

    uint32_t      magic;
    uint32_t      virtio_dev_id;
    uint32_t      features_lo;
    uint32_t      features_hi;
    uint64_t      capacity;
    uint16_t      qsize_max;
    uint16_t      qsize_sel;
    uint8_t       read_only;
    uint8_t       reject_features;
    uint8_t       status;
    uint32_t      dev_feat_sel;
    uint32_t      drv_feat_sel;
    uint32_t      queue_sel;
    uint32_t      queue_ready;
    uint32_t      isr;
    uint32_t      guest_page_size;
    uint32_t      queue_align;

    uint64_t      desc_pa;
    uint64_t      avail_pa;
    uint64_t      used_pa;
    uint16_t      last_avail;

    uint32_t      reset_count;
    uint32_t      io_count;
    uint32_t      flush_count;
    uint32_t      irq;
    uint32_t      irqs_fired;
    uint8_t       hang_reset;   /* if 1, STATUS=0 reset fails and queue stays active */
    uint8_t       defer_io;     /* if 1, QUEUE_NOTIFY defers processing (triggers timeout) */
    uint8_t       complete_on_wait; /* finish deferred I/O on irq_wait */
    uint64_t      seen_sectors[8];
    uint32_t      seen_count;

    pthread_mutex_t lock;
    uint8_t       mmio_regs[0x4000] __attribute__((aligned(4096)));
    uint8_t       storage[SIM_DISK_BYTES];
} sim_vblk_hw_t;

static sim_vblk_hw_t g_hw[SIM_MAX_DISKS];

static void hw_write_u32_le(uint8_t *buf, size_t off, uint32_t v)
{
    memcpy(buf + off, &v, 4);
}

static void hw_write_u16_le(uint8_t *buf, size_t off, uint16_t v)
{
    memcpy(buf + off, &v, 2);
}

static sim_vblk_hw_t *hw_alloc(sim_hw_kind_t kind, uint64_t mmio_base,
                               uint32_t mmio_size, uint32_t io_base,
                               uint32_t io_size, uint64_t capacity,
                               int read_only)
{
    for (int i = 0; i < SIM_MAX_DISKS; i++)
    {
        if (!g_hw[i].in_use)
        {
            sim_vblk_hw_t *h = &g_hw[i];
            memset(h, 0, sizeof(*h));
            pthread_mutex_init(&h->lock, NULL);
            h->in_use = 1;
            h->kind = kind;
            h->mmio_base = mmio_base;
            h->mmio_size = mmio_size;
            h->io_base = io_base;
            h->io_size = io_size;
            h->magic = 0x74726976u;
            h->virtio_dev_id = 2u;
            h->capacity = capacity;
            h->read_only = (uint8_t)(read_only ? 1 : 0);
            h->features_lo = (1u << 9) | (read_only ? (1u << 5) : 0u);
            h->features_hi = (kind == SIM_HW_MMIO_V2 || kind == SIM_HW_PCI_MODERN)
                                 ? 1u /* VIRTIO_F_VERSION_1 (bit 32) */
                                 : 0u;
            h->qsize_max = (kind == SIM_HW_PCI_LEGACY) ? 128u : 64u;
            h->qsize_sel = h->qsize_max;

            /* Pre-populate initial static read registers in mmio_regs[]. */
            if (kind == SIM_HW_MMIO_V2 || kind == SIM_HW_MMIO_V1)
            {
                hw_write_u32_le(h->mmio_regs, 0x000, h->magic);
                hw_write_u32_le(h->mmio_regs, 0x004, kind == SIM_HW_MMIO_V2 ? 2u : 1u);
                hw_write_u32_le(h->mmio_regs, 0x008, h->virtio_dev_id);
                hw_write_u32_le(h->mmio_regs, 0x00C, 0x1AF4u);
                hw_write_u32_le(h->mmio_regs, 0x010, h->features_lo);
                hw_write_u32_le(h->mmio_regs, 0x034, h->qsize_max);
                hw_write_u32_le(h->mmio_regs, 0x100, (uint32_t)h->capacity);
                hw_write_u32_le(h->mmio_regs, 0x104, (uint32_t)(h->capacity >> 32));
            }
            else if (kind == SIM_HW_PCI_MODERN)
            {
                hw_write_u16_le(h->mmio_regs, 0x0012, 1u); /* num_queues */
                hw_write_u16_le(h->mmio_regs, 0x0018, h->qsize_max);
                hw_write_u16_le(h->mmio_regs, 0x001E, 0u); /* notify_off */
                hw_write_u32_le(h->mmio_regs, 0x2000, (uint32_t)h->capacity);
                hw_write_u32_le(h->mmio_regs, 0x2004, (uint32_t)(h->capacity >> 32));
            }
            return h;
        }
    }
    return NULL;
}

static void hw_reset_all(void)
{
    for (int i = 0; i < SIM_MAX_DISKS; i++)
    {
        if (g_hw[i].in_use)
            pthread_mutex_destroy(&g_hw[i].lock);
        memset(&g_hw[i], 0, sizeof(g_hw[i]));
    }
}

static sim_vblk_hw_t *hw_find_mmio(uint64_t mmio_base)
{
    for (int i = 0; i < SIM_MAX_DISKS; i++)
        if (g_hw[i].in_use && g_hw[i].mmio_size > 0 && g_hw[i].mmio_base == mmio_base)
            return &g_hw[i];
    return NULL;
}

static sim_vblk_hw_t *hw_find_pio(uint32_t port)
{
    for (int i = 0; i < SIM_MAX_DISKS; i++)
        if (g_hw[i].in_use && g_hw[i].io_size > 0 &&
            port >= g_hw[i].io_base && port < g_hw[i].io_base + g_hw[i].io_size)
            return &g_hw[i];
    return NULL;
}

/* Execute all pending descriptor chains in the real DMA split virtqueue! */
static void hw_process_queue_locked(sim_vblk_hw_t *h)
{
    if (!h->queue_ready || h->desc_pa == 0 || h->avail_pa == 0 || h->used_pa == 0)
        return;

    vblk_virtq_desc_t *desc = (vblk_virtq_desc_t *)test_phys_to_virt((phys_addr_t)h->desc_pa);
    uint8_t *avail_base = (uint8_t *)test_phys_to_virt((phys_addr_t)h->avail_pa);
    uint8_t *used_base = (uint8_t *)test_phys_to_virt((phys_addr_t)h->used_pa);
    if (!desc || !avail_base || !used_base)
        return;

    volatile uint16_t *avail_idx = (volatile uint16_t *)(avail_base + 2u);
    volatile uint16_t *avail_ring = (volatile uint16_t *)(avail_base + 4u);
    volatile uint16_t *used_idx = (volatile uint16_t *)(used_base + 2u);
    volatile vblk_virtq_used_elem_t *used_ring =
        (volatile vblk_virtq_used_elem_t *)(used_base + 4u);

    const uint16_t mask = (uint16_t)(h->qsize_sel - 1u);

    while (h->last_avail != *avail_idx)
    {
        const uint16_t head = avail_ring[h->last_avail & mask];
        h->last_avail++;

        uint8_t status_byte = 1u; /* IOERR */
        uint32_t written = 1u;

        if (head < h->qsize_sel && (desc[head].flags & 1u /* NEXT */))
        {
            const vblk_req_hdr_t *hdr =
                (const vblk_req_hdr_t *)test_phys_to_virt((phys_addr_t)desc[head].addr);
            const uint16_t d1 = desc[head].next;

            if (hdr && d1 < h->qsize_sel)
            {
                if (hdr->type == 4u /* VIRTIO_BLK_T_FLUSH */)
                {
                    uint8_t *st = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d1].addr);
                    if (st)
                    {
                        h->flush_count++;
                        status_byte = 0u;
                        *st = status_byte;
                    }
                }
                else if ((desc[d1].flags & 1u /* NEXT */) && desc[d1].next < h->qsize_sel)
                {
                    const uint16_t d2 = desc[d1].next;
                    uint8_t *data = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d1].addr);
                    uint8_t *st = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d2].addr);
                    const uint32_t len = desc[d1].len;
                    const uint64_t byte_off = hdr->sector * 512ULL;

                    if (data && st)
                    {
                        if ((len & 511u) != 0 || byte_off > SIM_DISK_BYTES ||
                            len > SIM_DISK_BYTES - byte_off)
                        {
                            status_byte = 1u;
                        }
                        else if (hdr->type == 0u /* IN = read */)
                        {
                            if (!(desc[d1].flags & 2u /* WRITE */))
                                status_byte = 1u;
                            else
                            {
                                memcpy(data, h->storage + byte_off, len);
                                status_byte = 0u;
                                written = len + 1u;
                                h->io_count++;
                            }
                        }
                        else if (hdr->type == 1u /* OUT = write */)
                        {
                            if (h->seen_count < 8u)
                                h->seen_sectors[h->seen_count++] = hdr->sector;
                            if (h->read_only || (desc[d1].flags & 2u))
                                status_byte = 1u;
                            else
                            {
                                memcpy(h->storage + byte_off, data, len);
                                status_byte = 0u;
                                h->io_count++;
                            }
                        }
                        else
                        {
                            status_byte = 2u; /* UNSUPP */
                        }
                        *st = status_byte;
                    }
                }
            }
        }

        const uint16_t uidx = *used_idx;
        used_ring[uidx & mask].id = head;
        used_ring[uidx & mask].len = written;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *used_idx = (uint16_t)(uidx + 1u);
        h->isr |= 1u;
        if (h->irq != 0)
        {
            h->irqs_fired++;
            device_irq_dispatch(h->irq);
        }
    }
}

static void hw_bind_legacy_pfn_locked(sim_vblk_hw_t *h, uint32_t pfn)
{
    const uint64_t base = (uint64_t)pfn << 12;
    const size_t avail_off = (size_t)h->qsize_sel * sizeof(vblk_virtq_desc_t);
    const size_t used_off = (avail_off + 6u + (size_t)h->qsize_sel * 2u + 4095u) & ~(size_t)4095u;
    h->desc_pa = base;
    h->avail_pa = base + avail_off;
    h->used_pa = base + used_off;
    h->last_avail = 0;
    h->queue_ready = (pfn != 0);
}

static void hw_on_mmio_write(sim_vblk_hw_t *h, size_t off, size_t width, uint32_t val)
{
    (void)width;
    pthread_mutex_lock(&h->lock);

    if (h->kind == SIM_HW_MMIO_V2 || h->kind == SIM_HW_MMIO_V1)
    {
        switch (off)
        {
        case 0x014: /* DEVICE_FEATURES_SEL */
            h->dev_feat_sel = val;
            hw_write_u32_le(h->mmio_regs, 0x010,
                            val == 0 ? h->features_lo : h->features_hi);
            break;
        case 0x028: /* GUEST_PAGE_SIZE */
            h->guest_page_size = val;
            break;
        case 0x030: /* QUEUE_SEL */
            h->queue_sel = val;
            hw_write_u32_le(h->mmio_regs, 0x034, val == 0 ? h->qsize_max : 0u);
            break;
        case 0x038: /* QUEUE_NUM */
            h->qsize_sel = (uint16_t)val;
            break;
        case 0x03C: /* QUEUE_ALIGN */
            h->queue_align = val;
            break;
        case 0x040: /* QUEUE_PFN (v1) */
            hw_bind_legacy_pfn_locked(h, val);
            break;
        case 0x044: /* QUEUE_READY (v2) */
            h->queue_ready = val;
            h->last_avail = 0;
            break;
        case 0x050: /* QUEUE_NOTIFY */
            if (!h->defer_io && !h->complete_on_wait)
                hw_process_queue_locked(h);
            hw_write_u32_le(h->mmio_regs, 0x060, h->isr);
            break;
        case 0x064: /* INTERRUPT_ACK */
            h->isr &= ~val;
            hw_write_u32_le(h->mmio_regs, 0x060, h->isr);
            break;
        case 0x070: /* STATUS */
            if (val == 0)
            {
                if (!h->hang_reset)
                {
                    h->status = 0;
                    h->queue_ready = 0;
                    h->last_avail = 0;
                    h->isr = 0;
                    h->reset_count++;
                }
                /* If hang_reset == 1, leave status non-zero & queue_ready active! */
            }
            else
            {
                uint8_t st = (uint8_t)val;
                if (h->reject_features && (st & 8u /* FEATURES_OK */))
                    st &= (uint8_t)~8u;
                h->status = st;
            }
            hw_write_u32_le(h->mmio_regs, 0x070, h->status);
            break;
        case 0x080:
            h->desc_pa = (h->desc_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x084:
            h->desc_pa = (h->desc_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case 0x090:
            h->avail_pa = (h->avail_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x094:
            h->avail_pa = (h->avail_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case 0x0A0:
            h->used_pa = (h->used_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x0A4:
            h->used_pa = (h->used_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        default:
            break;
        }
    }
    else if (h->kind == SIM_HW_PCI_MODERN)
    {
        switch (off)
        {
        case 0x0000: /* DEV_FEAT_SEL */
            h->dev_feat_sel = val;
            hw_write_u32_le(h->mmio_regs, 0x0004,
                            val == 0 ? h->features_lo : h->features_hi);
            break;
        case 0x0014: /* STATUS */
            if (val == 0)
            {
                h->status = 0;
                h->queue_ready = 0;
                h->last_avail = 0;
                h->isr = 0;
                h->reset_count++;
            }
            else
            {
                uint8_t st = (uint8_t)val;
                if (h->reject_features && (st & 8u))
                    st &= (uint8_t)~8u;
                h->status = st;
            }
            h->mmio_regs[0x0014] = h->status;
            break;
        case 0x0016: /* Q_SELECT */
            h->queue_sel = val;
            hw_write_u16_le(h->mmio_regs, 0x0018, val == 0 ? h->qsize_max : 0u);
            break;
        case 0x0018: /* Q_SIZE */
            h->qsize_sel = (uint16_t)val;
            break;
        case 0x001C: /* Q_ENABLE */
            h->queue_ready = val;
            h->last_avail = 0;
            break;
        case 0x0020:
            h->desc_pa = (h->desc_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x0024:
            h->desc_pa = (h->desc_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case 0x0028:
            h->avail_pa = (h->avail_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x002C:
            h->avail_pa = (h->avail_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case 0x0030:
            h->used_pa = (h->used_pa & 0xFFFFFFFF00000000ULL) | val;
            break;
        case 0x0034:
            h->used_pa = (h->used_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case 0x3000: /* NOTIFY_BASE */
            if (!h->defer_io && !h->complete_on_wait)
                hw_process_queue_locked(h);
            h->mmio_regs[0x1000] = (uint8_t)h->isr;
            break;
        default:
            break;
        }
    }

    pthread_mutex_unlock(&h->lock);
}

static uint32_t hw_pio_read(sim_vblk_hw_t *h, uint32_t off)
{
    uint32_t v = 0;
    pthread_mutex_lock(&h->lock);
    switch (off)
    {
    case 0x00: v = h->features_lo; break;
    case 0x0C: v = h->queue_sel == 0 ? h->qsize_max : 0u; break;
    case 0x12: v = h->status; break;
    case 0x13: v = h->isr; h->isr = 0; break;
    case 0x14: v = (uint32_t)h->capacity; break;
    case 0x18: v = (uint32_t)(h->capacity >> 32); break;
    default: v = 0; break;
    }
    pthread_mutex_unlock(&h->lock);
    return v;
}

static void hw_pio_write(sim_vblk_hw_t *h, uint32_t off, uint32_t val)
{
    pthread_mutex_lock(&h->lock);
    switch (off)
    {
    case 0x08: /* QUEUE_PFN */
        h->qsize_sel = h->qsize_max;
        hw_bind_legacy_pfn_locked(h, val);
        break;
    case 0x0E: /* QUEUE_SEL */
        h->queue_sel = val;
        break;
    case 0x10: /* QUEUE_NOTIFY */
        if (!h->defer_io && !h->complete_on_wait)
            hw_process_queue_locked(h);
        break;
    case 0x12: /* STATUS */
        if (val == 0)
        {
            h->status = 0;
            h->queue_ready = 0;
            h->last_avail = 0;
            h->isr = 0;
            h->reset_count++;
        }
        else
        {
            h->status = (uint8_t)val;
        }
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&h->lock);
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

static drvmgr_t *g_active_mgr = NULL;
static uint64_t g_sim_now_ms = 1000;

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
    const int krc = device_io_in(dev_fd, port, width);
    if (krc < 0)
    {
        HOST_ERRNO = -krc;
        return -1;
    }
    sim_vblk_hw_t *h = hw_find_pio(port);
    if (!h)
        return 0;
    return (int)hw_pio_read(h, port - h->io_base);
}

int sdk_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    const int krc = device_io_out(dev_fd, port, value, width);
    if (krc < 0)
    {
        HOST_ERRNO = -krc;
        return -1;
    }
    sim_vblk_hw_t *h = hw_find_pio(port);
    if (h)
        hw_pio_write(h, port - h->io_base, value);
    return 0;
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

/* Deferred-completion disk: hardware finishes only when the driver waits. */
static sim_vblk_hw_t *g_wait_hw = NULL;

int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    if (g_wait_hw && g_wait_hw->complete_on_wait)
    {
        pthread_mutex_lock(&g_wait_hw->lock);
        hw_process_queue_locked(g_wait_hw);
        pthread_mutex_unlock(&g_wait_hw->lock);
    }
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
    (void)ep_fd;
    if (msg && msg->proto == DRV_IPC_PROTO &&
        (uint32_t)msg->words[0] == DRV_OP_BIND_REPORT && g_active_mgr)
    {
        const uint32_t dev_id = (uint32_t)(msg->words[0] >> 32);
        const uint32_t dev_gen = (uint32_t)msg->words[1];
        const uint32_t owner_gen = (uint32_t)(msg->words[1] >> 32);
        const int st = (int)(int64_t)msg->words[2];
        const int rc = drvmgr_handle_bind_report(g_active_mgr, dev_id, dev_gen,
                                                 owner_gen, (int)current_proc()->pid,
                                                 st, g_sim_now_ms);
        msg->words[0] = (uint64_t)(int64_t)rc;
        return 0;
    }
    HOST_ERRNO = EINVAL;
    return -1;
}

/* Stop-pipe simulation per driver instance (fd >= 1000). */
#define SIM_MAX_INST 16
static volatile int g_stop_pipe_flag[SIM_MAX_INST];

int sdk_close(int fd)
{
    if (fd == 55 || (fd >= 1000 && fd < 1000 + SIM_MAX_INST))
        return 0;
    return xlat(host_close_fd(current_proc(), fd));
}

ssize_t sdk_read(int fd, void *buf, size_t count)
{
    if (fd >= 1000 && fd < 1000 + SIM_MAX_INST && buf && count > 0)
    {
        if (__atomic_load_n(&g_stop_pipe_flag[fd - 1000], __ATOMIC_ACQUIRE))
        {
            ((char *)buf)[0] = 'S';
            return 1;
        }
        HOST_ERRNO = EAGAIN;
        return -1;
    }
    HOST_ERRNO = EBADF;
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

/*
 * Wrap MMIO accessors so real driver_sdk.c validates bounds/alignment against
 * ctx->mmio_virt (redirected onto hw->mmio_regs[]) AND drives hw_on_mmio_write.
 */
static const mupix_drv_ctx_t *prep_mmio_ctx(const mupix_drv_ctx_t *ctx,
                                            mupix_drv_ctx_t *copy,
                                            sim_vblk_hw_t **hw_out)
{
    *copy = *ctx;
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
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
    return sdk_real_mmio_read32(prep_mmio_ctx(ctx, &tmp, NULL), offset, out);
}

int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val)
{
    mupix_drv_ctx_t tmp;
    sim_vblk_hw_t *h = NULL;
    const int rc = sdk_real_mmio_write8(prep_mmio_ctx(ctx, &tmp, &h), offset, val);
    if (rc == 0 && h)
        hw_on_mmio_write(h, offset, 1u, val);
    return rc;
}

int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val)
{
    mupix_drv_ctx_t tmp;
    sim_vblk_hw_t *h = NULL;
    const int rc = sdk_real_mmio_write16(prep_mmio_ctx(ctx, &tmp, &h), offset, val);
    if (rc == 0 && h)
        hw_on_mmio_write(h, offset, 2u, val);
    return rc;
}

int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val)
{
    mupix_drv_ctx_t tmp;
    sim_vblk_hw_t *h = NULL;
    const int rc = sdk_real_mmio_write32(prep_mmio_ctx(ctx, &tmp, &h), offset, val);
    if (rc == 0 && h)
        hw_on_mmio_write(h, offset, 4u, val);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Simulated PID 1 launching real drv_virtio_blk instances via drvmgr  */
/* ------------------------------------------------------------------ */

typedef struct sim_drv_inst
{
    int             in_use;
    int             alive;
    int             pid;
    int             exit_status;
    int             stop_slot;
    process_t      *proc;
    sched_task_t   *task;
    mupix_drv_ctx_t sdk;
    vblk_dev_t      vdev;
    char            dev_name[DEVICE_NAME_MAX];
    char            exec_path[DRV_EXEC_MAX];
} sim_drv_inst_t;

typedef struct sim_system
{
    process_t      *drvmgr_proc;
    sched_task_t   *drvmgr_task;
    sim_drv_inst_t  insts[SIM_MAX_INST];
    int             next_pid;
} sim_system_t;

static void sys_init(sim_system_t *s)
{
    memset(s, 0, sizeof(*s));
    memset((void *)g_stop_pipe_flag, 0, sizeof(g_stop_pipe_flag));
    s->drvmgr_proc = make_proc(20, 0);
    s->drvmgr_task = make_task(s->drvmgr_proc);
    s->next_pid = 300;
    g_current_task = s->drvmgr_task;
}

static sim_drv_inst_t *sys_find_by_name(sim_system_t *s, const char *dev_name)
{
    for (int i = 0; i < SIM_MAX_INST; i++)
        if (s->insts[i].in_use && s->insts[i].alive &&
            strcmp(s->insts[i].dev_name, dev_name) == 0)
            return &s->insts[i];
    return NULL;
}

static sim_drv_inst_t *sys_find_by_pid(sim_system_t *s, int pid)
{
    for (int i = 0; i < SIM_MAX_INST; i++)
        if (s->insts[i].in_use && s->insts[i].pid == pid)
            return &s->insts[i];
    return NULL;
}

/* Graceful driver shutdown (what drv_virtio_blk main() runs on stop_fd). */
static void inst_graceful_exit(sim_drv_inst_t *inst)
{
    if (!inst || !inst->alive)
        return;
    sched_task_t *saved = g_current_task;
    g_current_task = inst->task;
    vblk_shutdown(&inst->vdev);
    mupix_drv_shutdown(&inst->sdk, 1);
    destroy_proc(inst->proc);
    free(inst->task);
    inst->proc = NULL;
    inst->task = NULL;
    inst->alive = 0;
    inst->exit_status = 0;
    g_current_task = saved;
}

/* Abrupt crash (SIGKILL without reset or dma_quiesce -> triggers quarantine). */
static void inst_abrupt_crash(sim_drv_inst_t *inst)
{
    if (!inst || !inst->alive)
        return;
    sched_task_t *saved = g_current_task;
    g_current_task = inst->task;
    destroy_proc(inst->proc);
    free(inst->task);
    inst->proc = NULL;
    inst->task = NULL;
    inst->alive = 0;
    inst->exit_status = 137;
    g_current_task = saved;
}

static void sys_destroy(sim_system_t *s)
{
    for (int i = 0; i < SIM_MAX_INST; i++)
    {
        if (s->insts[i].in_use && s->insts[i].alive)
            inst_graceful_exit(&s->insts[i]);
    }
    g_current_task = NULL;
    free(s->drvmgr_task);
    destroy_proc(s->drvmgr_proc);
}

static int ops_device_list(void *ctx, mupix_device_info_t *buf, uint32_t max,
                           uint64_t *seq_out)
{
    sim_system_t *s = ctx;
    g_current_task = s->drvmgr_task;
    return device_list(buf, max, seq_out);
}

static int ops_poll_event(void *ctx, uint64_t *after_seq_inout,
                          mupix_device_event_t *ev_out)
{
    sim_system_t *s = ctx;
    g_current_task = s->drvmgr_task;
    return device_poll_event(after_seq_inout, ev_out);
}

static int ops_device_claim(void *ctx, uint32_t dev_id, uint32_t expected_gen,
                            uint32_t access, uint32_t *owner_gen_out)
{
    sim_system_t *s = ctx;
    g_current_task = s->drvmgr_task;
    return device_claim(dev_id, expected_gen, access, owner_gen_out);
}

static int ops_device_release(void *ctx, int claim_fd)
{
    sim_system_t *s = ctx;
    g_current_task = s->drvmgr_task;
    return device_release(claim_fd);
}

static void ops_close_fd(void *ctx, int fd)
{
    sim_system_t *s = ctx;
    (void)host_close_fd(s->drvmgr_proc, fd);
}

static int ops_spawn_driver(void *ctx, const drv_manifest_t *drv,
                            const mupix_device_info_t *dev, int claim_fd,
                            uint32_t owner_gen, int *out_pid)
{
    sim_system_t *s = ctx;
    int slot = -1;
    for (int i = 0; i < SIM_MAX_INST; i++)
    {
        if (!s->insts[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return -EAGAIN;

    const int pid = s->next_pid++;
    process_t *child = make_proc((uint32_t)pid, 0);
    const int child_fd = host_transfer_fd(s->drvmgr_proc, claim_fd, child,
                                          OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (child_fd < 0)
    {
        destroy_proc(child);
        return child_fd;
    }

    sim_drv_inst_t *inst = &s->insts[slot];
    memset(inst, 0, sizeof(*inst));
    inst->in_use = 1;
    inst->alive = 1;
    inst->pid = pid;
    inst->stop_slot = slot;
    inst->proc = child;
    inst->task = make_task(child);
    strncpy(inst->dev_name, dev->name, sizeof(inst->dev_name) - 1);
    strncpy(inst->exec_path, drv->exec_path, sizeof(inst->exec_path) - 1);
    __atomic_store_n(&g_stop_pipe_flag[slot], 0, __ATOMIC_RELEASE);

    /* Run drv_virtio_blk's real startup sequence (mupix_drv_init + vblk_init). */
    char a1[16], a2[16], a3[16], a4[16], a5[16];
    snprintf(a1, sizeof(a1), "%d", child_fd);
    snprintf(a2, sizeof(a2), "%u", (unsigned)dev->dev_id);
    snprintf(a3, sizeof(a3), "%u", (unsigned)dev->dev_gen);
    snprintf(a4, sizeof(a4), "%u", (unsigned)owner_gen);
    snprintf(a5, sizeof(a5), "%d", 1000 + slot);
    char *argv[7] = { (char *)drv->exec_path, a1, a2, a3, a4, a5, NULL };

    sched_task_t *saved = g_current_task;
    g_current_task = inst->task;
    if (mupix_drv_init(&inst->sdk, 6, argv) == 0)
    {
        const int vrc = vblk_init(&inst->vdev, &inst->sdk);
        if (vrc < 0)
        {
            /* Exact partial-init rollback executed by drivers/virtio_blk/main.c! */
            (void)mupix_drv_report_failed(&inst->sdk, -vrc);
            mupix_drv_shutdown(&inst->sdk, 1);
            destroy_proc(inst->proc);
            free(inst->task);
            inst->proc = NULL;
            inst->task = NULL;
            inst->alive = 0;
            inst->exit_status = 1;
        }
    }
    else
    {
        destroy_proc(inst->proc);
        free(inst->task);
        inst->proc = NULL;
        inst->task = NULL;
        inst->alive = 0;
        inst->exit_status = 1;
    }
    g_current_task = saved;

    *out_pid = pid;
    return 0;
}

static int ops_stop_driver(void *ctx, int pid, int force)
{
    sim_system_t *s = ctx;
    sim_drv_inst_t *inst = sys_find_by_pid(s, pid);
    if (!inst)
        return -ESRCH;
    if (!inst->alive)
        return 0;

    if (force)
    {
        inst_abrupt_crash(inst);
    }
    else
    {
        /* Signal stop pipe; verify mupix_drv_should_stop() observes it & exits cleanly. */
        __atomic_store_n(&g_stop_pipe_flag[inst->stop_slot], 1, __ATOMIC_RELEASE);
        sched_task_t *saved = g_current_task;
        g_current_task = inst->task;
        if (mupix_drv_should_stop(&inst->sdk))
            inst_graceful_exit(inst);
        g_current_task = saved;
    }
    return 0;
}

static int ops_poll_driver_pid(void *ctx, int pid, int *out_exit_status)
{
    sim_system_t *s = ctx;
    sim_drv_inst_t *inst = sys_find_by_pid(s, pid);
    if (!inst)
        return SVC_DRV_STATE_UNKNOWN;
    if (inst->alive)
        return SVC_DRV_STATE_RUNNING;
    if (out_exit_status)
        *out_exit_status = inst->exit_status;
    inst->in_use = 0;
    return SVC_DRV_STATE_EXITED;
}

static const drvmgr_ops_t g_sys_ops = {
    .device_list     = ops_device_list,
    .poll_event      = ops_poll_event,
    .device_claim    = ops_device_claim,
    .device_release  = ops_device_release,
    .close_fd        = ops_close_fd,
    .spawn_driver    = ops_spawn_driver,
    .stop_driver     = ops_stop_driver,
    .poll_driver_pid = ops_poll_driver_pid,
    .log             = NULL,
};

static char *read_file_text(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = calloc(1, (size_t)sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

static void report_all_ready(sim_system_t *s)
{
    sched_task_t *saved = g_current_task;
    for (int i = 0; i < SIM_MAX_INST; i++)
    {
        if (s->insts[i].in_use && s->insts[i].alive && s->insts[i].vdev.initialized)
        {
            g_current_task = s->insts[i].task;
            (void)mupix_drv_report_ready(&s->insts[i].sdk);
        }
    }
    g_current_task = saved;
}

static void load_full_manifests(drvmgr_t *mgr)
{
    size_t len = 0;
    char *base = read_file_text("profiles/drivers.conf", &len);
    TEST_ASSERT(base != NULL, "read profiles/drivers.conf");
    if (base)
    {
        (void)drvmgr_parse_manifests(mgr, base, len);
        free(base);
    }

    char *vblk = read_file_text("drivers/virtio_blk/manifest.conf", &len);
    TEST_ASSERT(vblk != NULL, "read drivers/virtio_blk/manifest.conf");
    if (vblk)
    {
        TEST_ASSERT_EQ(drvmgr_parse_manifests(mgr, vblk, len), 3,
                       "merged 3 active VirtIO Block manifests");
        free(vblk);
    }
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t disk_tag, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)((disk_tag * 37u) ^ (seed * 13u) ^ (uint32_t)(i * 7u + 3u));
}

/* ------------------------------------------------------------------ */
/* Parallel pthread dual-disk stress worker                            */
/* ------------------------------------------------------------------ */

typedef struct stress_arg
{
    sim_drv_inst_t *inst;
    uint8_t         disk_tag;
    int             errors;
} stress_arg_t;

static void *dual_disk_worker(void *arg)
{
    stress_arg_t *sa = arg;
    uint8_t wr[4 * 512];
    uint8_t rd[4 * 512];

    g_current_task = sa->inst->task;

    for (uint32_t round = 0; round < 64u; round++)
    {
        const uint64_t lba = (uint64_t)((round * 3u) % (SIM_DISK_SECTORS - 4u));
        const uint32_t cnt = (round & 1u) ? 4u : 2u;

        fill_pattern(wr, cnt * 512u, sa->disk_tag, round);
        if (vblk_write(&sa->inst->vdev, lba, cnt, wr) != 0)
        {
            sa->errors++;
            break;
        }

        memset(rd, 0, sizeof(rd));
        if (vblk_read(&sa->inst->vdev, lba, cnt, rd) != 0)
        {
            sa->errors++;
            break;
        }
        if (memcmp(wr, rd, cnt * 512u) != 0)
        {
            sa->errors++;
            break;
        }
    }

    g_current_task = NULL;
    return NULL;
}

static void unregister_all_devices(void)
{
    mupix_device_info_t snap[DEVICE_MAX];
    const int n = device_list(snap, DEVICE_MAX, NULL);
    for (int i = 0; i < n; i++)
        (void)device_unregister(snap[i].dev_id, snap[i].dev_gen);
}

/* ------------------------------------------------------------------ */
/* Test 1 & 2 & 3: All 4 transports, parallel dual-disk, unbind/rebind */
/* ------------------------------------------------------------------ */

static void test_multi_transport_and_dual_disk(void)
{
    TEST_BEGIN("Auto-match & run MMIO v2/v1 + PCI Legacy/Modern, dual-disk parallel I/O, unbind/rebind");

    pmm_reset();
    hw_reset_all();
    object_init();
    device_init();
    unregister_all_devices();

    sim_system_t sys;
    sys_init(&sys);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, &g_sys_ops, &sys);
    g_active_mgr = &mgr;
    load_full_manifests(&mgr);

    /* Boot disk vda owned by kernel (simulating arch boot disk). */
    uint32_t vda_id = 0, vda_gen = 0;
    device_desc_t d_vda = {
        .name = "vda", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x10001000ULL, .mmio_base = 0x10001000u, .mmio_size = 0x1000u,
    };
    TEST_ASSERT_EQ(device_register_ex(&d_vda, &vda_id, &vda_gen), 0, "register vda");
    TEST_ASSERT_EQ(device_kernel_claim(vda_id, vda_gen, NULL), 0, "kernel claims vda");

    /* 4 unbound secondary VirtIO Block disks covering every transport! */
    sim_vblk_hw_t *hw_vdb = hw_alloc(SIM_HW_MMIO_V2, 0x10002000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_vdc = hw_alloc(SIM_HW_MMIO_V1, 0x10003000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_pci_leg = hw_alloc(SIM_HW_PCI_LEGACY, 0, 0, 0xC000u, 0x40u, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_pci_mod = hw_alloc(SIM_HW_PCI_MODERN, 0xFE000000ULL, 0x4000u, 0, 0, SIM_DISK_SECTORS, 0);
    TEST_ASSERT(hw_vdb && hw_vdc && hw_pci_leg && hw_pci_mod, "allocated 4 simulated disks");

    /* MMIO v2, PCI legacy and PCI modern get IRQs; MMIO v1 stays IRQ-less to
     * prove the bounded polling fallback.  PCI modern completes only when the
     * driver waits, proving no wakeup is lost between check and wait. */
    hw_vdb->irq = 32u;
    hw_pci_leg->irq = 33u;
    hw_pci_mod->irq = 35u;
    hw_pci_mod->complete_on_wait = 1;

    uint32_t vdb_id = 0, vdb_gen = 0, vdc_id = 0, vdc_gen = 0;
    device_desc_t d_vdb = {
        .name = "vdb", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x10002000ULL, .mmio_base = 0x10002000u, .mmio_size = 0x1000u,
        .irq = 32u,
    };
    device_desc_t d_vdc = {
        .name = "vdc", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x10003000ULL, .mmio_base = 0x10003000u, .mmio_size = 0x1000u,
    };
    device_desc_t d_pci_leg = {
        .name = "pci-00.04.0", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u, .device_id = 0x1001u, .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 4, 0), .io_base = 0xC000u, .io_size = 0x40u,
        .irq = 33u,
    };
    device_desc_t d_pci_mod = {
        .name = "pci-00.05.0", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u, .device_id = 0x1042u, .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 5, 0), .mmio_base = 0xFE000000u, .mmio_size = 0x4000u,
        .irq = 35u,
    };

    TEST_ASSERT_EQ(device_register_ex(&d_vdb, &vdb_id, &vdb_gen), 0, "register vdb (MMIO v2)");
    TEST_ASSERT_EQ(device_register_ex(&d_vdc, &vdc_id, &vdc_gen), 0, "register vdc (MMIO v1)");
    TEST_ASSERT_EQ(device_register(&d_pci_leg), 0, "register pci-00.04.0 (PCI legacy PIO)");
    TEST_ASSERT_EQ(device_register(&d_pci_mod), 0, "register pci-00.05.0 (PCI modern MMIO)");

    /* drvmgr discovers & binds all 4 without touching kernel boot code! */
    drvmgr_step(&mgr, g_sim_now_ms);
    report_all_ready(&sys);

    uint32_t tracked = 0, bound = 0;
    drvmgr_counts(&mgr, &tracked, &bound);
    TEST_ASSERT_EQ(tracked, 5u, "drvmgr tracks 5 disks (1 kernel + 4 modular)");
    TEST_ASSERT_EQ(bound, 4u, "all 4 secondary VirtIO Block disks bound automatically");

    sim_drv_inst_t *i_vdb = sys_find_by_name(&sys, "vdb");
    sim_drv_inst_t *i_vdc = sys_find_by_name(&sys, "vdc");
    sim_drv_inst_t *i_pleg = sys_find_by_name(&sys, "pci-00.04.0");
    sim_drv_inst_t *i_pmod = sys_find_by_name(&sys, "pci-00.05.0");
    TEST_ASSERT(i_vdb && i_vdc && i_pleg && i_pmod, "4 separate driver instances alive");
    TEST_ASSERT(i_vdb->pid != i_vdc->pid && i_vdb->pid != i_pleg->pid &&
                i_pleg->pid != i_pmod->pid, "all 4 instances have distinct PIDs");

    TEST_ASSERT_EQ(i_vdb->vdev.transport, VBLK_TRANSPORT_MMIO, "vdb uses MMIO");
    TEST_ASSERT_EQ(i_vdb->vdev.mmio_version, 2u, "vdb is MMIO v2");
    TEST_ASSERT_EQ(i_vdc->vdev.transport, VBLK_TRANSPORT_MMIO, "vdc uses MMIO");
    TEST_ASSERT_EQ(i_vdc->vdev.mmio_version, 1u, "vdc is MMIO v1");
    TEST_ASSERT_EQ(i_pleg->vdev.transport, VBLK_TRANSPORT_PCI_LEGACY, "pci-00.04.0 uses PCI PIO");
    TEST_ASSERT_EQ(i_pleg->vdev.qsize, 128u, "PCI legacy respects hardware qsize=128");
    TEST_ASSERT_EQ(i_pmod->vdev.transport, VBLK_TRANSPORT_PCI_MODERN, "pci-00.05.0 uses PCI modern MMIO");

    /* Verify bounce + zero-copy DMA + flush + bounds on all 4 transports. */
    sim_drv_inst_t *all[4] = { i_vdb, i_vdc, i_pleg, i_pmod };
    g_wait_hw = hw_pci_mod;
    for (int k = 0; k < 4; k++)
    {
        uint8_t wr[1024], rd[1024];
        fill_pattern(wr, sizeof(wr), (uint8_t)(k + 1), 42u);
        g_current_task = all[k]->task;

        TEST_ASSERT_EQ(vblk_write(&all[k]->vdev, 4, 2, wr), 0, "bounce write 2 sectors");
        memset(rd, 0, sizeof(rd));
        TEST_ASSERT_EQ(vblk_read(&all[k]->vdev, 4, 2, rd), 0, "bounce read 2 sectors");
        TEST_ASSERT(memcmp(wr, rd, sizeof(wr)) == 0, "bounce data matches byte-for-byte");

        /* Zero-copy DMA path using client physical DMA address. */
        mupix_drv_dma_buf_t zbuf = { .fd = -1, .virt = NULL, .phys = 0, .size = 0 };
        TEST_ASSERT_EQ(mupix_drv_dma_alloc(&all[k]->sdk, 4096, &zbuf), 0, "alloc zero-copy DMA");
        fill_pattern((uint8_t *)zbuf.virt, 1024, (uint8_t)(k + 0x50), 99u);
        TEST_ASSERT_EQ(vblk_write_phys(&all[k]->vdev, 10, 2, zbuf.phys), 0, "zero-copy write");
        memset(zbuf.virt, 0, 1024);
        TEST_ASSERT_EQ(vblk_read_phys(&all[k]->vdev, 10, 2, zbuf.phys), 0, "zero-copy read");
        uint8_t exp[1024];
        fill_pattern(exp, sizeof(exp), (uint8_t)(k + 0x50), 99u);
        TEST_ASSERT(memcmp(zbuf.virt, exp, sizeof(exp)) == 0, "zero-copy data matches");
        TEST_ASSERT_EQ(mupix_drv_dma_free(&all[k]->sdk, &zbuf), 0, "free zero-copy DMA");

        TEST_ASSERT_EQ(vblk_flush(&all[k]->vdev), 0, "vblk_flush succeeds");
        TEST_ASSERT_EQ(vblk_read(&all[k]->vdev, SIM_DISK_SECTORS, 1, rd), -ERANGE,
                       "OOB LBA rejected with -ERANGE");
    }
    g_wait_hw = NULL;
    TEST_ASSERT_EQ(hw_vdb->flush_count, 1u, "MMIO v2 executed VIRTIO_BLK_T_FLUSH");
    TEST_ASSERT_EQ(hw_pci_leg->flush_count, 1u, "PCI legacy executed VIRTIO_BLK_T_FLUSH");
    TEST_ASSERT_EQ(hw_pci_mod->flush_count, 1u, "PCI modern executed VIRTIO_BLK_T_FLUSH");

    /* IRQ coverage: three transports use IRQs, MMIO v1 falls back to polling,
     * and the deferred PCI modern disk proves the wait consumes the IRQ. */
    TEST_ASSERT_EQ(i_vdb->vdev.use_irq, 1, "vdb uses IRQ-assisted waits");
    TEST_ASSERT_EQ(i_pleg->vdev.use_irq, 1, "PCI legacy uses IRQ waits");
    TEST_ASSERT_EQ(i_vdc->vdev.use_irq, 0, "vdc without IRQ polls");
    TEST_ASSERT(hw_vdb->irqs_fired > 0, "MMIO v2 hardware raised interrupts");
    TEST_ASSERT(hw_pci_leg->irqs_fired > 0, "PCI legacy hardware raised IRQs");
    TEST_ASSERT(i_pmod->vdev.irq_events > 0,
                "PCI modern wait consumed a deferred IRQ (no lost wakeup)");

    /* Concurrent multi-threaded dual-disk stress (vdb + pci-00.04.0 in parallel!). */
    stress_arg_t a_vdb = { .inst = i_vdb, .disk_tag = 0xA1, .errors = 0 };
    stress_arg_t a_pci = { .inst = i_pleg, .disk_tag = 0x5C, .errors = 0 };
    pthread_t t1, t2;
    pthread_create(&t1, NULL, dual_disk_worker, &a_vdb);
    pthread_create(&t2, NULL, dual_disk_worker, &a_pci);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    TEST_ASSERT_EQ(a_vdb.errors, 0, "concurrent pthread stress on vdb (MMIO v2) zero errors");
    TEST_ASSERT_EQ(a_pci.errors, 0, "concurrent pthread stress on pci-00.04.0 (PCI PIO) zero errors");

    /* Persist a sentinel sector on vdb before unbinding it cleanly. */
    uint8_t sentinel[512];
    fill_pattern(sentinel, sizeof(sentinel), 0xEE, 777u);
    g_current_task = i_vdb->task;
    TEST_ASSERT_EQ(vblk_write(&i_vdb->vdev, 63, 1, sentinel), 0, "write persistence sentinel to vdb");

    const int old_vdb_pid = i_vdb->pid;
    const uint32_t old_vdb_ogen = i_vdb->sdk.owner_gen;
    const uint32_t resets_before = hw_vdb->reset_count;
    const int pmm_before_unbind = pmm_live_count();

    /* Graceful unbind of vdb -> hardware reset + dma_quiesce -> PMM frames returned! */
    g_current_task = sys.drvmgr_task;
    TEST_ASSERT_EQ(drvmgr_cmd_unbind(&mgr, vdb_id, g_sim_now_ms), 0, "unbind vdb succeeds");
    g_sim_now_ms += 10;
    drvmgr_step(&mgr, g_sim_now_ms);

    TEST_ASSERT(hw_vdb->reset_count > resets_before, "vdb hardware reset before DMA free");
    TEST_ASSERT(pmm_live_count() < pmm_before_unbind, "vdb DMA frames cleanly returned to PMM");
    TEST_ASSERT(sys_find_by_name(&sys, "vdb") == NULL, "old vdb driver exited");

    /* Verify vdb is UNBOUND (NOT quarantined!) in real kernel Device Manager. */
    mupix_device_info_t snap[DEVICE_MAX];
    int nsnap = device_list(snap, DEVICE_MAX, NULL);
    int found_vdb = 0;
    for (int i = 0; i < nsnap; i++)
    {
        if (snap[i].dev_id == vdb_id)
        {
            found_vdb = 1;
            TEST_ASSERT_EQ(snap[i].state, DEVICE_STATE_UNBOUND,
                           "gracefully unbound vdb is UNBOUND (not QUARANTINED)");
        }
    }
    TEST_ASSERT(found_vdb == 1, "vdb still present in registry");

    /* While vdb is stopped, sibling disks (vdc & pci-00.04.0) MUST continue working! */
    uint8_t sib_wr[512], sib_rd[512];
    fill_pattern(sib_wr, sizeof(sib_wr), 0x33, 555u);
    g_current_task = i_vdc->task;
    TEST_ASSERT_EQ(vblk_write(&i_vdc->vdev, 20, 1, sib_wr), 0, "vdc write works while vdb stopped");
    memset(sib_rd, 0, sizeof(sib_rd));
    TEST_ASSERT_EQ(vblk_read(&i_vdc->vdev, 20, 1, sib_rd), 0, "vdc read works while vdb stopped");
    TEST_ASSERT(memcmp(sib_wr, sib_rd, sizeof(sib_wr)) == 0, "vdc data intact");

    g_current_task = i_pleg->task;
    TEST_ASSERT_EQ(vblk_write(&i_pleg->vdev, 21, 1, sib_wr), 0, "pci-00.04.0 works while vdb stopped");

    /* Rebind vdb -> fresh PID & owner_gen -> verify persisted sentinel sector! */
    g_current_task = sys.drvmgr_task;
    g_sim_now_ms += 10;
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr, vdb_id, g_sim_now_ms), 0, "rebind vdb succeeds");
    report_all_ready(&sys);

    sim_drv_inst_t *i_vdb2 = sys_find_by_name(&sys, "vdb");
    TEST_ASSERT(i_vdb2 != NULL, "rebound vdb instance running");
    TEST_ASSERT(i_vdb2->pid != old_vdb_pid, "rebound vdb got fresh PID");
    TEST_ASSERT(i_vdb2->sdk.owner_gen != old_vdb_ogen, "rebound vdb got fresh owner_gen");

    uint8_t check_buf[512];
    memset(check_buf, 0, sizeof(check_buf));
    g_current_task = i_vdb2->task;
    TEST_ASSERT_EQ(vblk_read(&i_vdb2->vdev, 63, 1, check_buf), 0, "read sentinel after rebind");
    TEST_ASSERT(memcmp(check_buf, sentinel, sizeof(sentinel)) == 0,
                "persisted data on vdb survived unbind + rebind");

    /* Clean teardown of all 4 drivers -> ZERO PMM pages leaked! */
    sys_destroy(&sys);
    g_active_mgr = NULL;
    unregister_all_devices();
    TEST_ASSERT_EQ(pmm_live_count(), 0, "ZERO leaked PMM pages after clean teardown of all 4 disks");
}

/* ------------------------------------------------------------------ */
/* Test 4: Read-only disk & partial-init rollback (zero leaks)         */
/* ------------------------------------------------------------------ */

static void test_readonly_and_partial_init_rollback(void)
{
    TEST_BEGIN("Read-only enforcement & partial-init rollback (bad magic / features / zero capacity)");

    pmm_reset();
    hw_reset_all();
    object_init();
    device_init();
    unregister_all_devices();

    sim_system_t sys;
    sys_init(&sys);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, &g_sys_ops, &sys);
    g_active_mgr = &mgr;
    load_full_manifests(&mgr);

    /* 1. Read-only VirtIO-MMIO v2 disk. */
    sim_vblk_hw_t *hw_ro = hw_alloc(SIM_HW_MMIO_V2, 0x20001000ULL, 0x1000u, 0, 0, 16u, 1);
    fill_pattern(hw_ro->storage, 512, 0x77, 1u);

    /* 2. Faulty disk: bad magic. */
    sim_vblk_hw_t *hw_bad_magic = hw_alloc(SIM_HW_MMIO_V2, 0x20002000ULL, 0x1000u, 0, 0, 16u, 0);
    hw_write_u32_le(hw_bad_magic->mmio_regs, 0x000, 0xBAD00000u);

    /* 3. Faulty disk: rejects FEATURES_OK. */
    sim_vblk_hw_t *hw_bad_feat = hw_alloc(SIM_HW_MMIO_V2, 0x20003000ULL, 0x1000u, 0, 0, 16u, 0);
    hw_bad_feat->reject_features = 1;

    /* 4. Faulty disk: zero capacity (fails AFTER DMA rings were allocated!). */
    sim_vblk_hw_t *hw_zero_cap = hw_alloc(SIM_HW_MMIO_V2, 0x20004000ULL, 0x1000u, 0, 0, 0u, 0);
    TEST_ASSERT(hw_ro && hw_bad_magic && hw_bad_feat && hw_zero_cap, "allocated RO & 3 faulty disks");

    device_desc_t descs[4] = {
        { .name = "vda_ro", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
          .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
          .bus_addr = 0x20001000ULL, .mmio_base = 0x20001000u, .mmio_size = 0x1000u },
        { .name = "vdb_magic", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
          .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
          .bus_addr = 0x20002000ULL, .mmio_base = 0x20002000u, .mmio_size = 0x1000u },
        { .name = "vdc_feat", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
          .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
          .bus_addr = 0x20003000ULL, .mmio_base = 0x20003000u, .mmio_size = 0x1000u },
        { .name = "vdd_zcap", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
          .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
          .bus_addr = 0x20004000ULL, .mmio_base = 0x20004000u, .mmio_size = 0x1000u },
    };
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_EQ(device_register(&descs[i]), 0, "register test disk");

    drvmgr_step(&mgr, g_sim_now_ms);
    report_all_ready(&sys);
    g_sim_now_ms += 10;
    drvmgr_step(&mgr, g_sim_now_ms);

    uint32_t tracked = 0, bound = 0;
    drvmgr_counts(&mgr, &tracked, &bound);
    TEST_ASSERT_EQ(tracked, 4u, "4 devices tracked");
    TEST_ASSERT_EQ(bound, 1u, "only healthy RO disk reached BOUND");

    /* Verify RO disk reads succeed and writes return -EROFS. */
    sim_drv_inst_t *i_ro = sys_find_by_name(&sys, "vda_ro");
    TEST_ASSERT(i_ro != NULL && i_ro->vdev.read_only == 1, "vda_ro detected read-only");
    uint8_t rd[512], exp[512];
    fill_pattern(exp, sizeof(exp), 0x77, 1u);
    g_current_task = i_ro->task;
    TEST_ASSERT_EQ(vblk_read(&i_ro->vdev, 0, 1, rd), 0, "RO disk read succeeds");
    TEST_ASSERT(memcmp(rd, exp, sizeof(rd)) == 0, "RO disk read data matches");
    TEST_ASSERT_EQ(vblk_write(&i_ro->vdev, 0, 1, rd), -EROFS, "RO disk write refused (-EROFS)");
    TEST_ASSERT_EQ(vblk_write_phys(&i_ro->vdev, 0, 1, i_ro->vdev.bounce_dma.phys), -EROFS,
                   "RO disk zero-copy write refused (-EROFS)");

    /* Verify zero-cap partial-init failure reset hardware, quiesced DMA & stayed UNBOUND! */
    TEST_ASSERT(hw_zero_cap->reset_count >= 2u,
                "zero-cap disk reset during init AND again during rollback");

    mupix_device_info_t snap[DEVICE_MAX];
    g_current_task = sys.drvmgr_task;
    const int n = device_list(snap, DEVICE_MAX, NULL);
    for (int i = 0; i < n; i++)
    {
        if (strcmp(snap[i].name, "vdd_zcap") == 0)
            TEST_ASSERT_EQ(snap[i].state, DEVICE_STATE_UNBOUND,
                           "partial-init DMA rollback avoided quarantine");
    }

    sys_destroy(&sys);
    g_active_mgr = NULL;
    unregister_all_devices();
    TEST_ASSERT_EQ(pmm_live_count(), 0,
                   "ZERO leaked PMM pages after RO teardown and 3 partial-init rollbacks");
}

/* ------------------------------------------------------------------ */
/* Test 5: Abrupt crash quarantine isolation between dual disks        */
/* ------------------------------------------------------------------ */

static void test_crash_quarantine_isolation(void)
{
    TEST_BEGIN("Abrupt driver crash quarantines only crashed disk; sibling disk unaffected");

    pmm_reset();
    hw_reset_all();
    object_init();
    device_init();
    unregister_all_devices();

    sim_system_t sys;
    sys_init(&sys);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, &g_sys_ops, &sys);
    g_active_mgr = &mgr;
    load_full_manifests(&mgr);

    sim_vblk_hw_t *hw_a = hw_alloc(SIM_HW_MMIO_V2, 0x30001000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_b = hw_alloc(SIM_HW_MMIO_V2, 0x30002000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    TEST_ASSERT(hw_a && hw_b, "allocated dual disks for crash isolation");

    uint32_t id_a = 0, gen_a = 0, id_b = 0, gen_b = 0;
    device_desc_t da = {
        .name = "vda_live", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x30001000ULL, .mmio_base = 0x30001000u, .mmio_size = 0x1000u,
    };
    device_desc_t db = {
        .name = "vdb_crash", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x30002000ULL, .mmio_base = 0x30002000u, .mmio_size = 0x1000u,
    };
    TEST_ASSERT_EQ(device_register_ex(&da, &id_a, &gen_a), 0, "register vda_live");
    TEST_ASSERT_EQ(device_register_ex(&db, &id_b, &gen_b), 0, "register vdb_crash");

    drvmgr_step(&mgr, g_sim_now_ms);
    report_all_ready(&sys);

    sim_drv_inst_t *ia = sys_find_by_name(&sys, "vda_live");
    sim_drv_inst_t *ib = sys_find_by_name(&sys, "vdb_crash");
    TEST_ASSERT(ia && ib, "both disks bound");

    /* Crash vdb_crash abruptly (no reset, no dma_quiesce -> IOMMU-less quarantine!). */
    const int pmm_before = pmm_live_count();
    inst_abrupt_crash(ib);

    /* Kernel must quarantine vdb_crash and keep its unquiesced DMA pages pinned! */
    g_current_task = sys.drvmgr_task;
    mupix_device_info_t snap[DEVICE_MAX];
    const int n = device_list(snap, DEVICE_MAX, NULL);
    int b_quarantined = 0, a_claimed = 0;
    for (int i = 0; i < n; i++)
    {
        if (snap[i].dev_id == id_b && snap[i].state == DEVICE_STATE_QUARANTINED)
            b_quarantined = 1;
        if (snap[i].dev_id == id_a && snap[i].state == DEVICE_STATE_CLAIMED)
            a_claimed = 1;
    }
    TEST_ASSERT(b_quarantined == 1, "crashed DMA disk entered DEVICE_STATE_QUARANTINED");
    TEST_ASSERT(a_claimed == 1, "healthy sibling disk stayed DEVICE_STATE_CLAIMED");
    TEST_ASSERT_EQ(pmm_live_count(), pmm_before,
                   "unquiesced DMA frames kept quarantined out of PMM free list");
    TEST_ASSERT_EQ(device_claim(id_b, gen_b, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL),
                   -ENODEV, "quarantined disk refuses new claims with -ENODEV");

    /* Healthy sibling vda_live continues full read/write I/O undisturbed! */
    uint8_t wr[512], rd[512];
    fill_pattern(wr, sizeof(wr), 0x99, 123u);
    g_current_task = ia->task;
    TEST_ASSERT_EQ(vblk_write(&ia->vdev, 7, 1, wr), 0, "sibling vda_live write succeeds after crash");
    memset(rd, 0, sizeof(rd));
    TEST_ASSERT_EQ(vblk_read(&ia->vdev, 7, 1, rd), 0, "sibling vda_live read succeeds after crash");
    TEST_ASSERT(memcmp(wr, rd, sizeof(wr)) == 0, "sibling vda_live data intact");

    /* Cleanly shut down vda_live -> its DMA pages ARE freed, while vdb_crash's stay quarantined! */
    const int pmm_live_a = (int)((ia->vdev.ring_dma.size + ia->vdev.req_dma.size +
                                  ia->vdev.bounce_dma.size) / 4096u);
    sys_destroy(&sys);
    g_active_mgr = NULL;
    unregister_all_devices();
    TEST_ASSERT_EQ(pmm_live_count(), pmm_before - pmm_live_a,
                   "cleanly stopped sibling returned its DMA frames; crashed disk stayed quarantined");
}

/* ------------------------------------------------------------------ */
/* Test 6: Failed reset DMA quarantine & timeout descriptor isolation  */
/* ------------------------------------------------------------------ */

static void test_failed_reset_quarantine_and_timeout_isolation(void)
{
    TEST_BEGIN("Failed reset keeps DMA quarantined (never freed early) & I/O timeout never mixes sectors 51->52");

    pmm_reset();
    hw_reset_all();
    object_init();
    device_init();
    unregister_all_devices();

    sim_system_t sys;
    sys_init(&sys);

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, &g_sys_ops, &sys);
    g_active_mgr = &mgr;
    load_full_manifests(&mgr);

    /* --- 6a: Reset failure on shutdown MUST quarantine device + ALL 12 DMA pages --- */
    sim_vblk_hw_t *hw_hung = hw_alloc(SIM_HW_MMIO_V2, 0x31001000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_tmo_ok = hw_alloc(SIM_HW_MMIO_V2, 0x31002000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    sim_vblk_hw_t *hw_tmo_hung = hw_alloc(SIM_HW_MMIO_V2, 0x31003000ULL, 0x1000u, 0, 0, SIM_DISK_SECTORS, 0);
    TEST_ASSERT(hw_hung && hw_tmo_ok && hw_tmo_hung, "allocated 3 regression disks");

    uint32_t id_h = 0, gen_h = 0, id_tok = 0, gen_tok = 0, id_th = 0, gen_th = 0;
    device_desc_t dh = {
        .name = "vda_hung", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x31001000ULL, .mmio_base = 0x31001000u, .mmio_size = 0x1000u,
    };
    device_desc_t dtok = {
        .name = "vdb_tmo_ok", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x31002000ULL, .mmio_base = 0x31002000u, .mmio_size = 0x1000u,
    };
    device_desc_t dth = {
        .name = "vdc_tmo_hung", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x31003000ULL, .mmio_base = 0x31003000u, .mmio_size = 0x1000u,
    };
    TEST_ASSERT_EQ(device_register_ex(&dh, &id_h, &gen_h), 0, "register vda_hung");
    TEST_ASSERT_EQ(device_register_ex(&dtok, &id_tok, &gen_tok), 0, "register vdb_tmo_ok");
    TEST_ASSERT_EQ(device_register_ex(&dth, &id_th, &gen_th), 0, "register vdc_tmo_hung");

    drvmgr_step(&mgr, g_sim_now_ms);
    report_all_ready(&sys);

    sim_drv_inst_t *ih = sys_find_by_name(&sys, "vda_hung");
    sim_drv_inst_t *itok = sys_find_by_name(&sys, "vdb_tmo_ok");
    sim_drv_inst_t *ith = sys_find_by_name(&sys, "vdc_tmo_hung");
    TEST_ASSERT(ih && itok && ith, "all 3 regression disks bound");

    const int pages_per_disk = (int)((ih->vdev.ring_dma.size + ih->vdev.req_dma.size +
                                      ih->vdev.bounce_dma.size) / 4096u);
    TEST_ASSERT_EQ(pages_per_disk, 12, "each VirtIO-MMIO v2 disk allocates 12 DMA pages");
    TEST_ASSERT_EQ(pmm_live_count(), 36, "36 PMM pages live across 3 disks");

    /* Wedge reset on vda_hung while queue_ready == 1, then run clean shutdown path! */
    hw_hung->hang_reset = 1;
    g_current_task = ih->task;
    vblk_shutdown(&ih->vdev);
    mupix_drv_shutdown(&ih->sdk, ih->vdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(ih->vdev.dma_quiesced_ok, 0,
                   "failed hardware reset sets dma_quiesced_ok == 0");
    TEST_ASSERT_EQ(hw_hung->queue_ready, 1u,
                   "wedged hardware queue stayed active during failed reset");
    TEST_ASSERT_EQ(pmm_live_count(), 36,
                   "ZERO of vda_hung's 12 DMA pages freed when reset failed");

    g_current_task = sys.drvmgr_task;
    mupix_device_info_t snap[DEVICE_MAX];
    int n = device_list(snap, DEVICE_MAX, NULL);
    int hung_q = 0;
    for (int i = 0; i < n; i++)
        if (snap[i].dev_id == id_h && snap[i].state == DEVICE_STATE_QUARANTINED)
            hung_q = 1;
    TEST_ASSERT_EQ(hung_q, 1, "vda_hung entered DEVICE_STATE_QUARANTINED on failed reset");
    TEST_ASSERT_EQ(device_claim(id_h, gen_h, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL),
                   -ENODEV, "quarantined vda_hung refuses re-claim with -ENODEV");
    destroy_proc(ih->proc);
    free(ih->task);
    ih->proc = NULL; ih->task = NULL; ih->alive = 0;

    /* --- 6b: Delayed I/O timeout (reset works) -> NEVER mixes sector 51 -> 52! --- */
    uint8_t sec51[512], sec52[512];
    memset(sec51, 0x51, sizeof(sec51));
    memset(sec52, 0x52, sizeof(sec52));

    hw_tmo_ok->defer_io = 1;
    const uint32_t resets_before = hw_tmo_ok->reset_count;
    g_current_task = itok->task;
    TEST_ASSERT_EQ(vblk_write(&itok->vdev, 51u, 1u, sec51), -ETIMEDOUT,
                   "delayed sector 51 write times out with -ETIMEDOUT");
    TEST_ASSERT_EQ(itok->vdev.faulted, 1, "timeout marks vdev.faulted = 1");
    TEST_ASSERT_EQ(itok->vdev.initialized, 0, "timeout clears vdev.initialized = 0");
    TEST_ASSERT_EQ(hw_tmo_ok->reset_count, resets_before + 1u,
                   "timeout immediately reset hardware to abort in-flight request");
    TEST_ASSERT_EQ(hw_tmo_ok->queue_ready, 0u,
                   "hardware queue halted immediately after timeout reset");

    /* Subsequent write to sector 52 MUST be rejected without overwriting hdr/desc! */
    TEST_ASSERT_EQ(vblk_write(&itok->vdev, 52u, 1u, sec52), -ENODEV,
                   "post-timeout sector 52 write rejected cleanly with -ENODEV");
    TEST_ASSERT_EQ(itok->vdev.hdr->sector, 51ULL,
                   "in-flight request header sector 51 was NEVER overwritten with 52");
    TEST_ASSERT_EQ(hw_tmo_ok->seen_count, 0u,
                   "reset halted device before any stale descriptor ran");

    /* Because reset succeeded, shutting down vdb_tmo_ok DOES return its 12 DMA pages! */
    vblk_shutdown(&itok->vdev);
    mupix_drv_shutdown(&itok->sdk, itok->vdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(itok->vdev.dma_quiesced_ok, 1,
                   "successful timeout reset allows clean DMA quiesce");
    TEST_ASSERT_EQ(pmm_live_count(), 24,
                   "vdb_tmo_ok returned all 12 DMA pages after verified reset");
    destroy_proc(itok->proc);
    free(itok->task);
    itok->proc = NULL; itok->task = NULL; itok->alive = 0;

    /* --- 6c: Delayed I/O timeout + wedged reset -> never mixes 51->52 AND quarantines --- */
    hw_tmo_hung->defer_io = 1;
    hw_tmo_hung->hang_reset = 1;
    g_current_task = ith->task;
    TEST_ASSERT_EQ(vblk_write(&ith->vdev, 51u, 1u, sec51), -ETIMEDOUT,
                   "delayed+hung sector 51 write returns -ETIMEDOUT");
    TEST_ASSERT_EQ(vblk_write(&ith->vdev, 52u, 1u, sec52), -ENODEV,
                   "sector 52 rejected on faulted wedged disk");
    TEST_ASSERT_EQ(ith->vdev.hdr->sector, 51ULL,
                   "wedged disk header STILL holds sector 51 (never corrupted to 52)");

    /* Now simulate delayed hardware waking up late and draining the queue! */
    pthread_mutex_lock(&hw_tmo_hung->lock);
    hw_process_queue_locked(hw_tmo_hung);
    pthread_mutex_unlock(&hw_tmo_hung->lock);
    TEST_ASSERT_EQ(hw_tmo_hung->seen_count, 1u,
                   "delayed hardware processed only 1 request (never duplicated)");
    TEST_ASSERT_EQ(hw_tmo_hung->seen_sectors[0], 51ULL,
                   "delayed hardware saw exact original sector 51 (NOT 52 -> 52!)");

    /* Shutdown wedged disk -> MUST quarantine device AND keep its 12 DMA pages pinned! */
    vblk_shutdown(&ith->vdev);
    mupix_drv_shutdown(&ith->sdk, ith->vdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(ith->vdev.dma_quiesced_ok, 0,
                   "wedged timeout disk refuses dma_quiesce");
    TEST_ASSERT_EQ(pmm_live_count(), 24,
                   "both wedged disks (12+12=24 pages) remain quarantined out of PMM");
    destroy_proc(ith->proc);
    free(ith->task);
    ith->proc = NULL; ith->task = NULL; ith->alive = 0;

    sys_destroy(&sys);
    g_active_mgr = NULL;
    unregister_all_devices();
}

int main(void)
{
    printf("=== MUPIX 0.7-H Standalone VirtIO Block Driver Integration Tests ===\n\n");

    test_multi_transport_and_dual_disk();
    test_readonly_and_partial_init_rollback();
    test_crash_quarantine_isolation();
    test_failed_reset_quarantine_and_timeout_isolation();

    printf("\n=== Results: %d passed, %d failed ===\n", tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
