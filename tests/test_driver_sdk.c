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
#include <time.h>

/*
 * Real-code host test suite for MUPIX 0.7-E Driver SDK, IRQ, DMA & MMIO.
 *
 * Compiles and links the REAL:
 *   - kernel/device/device.c
 *   - kernel/mm/shmem.c
 *   - kernel/object/object.c
 *   - kernel/mm/vma.c
 *   - kernel/time/time_math.c
 *   - kernel/syscall/errno.c
 *   - libc/src/driver_sdk.c (with syscall names redirected to sdk_* bridge)
 *
 * Exercises:
 *   1. device_get_info() ownership/revocation enforcement
 *   2. Shared-IRQ line refcounting, masking/ack, silencing, blocking pthread
 *      wakeups, timeout (-ETIMEDOUT), and revoke wake (-ENODEV)
 *   3. Device-scoped DMA quota cap, NO_DMA & non-claim refusal, clean quiesced
 *      pmm_free() vs unquiesced crash/revoke IOMMU-less quarantine
 *   4. Explicit device_mmio_unmap() with SMP TLB unmap & VMA teardown
 *   5. End-to-end MUPIX Driver SDK (mupix_drv_*) bounds checks & lifecycle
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

/* Prevent libc/include/device.h from redeclaring kernel/device.h ABI types. */
#define DEVICE_H
#define DEVICE_ACCESS_READ     OBJECT_ACCESS_READ
#define DEVICE_ACCESS_WRITE    OBJECT_ACCESS_WRITE
#define DEVICE_ACCESS_TRANSFER OBJECT_ACCESS_TRANSFER
#define MUPIX_DEVICE_AREA_BASE DEVICE_MMIO_AREA_BASE
#define MUPIX_DEVICE_AREA_SIZE DEVICE_MMIO_AREA_SIZE

#include <drv_ipc.h>
#include <ipc.h>
#include <mupix_driver.h>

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
/* Fake PMM arena with exact per-page tracking (quarantine proof)      */
/* ------------------------------------------------------------------ */

#define FAKE_PMM_PAGES 64u
static uint8_t g_pmm_arena[FAKE_PMM_PAGES * 4096u] __attribute__((aligned(4096)));
static uint8_t g_pmm_used[FAKE_PMM_PAGES];
static pthread_mutex_t g_pmm_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_pmm_live_pages = 0;

static void fake_pmm_reset(void)
{
    pthread_mutex_lock(&g_pmm_mtx);
    memset(g_pmm_used, 0, sizeof(g_pmm_used));
    g_pmm_live_pages = 0;
    pthread_mutex_unlock(&g_pmm_mtx);
}

bool pmm_alloc_contiguous(size_t count, phys_addr_t *out_base)
{
    if (count == 0 || count > FAKE_PMM_PAGES || !out_base)
        return false;

    pthread_mutex_lock(&g_pmm_mtx);
    for (size_t start = 0; start + count <= FAKE_PMM_PAGES; start++)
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
            *out_base = (phys_addr_t)(uintptr_t)&g_pmm_arena[start * 4096u];
            pthread_mutex_unlock(&g_pmm_mtx);
            return true;
        }
    }
    pthread_mutex_unlock(&g_pmm_mtx);
    return false;
}

bool pmm_free(phys_addr_t addr)
{
    uintptr_t base = (uintptr_t)g_pmm_arena;
    uintptr_t p = (uintptr_t)addr;
    if (p < base || p >= base + sizeof(g_pmm_arena) || ((p - base) & 4095u) != 0)
        return false;
    size_t idx = (size_t)((p - base) / 4096u);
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
/* Strong arch IRQ hooks to verify shared-line enable/disable counts   */
/* ------------------------------------------------------------------ */

static int g_irq_enable_calls[32];
static int g_irq_disable_calls[32];
static int g_irq_hw_enabled[32];

static void reset_irq_counters(void)
{
    memset(g_irq_enable_calls, 0, sizeof(g_irq_enable_calls));
    memset(g_irq_disable_calls, 0, sizeof(g_irq_disable_calls));
    memset(g_irq_hw_enabled, 0, sizeof(g_irq_hw_enabled));
}

void arch_device_irq_enable(uint32_t irq)
{
    if (irq < 32)
    {
        g_irq_enable_calls[irq]++;
        g_irq_hw_enabled[irq] = 1;
    }
}

void arch_device_irq_disable(uint32_t irq)
{
    if (irq < 32)
    {
        g_irq_disable_calls[irq]++;
        g_irq_hw_enabled[irq] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Kernel allocator, paging, console & pthread wait-queue scheduler    */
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

static int g_map_calls = 0;
static int g_unmap_calls = 0;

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
    __atomic_add_fetch(&g_map_calls, 1, __ATOMIC_ACQ_REL);
    return 0;
}

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    (void)dir_phys; (void)vaddr; (void)len;
    __atomic_add_fetch(&g_unmap_calls, 1, __ATOMIC_ACQ_REL);
}

/* Real pthread-backed wait queue for blocking device_irq_wait() tests. */
typedef struct host_wait_slot
{
    sched_task_t   *task;
    wait_queue_t   *wq;
    int             woken;
    int             status;
    uint32_t        timeout_ticks;
    int             has_timeout;
    pthread_cond_t  cv;
} host_wait_slot_t;

#define MAX_HOST_WAITERS 16
static pthread_mutex_t g_wq_mtx = PTHREAD_MUTEX_INITIALIZER;
static host_wait_slot_t g_waiters[MAX_HOST_WAITERS];
static _Thread_local sched_task_t *g_current_task = NULL;

sched_task_t *sched_get_current(void) { return g_current_task; }
task_t *task_get_current(void) { return g_current_task; }
process_t *current_proc(void) { return g_current_task ? g_current_task->proc : NULL; }

static host_wait_slot_t *find_or_alloc_waiter_locked(sched_task_t *t)
{
    int empty = -1;
    for (int i = 0; i < MAX_HOST_WAITERS; i++)
    {
        if (g_waiters[i].task == t)
            return &g_waiters[i];
        if (!g_waiters[i].task && empty < 0)
            empty = i;
    }
    if (empty >= 0)
    {
        g_waiters[empty].task = t;
        pthread_cond_init(&g_waiters[empty].cv, NULL);
        return &g_waiters[empty];
    }
    abort();
}

static void wq_push_locked(wait_queue_t *wq, sched_task_t *t)
{
    t->wait_next = NULL;
    if (!wq->tail)
        wq->head = wq->tail = t;
    else
    {
        wq->tail->wait_next = t;
        wq->tail = t;
    }
}

static void wq_remove_locked(wait_queue_t *wq, sched_task_t *t)
{
    if (!wq)
        return;
    sched_task_t *prev = NULL;
    for (sched_task_t *cur = wq->head; cur; prev = cur, cur = cur->wait_next)
    {
        if (cur == t)
        {
            if (prev)
                prev->wait_next = cur->wait_next;
            else
                wq->head = cur->wait_next;
            if (wq->tail == cur)
                wq->tail = prev;
            cur->wait_next = NULL;
            return;
        }
    }
}

void sched_block_prepare(wait_queue_t *wq)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_or_alloc_waiter_locked(cur);
    s->wq = wq;
    s->woken = 0;
    s->status = 0;
    s->has_timeout = 0;
    s->timeout_ticks = 0;
    wq_push_locked(wq, cur);
    pthread_mutex_unlock(&g_wq_mtx);
}

void sched_block_timeout(wait_queue_t *wq, uint32_t ticks)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_or_alloc_waiter_locked(cur);
    s->wq = wq;
    s->woken = 0;
    s->status = 0;
    s->has_timeout = 1;
    s->timeout_ticks = ticks;
    wq_push_locked(wq, cur);
    pthread_mutex_unlock(&g_wq_mtx);
}

sched_task_t *sched_wq_pop(wait_queue_t *wq)
{
    pthread_mutex_lock(&g_wq_mtx);
    sched_task_t *t = wq->head;
    if (t)
    {
        wq->head = t->wait_next;
        if (!wq->head)
            wq->tail = NULL;
        t->wait_next = NULL;
    }
    pthread_mutex_unlock(&g_wq_mtx);
    return t;
}

void sched_wake(sched_task_t *t, int status)
{
    if (!t)
        return;
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_or_alloc_waiter_locked(t);
    s->woken = 1;
    s->status = status;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&g_wq_mtx);
}

int sched_block_finish(void)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_or_alloc_waiter_locked(cur);
    while (!s->woken)
    {
        if (s->has_timeout)
        {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t ns = (uint64_t)s->timeout_ticks * 10ULL * 1000000ULL;
            ts.tv_sec += (time_t)(ns / 1000000000ULL);
            ts.tv_nsec += (long)(ns % 1000000000ULL);
            if (ts.tv_nsec >= 1000000000L)
            {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&s->cv, &g_wq_mtx, &ts);
            if (rc != 0 && !s->woken)
            {
                wq_remove_locked(s->wq, cur);
                s->woken = 1;
                s->status = -ETIMEDOUT;
                break;
            }
        }
        else
        {
            pthread_cond_wait(&s->cv, &g_wq_mtx);
        }
    }
    int st = s->status;
    s->wq = NULL;
    pthread_mutex_unlock(&g_wq_mtx);
    return st;
}

/* ------------------------------------------------------------------ */
/* Process & FD table fakes                                            */
/* ------------------------------------------------------------------ */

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
    /* Match real kernel reap order: destroy handle table, then release VMAs. */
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
    if (p->fd_map[fd] == OBJECT_HANDLE_INVALID ||
        object_handle_lookup(p->objects, p->fd_map[fd], &obj, &granted) != OBJ_OK ||
        !obj)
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
    if (fd_get_object_err(fd, access, &obj) < 0)
        return NULL;
    return obj;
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
/* Bridge functions for REAL libc/src/driver_sdk.c                     */
/* ------------------------------------------------------------------ */

extern int *__errno_location(void);
#define HOST_ERRNO (*__errno_location())

static int xlat(int rc)
{
    if (rc < 0)
    {
        HOST_ERRNO = -rc;
        return -1;
    }
    return rc;
}

static int g_bind_report_calls = 0;
static int g_bind_report_last_status = 999;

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
    int rc = dma_phys(fd, &pa);
    if (rc < 0)
    {
        HOST_ERRNO = -rc;
        return (uintptr_t)-1;
    }
    return (uintptr_t)pa;
}

int sdk_shm_map(int fd, void *vaddr, uint32_t flags)
{
    return xlat(shm_map(fd, (uintptr_t)vaddr, flags));
}

int sdk_shm_unmap(void *vaddr)
{
    int rc = xlat(shm_unmap((uintptr_t)vaddr));
    free(vaddr);
    return rc;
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
    return 55; /* fake drvmgr ep fd */
}

int sdk_ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    (void)ep_fd;
    if (msg && msg->proto == DRV_IPC_PROTO &&
        (uint32_t)msg->words[0] == DRV_OP_BIND_REPORT)
    {
        g_bind_report_calls++;
        g_bind_report_last_status = (int)(int64_t)msg->words[2];
        msg->words[0] = 0;
        return 0;
    }
    HOST_ERRNO = EINVAL;
    return -1;
}

int sdk_close(int fd)
{
    if (fd == 55 || fd == 66)
        return 0;
    return xlat(host_close_fd(current_proc(), fd));
}

static int g_stop_pipe_triggered = 0;

ssize_t sdk_read(int fd, void *buf, size_t count)
{
    if (fd == 66 && buf && count > 0)
    {
        if (g_stop_pipe_triggered)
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
    (void)addr; (void)prot; (void)flags; (void)fd; (void)off;
    void *p = NULL;
    if (posix_memalign(&p, 4096, len ? len : 4096) != 0)
        return (void *)-1;
    memset(p, 0, len ? len : 4096);
    return p;
}

int sdk_munmap(void *addr, size_t len)
{
    /* driver_sdk calls mmap+munmap to pick a page-aligned VA before shm_map;
     * keep the allocation alive until sdk_shm_unmap frees it. */
    (void)addr; (void)len;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Test 1: Shared IRQ line isolation, ack masking & blocking pthread   */
/* ------------------------------------------------------------------ */

typedef struct irq_thread_arg
{
    process_t *proc;
    int        dev_fd;
    uint32_t   timeout_ms;
    int        rc;
    uint32_t   count;
} irq_thread_arg_t;

static void *irq_wait_worker(void *arg)
{
    irq_thread_arg_t *a = arg;
    sched_task_t t;
    memset(&t, 0, sizeof(t));
    t.pid = a->proc->pid;
    t.proc = a->proc;
    g_current_task = &t;
    a->rc = device_irq_wait(a->dev_fd, a->timeout_ms, &a->count);
    g_current_task = NULL;
    return NULL;
}

static void test_irq_shared_and_blocking(void)
{
    TEST_BEGIN("Shared-IRQ line protection, ack masking, silencing & pthread blocking");

    object_init();
    device_init();
    reset_irq_counters();

    process_t *p1 = make_proc(101, 0);
    process_t *p2 = make_proc(102, 0);
    sched_task_t *t1 = make_task(p1);
    sched_task_t *t2 = make_task(p2);

    device_desc_t da = {
        .name = "shared-a",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .bus_addr = device_pci_addr(0, 0, 10, 0),
        .mmio_base = 0xFE100000u,
        .mmio_size = 0x1000u,
        .irq = 11,
        .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    device_desc_t db = da;
    db.name = "shared-b";
    db.bus_addr = device_pci_addr(0, 0, 11, 0);
    db.mmio_base = 0xFE101000u;

    device_desc_t d_noirq = da;
    d_noirq.name = "no-irq";
    d_noirq.bus_addr = device_pci_addr(0, 0, 12, 0);
    d_noirq.irq = 0;

    uint32_t ida = 0, gena = 0, idb = 0, genb = 0, idn = 0, genn = 0;
    TEST_ASSERT_EQ(device_register_ex(&da, &ida, &gena), 0, "register shared-a");
    TEST_ASSERT_EQ(device_register_ex(&db, &idb, &genb), 0, "register shared-b");
    TEST_ASSERT_EQ(device_register_ex(&d_noirq, &idn, &genn), 0, "register no-irq");

    g_current_task = t1;
    uint32_t owna = 0, ownn = 0;
    int fda = device_claim(ida, gena, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &owna);
    int fdn = device_claim(idn, genn, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ownn);
    TEST_ASSERT(fda >= 0 && fdn >= 0, "claim shared-a and no-irq");

    /* Device without IRQ refuses irq_wait / irq_ack with -ENODEV. */
    uint32_t cnt = 0;
    TEST_ASSERT_EQ(device_irq_wait(fdn, 0, &cnt), -ENODEV, "irq==0 refuses irq_wait");
    TEST_ASSERT_EQ(device_irq_ack(fdn), -ENODEV, "irq==0 refuses irq_ack");

    /* First poll on shared-a enables physical IRQ 11 once. */
    TEST_ASSERT_EQ(device_irq_wait(fda, 0, &cnt), -EAGAIN, "poll returns -EAGAIN when idle");
    TEST_ASSERT_EQ(g_irq_enable_calls[11], 1, "IRQ 11 hardware enabled once");
    TEST_ASSERT_EQ(g_irq_hw_enabled[11], 1, "IRQ 11 is unmasked");

    /* Second device on the same shared IRQ 11 does not double-enable HW line. */
    g_current_task = t2;
    uint32_t ownb = 0;
    int fdb = device_claim(idb, genb, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ownb);
    TEST_ASSERT(fdb >= 0, "claim shared-b");
    TEST_ASSERT_EQ(device_irq_wait(fdb, 0, &cnt), -EAGAIN, "shared-b poll idle");
    TEST_ASSERT_EQ(g_irq_enable_calls[11], 1, "IRQ 11 still enabled only once");

    /* Dispatch shared IRQ 11 -> BOTH devices receive 1 interrupt! */
    device_irq_dispatch(11);
    g_current_task = t1;
    TEST_ASSERT_EQ(device_irq_wait(fda, 0, &cnt), 0, "shared-a receives IRQ 11");
    TEST_ASSERT_EQ(cnt, 1u, "shared-a count == 1");
    g_current_task = t2;
    TEST_ASSERT_EQ(device_irq_wait(fdb, 0, &cnt), 0, "shared-b receives IRQ 11");
    TEST_ASSERT_EQ(cnt, 1u, "shared-b count == 1");

    /* Storm protection: shared-b acks, shared-a does NOT ack -> only shared-b gets next IRQ. */
    TEST_ASSERT_EQ(device_irq_ack(fdb), 0, "shared-b acks IRQ 11");
    device_irq_dispatch(11);
    g_current_task = t1;
    TEST_ASSERT_EQ(device_irq_wait(fda, 0, &cnt), -EAGAIN,
                   "unacked shared-a stays masked against storm");
    g_current_task = t2;
    TEST_ASSERT_EQ(device_irq_wait(fdb, 0, &cnt), 0,
                   "acked shared-b receives second IRQ");
    TEST_ASSERT_EQ(cnt, 1u, "shared-b second count == 1");
    TEST_ASSERT_EQ(device_irq_ack(fdb), 0, "shared-b acks again");

    /* Release shared-a -> IRQ 11 hardware MUST stay enabled because shared-b still listens! */
    g_current_task = t1;
    TEST_ASSERT_EQ(device_release(fda), 0, "release shared-a");
    TEST_ASSERT_EQ(g_irq_disable_calls[11], 0,
                   "IRQ 11 NOT disabled while shared neighbor shared-b is active");
    TEST_ASSERT_EQ(g_irq_hw_enabled[11], 1, "IRQ 11 stays unmasked");

    /* Next IRQ 11 reaches shared-b cleanly; revoked shared-a gets -ENODEV. */
    device_irq_dispatch(11);
    TEST_ASSERT_EQ(device_irq_wait(fda, 0, &cnt), -ENODEV,
                   "released shared-a fails irq_wait with -ENODEV");
    g_current_task = t2;
    TEST_ASSERT_EQ(device_irq_wait(fdb, 0, &cnt), 0,
                   "shared-b still receives IRQ 11 after neighbor release");
    TEST_ASSERT_EQ(device_irq_ack(fdb), 0, "shared-b acks");

    /* Blocking pthread test: wait infinitely, wake via device_irq_dispatch(11). */
    irq_thread_arg_t w = { .proc = p2, .dev_fd = fdb,
                           .timeout_ms = DEVICE_IRQ_WAIT_INFINITE,
                           .rc = -999, .count = 0 };
    pthread_t th;
    pthread_create(&th, NULL, irq_wait_worker, &w);
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 15 * 1000000L };
    nanosleep(&nap, NULL);
    device_irq_dispatch(11);
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(w.rc, 0, "blocking pthread wakes cleanly on device_irq_dispatch");
    TEST_ASSERT_EQ(w.count, 1u, "blocking pthread receives count == 1");

    /* Timeout test: finite 30ms timeout returns -ETIMEDOUT with no IRQ. */
    g_current_task = t2;
    TEST_ASSERT_EQ(device_irq_ack(fdb), 0, "shared-b acks before timeout test");
    TEST_ASSERT_EQ(device_irq_wait(fdb, 30, &cnt), -ETIMEDOUT,
                   "finite timeout returns -ETIMEDOUT");

    /* Revoke wake test: blocking waiter wakes IMMEDIATELY with -ENODEV! */
    w.rc = -999;
    w.count = 0;
    w.timeout_ms = DEVICE_IRQ_WAIT_INFINITE;
    pthread_create(&th, NULL, irq_wait_worker, &w);
    nanosleep(&nap, NULL);
    TEST_ASSERT_EQ(device_revoke(idb, genb), 0, "revoke shared-b while waiter blocked");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(w.rc, -ENODEV, "revoke wakes blocked irq_wait with -ENODEV");

    /* Now last listener on IRQ 11 is gone -> physical IRQ 11 MUST be disabled! */
    TEST_ASSERT_EQ(g_irq_disable_calls[11], 1,
                   "IRQ 11 disabled once last listener is revoked");
    TEST_ASSERT_EQ(g_irq_hw_enabled[11], 0, "IRQ 11 is now masked");

    g_current_task = t1;
    TEST_ASSERT_EQ(device_release(fdn), 0, "release no-irq");
    host_close_fd(p1, fda);
    host_close_fd(p1, fdn);
    host_close_fd(p2, fdb);
    TEST_ASSERT_EQ(device_unregister(ida, gena), 0, "unregister shared-a");
    TEST_ASSERT_EQ(device_unregister(idb, genb), 0, "unregister shared-b");
    TEST_ASSERT_EQ(device_unregister(idn, genn), 0, "unregister no-irq");

    g_current_task = NULL;
    free(t1);
    free(t2);
    destroy_proc(p1);
    destroy_proc(p2);
}

/* ------------------------------------------------------------------ */
/* Test 2: Scoped DMA quota, clean quiesce vs IOMMU-less quarantine    */
/* ------------------------------------------------------------------ */

static void test_dma_quota_and_quarantine(void)
{
    TEST_BEGIN("Scoped DMA quota, clean quiesced free vs unquiesced quarantine");

    object_init();
    device_init();
    fake_pmm_reset();

    process_t *p = make_proc(201, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    device_desc_t d_nodma = {
        .name = "nodma0",
        .kind = DEVICE_KIND_INPUT,
        .bus_type = DEVICE_BUS_PLATFORM,
        .bus_addr = 0x1000u,
        .flags = DEVICE_FLAG_NO_DMA,
    };
    device_desc_t d_blk = {
        .name = "dma-disk",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .bus_addr = device_pci_addr(0, 0, 14, 0),
        .mmio_base = 0xFE200000u,
        .mmio_size = 0x1000u,
        .irq = 10,
        .dma_limit = 16384u, /* strict 4-page per-device DMA cap */
    };

    uint32_t id_no = 0, gen_no = 0, id_b = 0, gen_b = 0;
    TEST_ASSERT_EQ(device_register_ex(&d_nodma, &id_no, &gen_no), 0, "register nodma0");
    TEST_ASSERT_EQ(device_register_ex(&d_blk, &id_b, &gen_b), 0, "register dma-disk");

    /* Non-claim legacy /devices/<name> handle cannot call device_dma_alloc. */
    int leg_fd = device_open("dma-disk", OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    TEST_ASSERT(leg_fd >= 0, "open legacy dma-disk handle");
    TEST_ASSERT_EQ(device_dma_alloc(leg_fd, 4096, 0), -EACCES,
                   "non-claim handle refused device_dma_alloc with -EACCES");
    host_close_fd(p, leg_fd);

    /* DEVICE_FLAG_NO_DMA refuses device_dma_alloc with -EACCES. */
    uint32_t own = 0;
    int fd_no = device_claim(id_no, gen_no, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &own);
    TEST_ASSERT(fd_no >= 0, "claim nodma0");
    TEST_ASSERT_EQ(device_dma_alloc(fd_no, 4096, 0), -EACCES,
                   "NO_DMA device refuses device_dma_alloc with -EACCES");
    TEST_ASSERT_EQ(device_release(fd_no), 0, "release nodma0");
    host_close_fd(p, fd_no);

    /* Quota check on dma-disk (16 KiB = 4 pages). */
    int cfd = device_claim(id_b, gen_b, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &own);
    TEST_ASSERT(cfd >= 0, "claim dma-disk");

    int d1 = device_dma_alloc(cfd, 8192, 0);
    int d2 = device_dma_alloc(cfd, 8192, 0);
    TEST_ASSERT(d1 >= 0 && d2 >= 0, "allocate 8 KiB + 8 KiB within 16 KiB limit");
    TEST_ASSERT_EQ(g_pmm_live_pages, 4, "4 PMM pages live");

    /* Next 4 KiB exceeds 16 KiB per-device quota -> -ENOMEM! */
    TEST_ASSERT_EQ(device_dma_alloc(cfd, 4096, 0), -ENOMEM,
                   "exceeding per-device DMA limit fails with -ENOMEM");
    TEST_ASSERT_EQ(g_pmm_live_pages, 4, "no PMM leak on quota refusal");

    /* Freeing d2 while healthy returns 2 pages to PMM and restores quota. */
    host_close_fd(p, d2);
    TEST_ASSERT_EQ(g_pmm_live_pages, 2, "healthy DMA free returns 2 pages to PMM");
    int d3 = device_dma_alloc(cfd, 4096, 0);
    TEST_ASSERT(d3 >= 0, "re-allocation succeeds after freeing quota");
    TEST_ASSERT_EQ(g_pmm_live_pages, 3, "3 PMM pages live");

    /* Clean quiesced shutdown: quiesce -> release -> close DMA fds -> ALL pages freed! */
    TEST_ASSERT_EQ(device_dma_quiesce(cfd), 0, "device_dma_quiesce succeeds");
    TEST_ASSERT_EQ(device_release(cfd), 0, "clean release after quiesce");
    host_close_fd(p, cfd);
    host_close_fd(p, d1);
    host_close_fd(p, d3);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0,
                   "ALL physical frames safely returned to PMM after quiesced release");

    /* Device is NOT quarantined: re-claim succeeds cleanly! */
    process_t *crasher = make_proc(202, 0);
    sched_task_t *t_crash = make_task(crasher);
    g_current_task = t_crash;

    int cfd2 = device_claim(id_b, gen_b, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &own);
    TEST_ASSERT(cfd2 >= 0, "re-claim succeeds after clean quiesced release");

    int d_unq = device_dma_alloc(cfd2, 8192, 0);
    TEST_ASSERT(d_unq >= 0, "crasher allocates 2 DMA pages without quiesce");
    TEST_ASSERT_EQ(g_pmm_live_pages, 2, "2 PMM pages live for crasher");

    /* Simulate UNSAFE crash (process dies WITHOUT calling device_dma_quiesce!):
     * cfd2 was installed before d_unq -> device_handle_remove sees active
     * unquiesced DMA -> quarantines device AND keeps frames out of PMM! */
    g_current_task = NULL;
    free(t_crash);
    destroy_proc(crasher);

    TEST_ASSERT_EQ(g_pmm_live_pages, 2,
                   "unquiesced DMA frames QUARANTINED (never returned to PMM)");

    /* Quarantined device MUST stay out of service (device_claim -> -ENODEV). */
    g_current_task = t;
    mupix_device_info_t info;
    uint64_t seq = 0;
    mupix_device_info_t list[4];
    int n = device_list(list, 4, &seq);
    int saw_quarantined = 0;
    for (int i = 0; i < n; i++)
        if (list[i].dev_id == id_b && list[i].state == DEVICE_STATE_QUARANTINED)
            saw_quarantined = 1;
    TEST_ASSERT(saw_quarantined, "device_list reports DEVICE_STATE_QUARANTINED");
    TEST_ASSERT_EQ(device_claim(id_b, gen_b, OBJECT_ACCESS_READ, &own), -ENODEV,
                   "quarantined device refuses new claims with -ENODEV");

    /* Quarantined device can still be cleanly unregistered on hot-unplug/reset. */
    (void)info;
    TEST_ASSERT_EQ(device_unregister(id_b, gen_b), 0, "unregister quarantined device");
    TEST_ASSERT_EQ(device_unregister(id_no, gen_no), 0, "unregister nodma0");

    g_current_task = NULL;
    free(t);
    destroy_proc(p);
}

/* ------------------------------------------------------------------ */
/* Test 3: Real libc/src/driver_sdk.c + MMIO unmap + bounds checks     */
/* ------------------------------------------------------------------ */

static void test_driver_sdk_end_to_end(void)
{
    TEST_BEGIN("Real libc/src/driver_sdk.c (init, MMIO/PIO bounds, DMA, IRQ, shutdown)");

    object_init();
    device_init();
    fake_pmm_reset();
    reset_irq_counters();
    g_map_calls = 0;
    g_unmap_calls = 0;
    g_bind_report_calls = 0;
    g_bind_report_last_status = 999;

    process_t *p = make_proc(301, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    device_desc_t d = {
        .name = "sdk-dev",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u,
        .device_id = 0x1001u,
        .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 15, 0),
        .mmio_base = 0xFE300040u, /* non-page-aligned offset 0x40! */
        .mmio_size = 0x100u,
        .io_base = 0xC000u,
        .io_size = 0x20u,
        .irq = 9,
        .dma_limit = 65536u,
    };

    uint32_t id = 0, gen = 0, own = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0, "register sdk-dev");
    int cfd = device_claim(id, gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &own);
    TEST_ASSERT(cfd >= 0, "claim sdk-dev");

    /* Initialize Driver SDK through exact PID 1 argv[1..4] contract. */
    char a1[16], a2[16], a3[16], a4[16];
    snprintf(a1, sizeof(a1), "%d", cfd);
    snprintf(a2, sizeof(a2), "%u", (unsigned)id);
    snprintf(a3, sizeof(a3), "%u", (unsigned)gen);
    snprintf(a4, sizeof(a4), "%u", (unsigned)own);
    char *argv[5] = { "sample-driver", a1, a2, a3, a4 };

    mupix_drv_ctx_t ctx;
    TEST_ASSERT_EQ(mupix_drv_init(&ctx, 5, argv), 0, "mupix_drv_init succeeds");
    TEST_ASSERT_EQ(ctx.dev_id, id, "ctx.dev_id matches");
    TEST_ASSERT_EQ(ctx.dev_gen, gen, "ctx.dev_gen matches");
    TEST_ASSERT_EQ(ctx.owner_gen, own, "ctx.owner_gen matches");
    TEST_ASSERT_EQ(ctx.info.irq, 9u, "ctx.info.irq populated via device_info");
    TEST_ASSERT_EQ(ctx.info.mmio_size, 0x100u, "ctx.info.mmio_size populated");

    /* Wrong expected generation must be rejected by mupix_drv_init_from_fd. */
    mupix_drv_ctx_t bad_ctx;
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&bad_ctx, cfd, id, gen + 1u, own), -1,
                   "mupix_drv_init_from_fd rejects mismatched dev_gen");

    /* MMIO map & explicit device_mmio_unmap() verification. */
    TEST_ASSERT_EQ(mupix_drv_mmio_map(&ctx), 0, "mupix_drv_mmio_map succeeds");
    TEST_ASSERT(ctx.mmio_mapped == 1, "ctx.mmio_mapped set");
    TEST_ASSERT_EQ((uintptr_t)ctx.mmio_virt - (uintptr_t)ctx.mmio_map_base, 0x40u,
                   "page-offset 0x40 preserved in mmio_virt");
    TEST_ASSERT(g_map_calls >= 1, "kernel mapped MMIO page");
    TEST_ASSERT(p->vmas != NULL && p->vmas->kind == VMA_KIND_DEVICE,
                "VMA_KIND_DEVICE installed");

    /* Point mmio_virt at real host backing bar to verify bounds-checked R/W. */
    uint8_t fake_bar[0x100] __attribute__((aligned(16)));
    memset(fake_bar, 0, sizeof(fake_bar));
    volatile uint8_t *saved_virt = ctx.mmio_virt;
    ctx.mmio_virt = fake_bar;

    uint8_t r8 = 0;
    uint16_t r16 = 0;
    uint32_t r32 = 0;
    TEST_ASSERT_EQ(mupix_drv_mmio_write8(&ctx, 0x05, 0xAB), 0, "mmio write8 in bounds");
    TEST_ASSERT_EQ(mupix_drv_mmio_read8(&ctx, 0x05, &r8), 0, "mmio read8 in bounds");
    TEST_ASSERT_EQ(r8, 0xABu, "mmio read8 value matches");
    TEST_ASSERT_EQ(mupix_drv_mmio_write16(&ctx, 0x10, 0xBEEF), 0, "mmio write16");
    TEST_ASSERT_EQ(mupix_drv_mmio_read16(&ctx, 0x10, &r16), 0, "mmio read16");
    TEST_ASSERT_EQ(r16, 0xBEEFu, "mmio read16 matches");
    TEST_ASSERT_EQ(mupix_drv_mmio_write32(&ctx, 0xFC, 0x12345678u), 0,
                   "mmio write32 at exact end of BAR");
    TEST_ASSERT_EQ(mupix_drv_mmio_read32(&ctx, 0xFC, &r32), 0,
                   "mmio read32 at exact end of BAR");
    TEST_ASSERT_EQ(r32, 0x12345678u, "mmio read32 matches");

    /* Out-of-bounds and misaligned MMIO must be refused cleanly. */
    TEST_ASSERT_EQ(mupix_drv_mmio_read32(&ctx, 0xFD, &r32), -1,
                   "unaligned / OOB mmio read32 rejected");
    TEST_ASSERT_EQ(mupix_drv_mmio_write32(&ctx, 0x100, 0), -1,
                   "past-end mmio write32 rejected");
    TEST_ASSERT_EQ(mupix_drv_mmio_read16(&ctx, 0x03, &r16), -1,
                   "unaligned mmio read16 rejected");

    ctx.mmio_virt = saved_virt;
    TEST_ASSERT_EQ(mupix_drv_mmio_unmap(&ctx), 0, "mupix_drv_mmio_unmap succeeds");
    TEST_ASSERT_EQ(g_unmap_calls, 1, "SMP TLB unmap invoked on device_mmio_unmap");
    TEST_ASSERT(p->vmas == NULL, "VMA_KIND_DEVICE cleanly removed");

    /* PIO bounds checks (relative to info.io_base=0xC000, io_size=0x20). */
    uint8_t p8 = 0;
    TEST_ASSERT_EQ(mupix_drv_pio_out8(&ctx, 0x00, 0x55), 0, "pio out8 in bounds");
    TEST_ASSERT_EQ(mupix_drv_pio_in8(&ctx, 0x1F, &p8), 0, "pio in8 at last valid byte");
    TEST_ASSERT_EQ(mupix_drv_pio_out8(&ctx, 0x20, 0x55), -1, "pio out8 past end rejected");
    TEST_ASSERT_EQ(mupix_drv_pio_out32(&ctx, 0x1E, 0), -1, "pio out32 straddling end rejected");

    /* Driver SDK DMA alloc, read/write virtual memory, quiesce & free. */
    mupix_drv_dma_buf_t dma = { .fd = -1, .virt = NULL, .phys = 0, .size = 0 };
    TEST_ASSERT_EQ(mupix_drv_dma_alloc(&ctx, 5000, &dma), 0,
                   "mupix_drv_dma_alloc rounds up & maps 2 pages");
    TEST_ASSERT_EQ(dma.size, 8192u, "DMA buffer rounded to 8192 bytes");
    TEST_ASSERT(dma.virt != NULL && dma.phys != 0 && (dma.phys & 4095u) == 0,
                "DMA virt and page-aligned phys ready");
    TEST_ASSERT_EQ(g_pmm_live_pages, 2, "2 PMM pages allocated");

    /* Driver SDK IRQ wait + ack. */
    uint32_t icnt = 0;
    TEST_ASSERT_EQ(mupix_drv_irq_wait(&ctx, 0, &icnt), -1, "poll idle returns -1/EAGAIN");
    device_irq_dispatch(9);
    TEST_ASSERT_EQ(mupix_drv_irq_wait(&ctx, 0, &icnt), 0, "SDK irq_wait receives IRQ 9");
    TEST_ASSERT_EQ(icnt, 1u, "SDK irq count == 1");
    TEST_ASSERT_EQ(mupix_drv_irq_ack(&ctx), 0, "SDK irq_ack succeeds");

    /* Driver SDK readiness handshake to drvmgr. */
    TEST_ASSERT_EQ(mupix_drv_report_ready(&ctx), 0, "mupix_drv_report_ready succeeds");
    TEST_ASSERT_EQ(g_bind_report_calls, 1, "DRV_OP_BIND_REPORT sent");
    TEST_ASSERT_EQ(g_bind_report_last_status, 0, "status == 0");

    /* Graceful stop pipe check (MUPIX 0.7-H). */
    ctx.stop_fd = 66;
    g_stop_pipe_triggered = 0;
    TEST_ASSERT_EQ(mupix_drv_should_stop(&ctx), 0, "stop pipe idle -> should_stop == 0");
    g_stop_pipe_triggered = 1;
    TEST_ASSERT_EQ(mupix_drv_should_stop(&ctx), 1, "stop pipe signaled -> should_stop == 1");
    g_stop_pipe_triggered = 0;
    TEST_ASSERT_EQ(mupix_drv_should_stop(&ctx), 1, "stop_requested stays latched");

    /* Clean SDK teardown: quiesce -> free DMA -> shutdown -> zero PMM leaks! */
    TEST_ASSERT_EQ(mupix_drv_dma_quiesce(&ctx), 0, "mupix_drv_dma_quiesce succeeds");
    TEST_ASSERT_EQ(mupix_drv_dma_free(&ctx, &dma), 0, "mupix_drv_dma_free succeeds");
    mupix_drv_shutdown(&ctx, 1);
    TEST_ASSERT_EQ(g_pmm_live_pages, 0, "zero leaked PMM pages after SDK shutdown");
    TEST_ASSERT_EQ(g_irq_hw_enabled[9], 0, "IRQ 9 hardware disabled on shutdown");

    TEST_ASSERT_EQ(device_unregister(id, gen), 0, "unregister sdk-dev");
    g_current_task = NULL;
    free(t);
    destroy_proc(p);
}

int main(void)
{
    test_irq_shared_and_blocking();
    test_dma_quota_and_quarantine();
    test_driver_sdk_end_to_end();

    printf("\nDriver SDK / IRQ / DMA / MMIO host tests: %d passed, %d failed\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
