// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Capture host errno access before undefining host errno macros. */
extern int *__errno_location(void);
#define HOST_ERRNO (*__errno_location())

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_BEGIN(name) \
    printf("Testing: %s...\n", name)

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            __atomic_add_fetch(&tests_passed, 1, __ATOMIC_RELAXED); \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
            __atomic_add_fetch(&tests_failed, 1, __ATOMIC_RELAXED); \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    do { \
        long long _va = (long long)(a); \
        long long _vb = (long long)(b); \
        if (_va == _vb) { \
            __atomic_add_fetch(&tests_passed, 1, __ATOMIC_RELAXED); \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, _va, _vb, __LINE__); \
            __atomic_add_fetch(&tests_failed, 1, __ATOMIC_RELAXED); \
        } \
    } while (0)

/*
 * Undefine host errno / clock macros before including MUPIX kernel headers so
 * MUPIX's exact Linux-compatible ABI numbers apply with zero warnings.
 */
#undef EPERM
#undef ENOENT
#undef ESRCH
#undef EINTR
#undef EIO
#undef ENXIO
#undef E2BIG
#undef ENOEXEC
#undef EBADF
#undef ECHILD
#undef EAGAIN
#undef ENOMEM
#undef EACCES
#undef EFAULT
#undef ENOTBLK
#undef EBUSY
#undef EEXIST
#undef EXDEV
#undef ENODEV
#undef ENOTDIR
#undef EISDIR
#undef EINVAL
#undef ENFILE
#undef EMFILE
#undef ENOTTY
#undef ETXTBSY
#undef EFBIG
#undef ENOSPC
#undef ESPIPE
#undef EROFS
#undef EMLINK
#undef EPIPE
#undef EDOM
#undef ERANGE
#undef EDEADLK
#undef ENAMETOOLONG
#undef ENOLCK
#undef ENOSYS
#undef ENOTEMPTY
#undef ELOOP
#undef ENOTSUP
#undef ECONNRESET
#undef ENOTCONN
#undef ETIMEDOUT
#undef ECONNREFUSED
#undef ECANCELED
#undef EOPNOTSUPP
#undef EWOULDBLOCK

#undef CLOCK_REALTIME
#undef CLOCK_MONOTONIC
#undef CLOCK_PROCESS_CPUTIME_ID
#undef CLOCK_THREAD_CPUTIME_ID
#undef CLOCK_MONOTONIC_RAW
#undef CLOCK_REALTIME_COARSE
#undef CLOCK_MONOTONIC_COARSE
#undef CLOCK_BOOTTIME
#undef TIMER_ABSTIME

#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include "tests/fakes/registry_host.h"
#include <kernel/vma.h>

#include <arch/memlayout.h>
#include <arch/paging.h>

/* Suppress libc/include/device.h since kernel/device.h defines the same ABI. */
#define DEVICE_H
#define DEVICE_ACCESS_READ     OBJECT_ACCESS_READ
#define DEVICE_ACCESS_WRITE    OBJECT_ACCESS_WRITE
#define DEVICE_ACCESS_TRANSFER OBJECT_ACCESS_TRANSFER

#include <block_ipc.h>
#include <drv_ipc.h>
#include <mupix_driver.h>
#include <svc_ipc.h>

#include "drivers/virtio_blk/virtio_blk_core.h"
#include "user/drvmgr/drvmgr_core.h"

/*
 * MUPIX 0.7-I — Hotplug & Driver Recovery End-to-End Integration Suite.
 *
 * Compiles and links the REAL:
 *   - kernel/ipc/ipc.c
 *   - kernel/object/object.c & user/init/registry.c
 *   - kernel/device/device.c
 *   - kernel/mm/shmem.c & kernel/mm/vma.c
 *   - kernel/time/time_math.c & kernel/syscall/errno.c
 *   - user/drvmgr/drvmgr_core.c
 *   - libc/src/driver_sdk.c
 *   - drivers/virtio_blk/virtio_blk_core.c
 *
 * Proves every MUPIX 0.7-I acceptance criterion under real concurrency:
 *   1. Cross-process MMIO VMA revocation (device_revoke, device_unregister,
 *      close-without-unmap, and 200x concurrent map-vs-revoke TOCTOU stress)
 *      with per-page_dir TLB shootdown verification.
 *   2. In-flight IPC v2 client call during abrupt driver crash:
 *      - pending client wakes immediately with -EPIPE (no hang),
 *      - /services/block.<dev> unlinked immediately,
 *      - client does not auto-retry ambiguous write,
 *      - unquiesced DMA triggers quarantine regardless of handle-slot order,
 *      - drvmgr transitions cleanly to DRV_BIND_QUARANTINED without looping,
 *      - sibling disk continues concurrent read/write I/O with 0 errors.
 *   3. Hot-unplug & slot reuse at dev_gen + 1 + stale capability rejection:
 *      - graceful teardown & !mupix_drv_is_alive() safe-skip of unmapped MMIO,
 *      - old endpoint handle keeps returning -EPIPE even after new driver
 *        republishes the same /services/block.<dev> name,
 *      - stale owner_gen rejected with -ENODEV on new driver,
 *      - quarantined disk recovers cleanly only after hot-unplug + hot-plug
 *        at a new dev_gen.
 *   4. Shared-IRQ in-flight drain during hot-unplug:
 *      - concurrent device_irq_dispatch() drains with zero deadlock,
 *      - blocked waiter on removed device wakes immediately with -ENODEV,
 *      - shared hardware IRQ line stays enabled for healthy neighbor until
 *        last listener leaves.
 *   5. Resource & PMM accounting audit after full teardown.
 */

/* ------------------------------------------------------------------ */
/* Kernel allocator, panic, console, monotonic clock                   */
/* ------------------------------------------------------------------ */

static volatile int g_live_kmallocs = 0;

void *kmalloc(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (p)
        __atomic_add_fetch(&g_live_kmallocs, 1, __ATOMIC_RELAXED);
    return p;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    __atomic_sub_fetch(&g_live_kmallocs, 1, __ATOMIC_RELAXED);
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

#define HOST_CLOCK_MONOTONIC 1

uint64_t time_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(HOST_CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void host_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ */
/* Simulated PMM with exact physical-to-virtual backing & accounting   */
/* ------------------------------------------------------------------ */

#define SIM_PMM_PAGES      512
#define SIM_PMM_PHYS_BASE  0x10000000ULL

static pthread_mutex_t g_pmm_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_pmm_mem[SIM_PMM_PAGES * 4096u] __attribute__((aligned(4096)));
static uint8_t g_pmm_used[SIM_PMM_PAGES];
static int g_pmm_live_pages = 0;

static void pmm_reset(void)
{
    pthread_mutex_lock(&g_pmm_mtx);
    memset(g_pmm_mem, 0, sizeof(g_pmm_mem));
    memset(g_pmm_used, 0, sizeof(g_pmm_used));
    g_pmm_live_pages = 0;
    pthread_mutex_unlock(&g_pmm_mtx);
}

static int pmm_live_count(void)
{
    pthread_mutex_lock(&g_pmm_mtx);
    int v = g_pmm_live_pages;
    pthread_mutex_unlock(&g_pmm_mtx);
    return v;
}

bool pmm_alloc_contiguous(size_t count, phys_addr_t *out_addr)
{
    if (count == 0 || count > SIM_PMM_PAGES || !out_addr)
        return false;
    pthread_mutex_lock(&g_pmm_mtx);
    for (size_t i = 0; i + count <= SIM_PMM_PAGES; i++)
    {
        size_t j = 0;
        while (j < count && !g_pmm_used[i + j])
            j++;
        if (j == count)
        {
            for (size_t k = 0; k < count; k++)
                g_pmm_used[i + k] = 1;
            g_pmm_live_pages += (int)count;
            pthread_mutex_unlock(&g_pmm_mtx);
            *out_addr = (phys_addr_t)(SIM_PMM_PHYS_BASE + (uint64_t)i * 4096ULL);
            return true;
        }
    }
    pthread_mutex_unlock(&g_pmm_mtx);
    return false;
}

phys_addr_t pmm_alloc(void)
{
    phys_addr_t out = 0;
    return pmm_alloc_contiguous(1, &out) ? out : 0;
}

bool pmm_free(phys_addr_t pa)
{
    if (pa < SIM_PMM_PHYS_BASE)
        return false;
    const size_t idx = (size_t)((pa - SIM_PMM_PHYS_BASE) / 4096ULL);
    if (idx >= SIM_PMM_PAGES)
        return false;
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

void *test_phys_to_virt(phys_addr_t pa)
{
    if (pa < SIM_PMM_PHYS_BASE)
        return NULL;
    const uint64_t off = (uint64_t)(pa - SIM_PMM_PHYS_BASE);
    if (off >= sizeof(g_pmm_mem))
        return NULL;
    return &g_pmm_mem[off];
}

/* ------------------------------------------------------------------ */
/* Paging, usercopy & per-page_dir unmap audit log                     */
/* ------------------------------------------------------------------ */

typedef struct unmap_record
{
    phys_addr_t dir_phys;
    uintptr_t   vaddr;
    size_t      len;
} unmap_record_t;

#define UNMAP_LOG_CAP 128

static pthread_mutex_t g_unmap_mtx = PTHREAD_MUTEX_INITIALIZER;
static unmap_record_t g_unmap_log[UNMAP_LOG_CAP];
static uint32_t g_unmap_count = 0;

static void unmap_log_reset(void)
{
    pthread_mutex_lock(&g_unmap_mtx);
    g_unmap_count = 0;
    pthread_mutex_unlock(&g_unmap_mtx);
}

static int unmap_log_has(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    int found = 0;
    pthread_mutex_lock(&g_unmap_mtx);
    for (uint32_t i = 0; i < g_unmap_count && i < UNMAP_LOG_CAP; i++)
    {
        if (g_unmap_log[i].dir_phys == dir_phys &&
            g_unmap_log[i].vaddr == vaddr &&
            g_unmap_log[i].len == len)
        {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_unmap_mtx);
    return found;
}

static uint32_t unmap_log_count(void)
{
    pthread_mutex_lock(&g_unmap_mtx);
    uint32_t c = g_unmap_count;
    pthread_mutex_unlock(&g_unmap_mtx);
    return c;
}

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
    pthread_mutex_lock(&g_unmap_mtx);
    if (g_unmap_count < UNMAP_LOG_CAP)
    {
        g_unmap_log[g_unmap_count].dir_phys = dir_phys;
        g_unmap_log[g_unmap_count].vaddr = vaddr;
        g_unmap_log[g_unmap_count].len = len;
    }
    g_unmap_count++;
    pthread_mutex_unlock(&g_unmap_mtx);
}

int copy_from_user(void *dest, const void *src, size_t n)
{
    if (!dest || !src)
        return -EFAULT;
    memcpy(dest, src, n);
    return 0;
}

int copy_to_user(void *dest, const void *src, size_t n)
{
    if (!dest || !src)
        return -EFAULT;
    memcpy(dest, src, n);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Arch hardware IRQ line tracking                                     */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_irq_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_irq_hw_enabled[32];
static int g_irq_enable_calls[32];
static int g_irq_disable_calls[32];

static void irq_hw_reset(void)
{
    pthread_mutex_lock(&g_irq_mtx);
    memset(g_irq_hw_enabled, 0, sizeof(g_irq_hw_enabled));
    memset(g_irq_enable_calls, 0, sizeof(g_irq_enable_calls));
    memset(g_irq_disable_calls, 0, sizeof(g_irq_disable_calls));
    pthread_mutex_unlock(&g_irq_mtx);
}

static int irq_hw_is_enabled(uint32_t irq)
{
    if (irq >= 32)
        return 0;
    pthread_mutex_lock(&g_irq_mtx);
    int v = g_irq_hw_enabled[irq];
    pthread_mutex_unlock(&g_irq_mtx);
    return v;
}

void arch_device_irq_enable(uint32_t irq)
{
    if (irq >= 32)
        return;
    pthread_mutex_lock(&g_irq_mtx);
    g_irq_hw_enabled[irq] = 1;
    g_irq_enable_calls[irq]++;
    pthread_mutex_unlock(&g_irq_mtx);
}

void arch_device_irq_disable(uint32_t irq)
{
    if (irq >= 32)
        return;
    pthread_mutex_lock(&g_irq_mtx);
    g_irq_hw_enabled[irq] = 0;
    g_irq_disable_calls[irq]++;
    pthread_mutex_unlock(&g_irq_mtx);
}

/* ------------------------------------------------------------------ */
/* Real multi-threaded pthread scheduler (IPC v2 + IRQ wait queues)    */
/* ------------------------------------------------------------------ */

typedef struct host_task
{
    sched_task_t      task;
    pthread_cond_t    cond;
    int               has_deadline;
    struct timespec   deadline;
    struct host_task *next;
} host_task_t;

static pthread_mutex_t sched_mtx = PTHREAD_MUTEX_INITIALIZER;
static host_task_t *host_task_list = NULL;
static uint32_t next_tid_counter = 100;
static _Thread_local host_task_t *tls_host_task = NULL;

static process_t *host_proc_create(uint32_t uid)
{
    process_t *p = calloc(1, sizeof(*p));
    if (!p)
        abort();
    p->pid = __atomic_add_fetch(&next_tid_counter, 1, __ATOMIC_RELAXED);
    p->cred = cred_alloc_initial();
    if (!p->cred)
        abort();
    p->cred->uid = p->cred->euid = p->cred->suid = uid;
    if (uid == 0)
        cred_set_caps(p->cred, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, 0);
    p->cred_lock = (spinlock_t)SPINLOCK_INIT;
    p->refcount = 1;
    p->page_dir = (phys_addr_t)(0x10000ULL + (uint64_t)p->pid * 0x1000ULL);
    p->fd_lock = (spinlock_t)SPINLOCK_INIT;
    p->mm_lock = (spinlock_t)SPINLOCK_INIT;
    p->objects = calloc(1, sizeof(object_handle_table_t));
    if (!p->objects)
        abort();
    object_handle_table_init(p->objects);
    return p;
}

static void host_proc_destroy(process_t *p)
{
    if (!p)
        return;
    p->has_exited = 1;
    /* Exact real kernel process_free() order: release mappings BEFORE handles. */
    process_release_mappings(p, p->page_dir);
    if (p->objects)
    {
        object_handle_table_destroy(p->objects);
        free(p->objects);
        p->objects = NULL;
    }
    cred_put(p->cred);
    p->cred = NULL;
    free(p);
}

static host_task_t *host_task_attach(process_t *proc)
{
    host_task_t *ht = calloc(1, sizeof(*ht));
    if (!ht)
        abort();

    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, HOST_CLOCK_MONOTONIC);
    pthread_cond_init(&ht->cond, &attr);
    pthread_condattr_destroy(&attr);

    ht->task.pid = __atomic_add_fetch(&next_tid_counter, 1, __ATOMIC_RELAXED);
    ht->task.proc = proc;
    ht->task.state = TASK_RUNNING;

    pthread_mutex_lock(&sched_mtx);
    ht->next = host_task_list;
    host_task_list = ht;
    pthread_mutex_unlock(&sched_mtx);

    tls_host_task = ht;
    return ht;
}

static void host_task_detach(host_task_t *ht)
{
    if (!ht)
        return;

    ipc_abort_pending_reply(&ht->task);

    pthread_mutex_lock(&sched_mtx);
    host_task_t **pp = &host_task_list;
    while (*pp && *pp != ht)
        pp = &(*pp)->next;
    if (*pp)
        *pp = ht->next;
    pthread_mutex_unlock(&sched_mtx);

    if (tls_host_task == ht)
        tls_host_task = NULL;

    pthread_cond_destroy(&ht->cond);
    free(ht);
}

sched_task_t *sched_get_current(void)
{
    return tls_host_task ? &tls_host_task->task : NULL;
}

task_t *task_get_current(void)
{
    return sched_get_current();
}

process_t *current_proc(void)
{
    return tls_host_task ? tls_host_task->task.proc : NULL;
}

phys_addr_t paging_current_dir_phys(void)
{
    process_t *p = current_proc();
    return (p && p->page_dir) ? p->page_dir : 0x1000u;
}

void sched_schedule(void)
{
    sched_yield();
}

static void wq_append_locked(wait_queue_t *wq, sched_task_t *t)
{
    t->wait_next = NULL;
    t->wait_queue = wq;
    if (wq->tail)
        wq->tail->wait_next = t;
    else
        wq->head = t;
    wq->tail = t;
}

static void wq_remove_locked(wait_queue_t *wq, sched_task_t *t)
{
    sched_task_t **pp = &wq->head;
    sched_task_t *prev = NULL;

    while (*pp && *pp != t)
    {
        prev = *pp;
        pp = &(*pp)->wait_next;
    }
    if (!*pp)
        return;
    *pp = t->wait_next;
    if (wq->tail == t)
        wq->tail = prev;
    t->wait_next = NULL;
    t->wait_queue = NULL;
}

static void set_deadline_ticks(host_task_t *ht, uint32_t ticks)
{
    struct timespec now;
    clock_gettime(HOST_CLOCK_MONOTONIC, &now);
    uint64_t add_ns = (uint64_t)ticks * (uint64_t)MUPIX_TICK_NS;
    uint64_t ns = (uint64_t)now.tv_nsec + add_ns;
    ht->deadline.tv_sec = now.tv_sec + (time_t)(ns / 1000000000ULL);
    ht->deadline.tv_nsec = (long)(ns % 1000000000ULL);
    ht->has_deadline = 1;
}

int sched_ipc_block_prepare(wait_queue_t *wq, struct ipc_wait *wait,
                            int has_timeout, uint32_t ticks)
{
    host_task_t *ht = tls_host_task;
    if (!ht || !wq || !wait)
        return -EINVAL;

    pthread_mutex_lock(&sched_mtx);
    if (ht->task.exit_requested)
    {
        ht->task.ipc_wait_active = NULL;
        ht->task.ipc_cancel_pending = 0;
        pthread_mutex_unlock(&sched_mtx);
        return -EINTR;
    }
    if (ht->task.ipc_cancel_pending)
    {
        ht->task.ipc_wait_active = NULL;
        ht->task.ipc_cancel_pending = 0;
        pthread_mutex_unlock(&sched_mtx);
        return -ECANCELED;
    }

    ht->task.ipc_wait_active = wait;
    ht->task.ipc_status = 0;
    ht->task.state = TASK_BLOCKED;
    wq_append_locked(wq, &ht->task);

    if (has_timeout)
        set_deadline_ticks(ht, ticks);
    else
        ht->has_deadline = 0;

    pthread_mutex_unlock(&sched_mtx);
    return 0;
}

void sched_ipc_block_clear(void)
{
    host_task_t *ht = tls_host_task;
    if (!ht)
        return;

    pthread_mutex_lock(&sched_mtx);
    ht->task.ipc_wait_active = NULL;
    ht->task.ipc_cancel_pending = 0;
    ht->has_deadline = 0;
    pthread_mutex_unlock(&sched_mtx);
}

void sched_block_prepare(wait_queue_t *wq)
{
    host_task_t *ht = tls_host_task;
    if (!ht || !wq)
        return;
    pthread_mutex_lock(&sched_mtx);
    ht->task.ipc_status = 0;
    ht->task.state = TASK_BLOCKED;
    ht->has_deadline = 0;
    wq_append_locked(wq, &ht->task);
    pthread_mutex_unlock(&sched_mtx);
}

void sched_block_timeout(wait_queue_t *wq, uint32_t ticks)
{
    host_task_t *ht = tls_host_task;
    if (!ht || !wq)
        return;
    pthread_mutex_lock(&sched_mtx);
    ht->task.ipc_status = 0;
    ht->task.state = TASK_BLOCKED;
    set_deadline_ticks(ht, ticks);
    wq_append_locked(wq, &ht->task);
    pthread_mutex_unlock(&sched_mtx);
}

int sched_block_finish(void)
{
    host_task_t *ht = tls_host_task;
    if (!ht)
        return -1;

    pthread_mutex_lock(&sched_mtx);
    while (ht->task.state == TASK_BLOCKED)
    {
        if (ht->has_deadline)
        {
            int rc = pthread_cond_timedwait(&ht->cond, &sched_mtx,
                                            &ht->deadline);
            if (rc != 0 && ht->task.state == TASK_BLOCKED)
            {
                if (ht->task.wait_queue)
                    wq_remove_locked(ht->task.wait_queue, &ht->task);
                ht->task.ipc_status = (uint32_t)(-ETIMEDOUT);
                ht->task.state = TASK_READY;
                break;
            }
        }
        else
        {
            pthread_cond_wait(&ht->cond, &sched_mtx);
        }
    }
    ht->task.state = TASK_RUNNING;
    ht->has_deadline = 0;
    int status = (int)ht->task.ipc_status;
    pthread_mutex_unlock(&sched_mtx);
    return status;
}

sched_task_t *sched_wq_pop(wait_queue_t *wq)
{
    pthread_mutex_lock(&sched_mtx);
    sched_task_t *t = wq->head;
    if (t)
        wq_remove_locked(wq, t);
    pthread_mutex_unlock(&sched_mtx);
    return t;
}

void sched_wq_append(wait_queue_t *wq, sched_task_t *t)
{
    pthread_mutex_lock(&sched_mtx);
    wq_append_locked(wq, t);
    pthread_mutex_unlock(&sched_mtx);
}

void sched_wake(sched_task_t *t, int status)
{
    if (!t)
        return;
    host_task_t *ht = (host_task_t *)t;
    pthread_mutex_lock(&sched_mtx);
    t->ipc_status = (uint32_t)status;
    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;
    pthread_cond_signal(&ht->cond);
    pthread_mutex_unlock(&sched_mtx);
}

int sched_wq_remove_wake(wait_queue_t *wq, sched_task_t *t, int status)
{
    if (!wq || !t)
        return -1;
    host_task_t *ht = (host_task_t *)t;
    pthread_mutex_lock(&sched_mtx);
    if (t->wait_queue != wq)
    {
        pthread_mutex_unlock(&sched_mtx);
        return -1;
    }
    wq_remove_locked(wq, t);
    t->ipc_status = (uint32_t)status;
    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;
    pthread_cond_signal(&ht->cond);
    pthread_mutex_unlock(&sched_mtx);
    return 0;
}

int sched_wq_reply_wake(wait_queue_t *wq, sched_task_t *target,
                        uint32_t target_tid, const uintptr_t words[4],
                        int status)
{
    pthread_mutex_lock(&sched_mtx);
    sched_task_t *found = NULL;
    for (sched_task_t *it = wq->head; it; it = it->wait_next)
    {
        if (it == target && it->pid == target_tid)
        {
            found = it;
            break;
        }
    }
    if (!found)
    {
        pthread_mutex_unlock(&sched_mtx);
        return -1;
    }
    if (words)
    {
        for (int i = 0; i < 4; i++)
            found->ipc_msg[i] = words[i];
    }
    wq_remove_locked(wq, found);
    found->ipc_status = (uint32_t)status;
    if (found->state == TASK_BLOCKED)
        found->state = TASK_READY;
    pthread_cond_signal(&((host_task_t *)found)->cond);
    pthread_mutex_unlock(&sched_mtx);
    return 0;
}

int sched_ipc_cancel(uint32_t target_tid)
{
    host_task_t *self_ht = tls_host_task;
    if (!self_ht || !self_ht->task.proc)
        return -ESRCH;
    if (target_tid == 0)
        return -EINVAL;

    pthread_mutex_lock(&sched_mtx);
    host_task_t *target = NULL;
    for (host_task_t *it = host_task_list; it; it = it->next)
    {
        if (it->task.pid == target_tid)
        {
            target = it;
            break;
        }
    }
    if (!target || target->task.state == TASK_ZOMBIE)
    {
        pthread_mutex_unlock(&sched_mtx);
        return -ESRCH;
    }
    if (target->task.ipc_wait_active != NULL)
    {
        if (target->task.state == TASK_BLOCKED && target->task.wait_queue)
        {
            wq_remove_locked(target->task.wait_queue, &target->task);
            target->task.ipc_status = (uint32_t)(-ECANCELED);
            target->task.state = TASK_READY;
            pthread_cond_signal(&target->cond);
        }
        else
        {
            target->task.ipc_cancel_pending = 1;
        }
    }
    pthread_mutex_unlock(&sched_mtx);
    return 0;
}

/* ------------------------------------------------------------------ */
/* FD bridge backed by the REAL object_handle_table_t                  */
/* ------------------------------------------------------------------ */

static int fd_in_range(int fd)
{
    return fd >= 0 && fd < FD_MAX;
}

static int fd_slot_alloc_locked(const process_t *proc)
{
    for (int i = 0; i < FD_MAX; i++)
    {
        if (proc->fd_map[i] == OBJECT_HANDLE_INVALID)
            return i;
    }
    return -1;
}

int fd_get_object_err(int fd, uint32_t access, object_header_t **out)
{
    task_t *task = task_get_current();
    object_header_t *obj = NULL;
    uint32_t granted = 0;
    uint32_t irq;
    int rc;

    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!task || !task->proc || !fd_in_range(fd))
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    if (!task->proc->objects ||
        task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }
    rc = object_handle_lookup(task->proc->objects, task->proc->fd_map[fd],
                              &obj, &granted);
    if (rc != OBJ_OK || !obj)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }
    if ((access & ~granted) != 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EACCES;
    }
    object_reference(obj);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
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

int fd_install_object_for_task(struct sched_task *target,
                               object_header_t *object,
                               uint32_t granted_access)
{
    handle_t handle;
    uint32_t irq;
    int fd, rc;

    if (!target || !target->proc || !object)
        return -EINVAL;

    spin_lock_irqsave(&target->proc->fd_lock, &irq);
    if (!target->proc->objects)
    {
        spin_unlock_irqrestore(&target->proc->fd_lock, irq);
        return -EBADF;
    }
    fd = fd_slot_alloc_locked(target->proc);
    if (fd < 0)
    {
        spin_unlock_irqrestore(&target->proc->fd_lock, irq);
        return -EMFILE;
    }
    rc = object_handle_insert_granted(target->proc->objects, object,
                                      granted_access, &handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&target->proc->fd_lock, irq);
        return (rc == OBJ_ERR_NO_MEMORY) ? -EMFILE : errno_from_object(rc);
    }
    target->proc->fd_map[fd] = handle;
    spin_unlock_irqrestore(&target->proc->fd_lock, irq);
    return fd;
}

int fd_install_object(object_header_t *object, uint32_t granted_access)
{
    return fd_install_object_for_task(task_get_current(), object,
                                      granted_access);
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    task_t *task = task_get_current();
    handle_t handle = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;
    uint32_t irq;
    int fd, rc;

    if (!dir || !name || !task || !task->proc)
        return -EBADF;
    if (access == 0)
        return -EACCES;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    if (!task->proc->objects)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }
    fd = fd_slot_alloc_locked(task->proc);
    if (fd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }
    rc = object_open(dir, name, access, task->proc->cred, task->proc->objects,
                     &handle, &granted);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return errno_from_object(rc);
    }
    task->proc->fd_map[fd] = handle;
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    (void)granted;
    return fd;
}

int fd_close_for_task(struct sched_task *target, int fd)
{
    object_header_t *object = NULL;
    uint32_t granted = 0;
    handle_t handle;
    uint32_t irq;
    int rc;

    if (!target || !target->proc || !fd_in_range(fd))
        return -EBADF;

    spin_lock_irqsave(&target->proc->fd_lock, &irq);
    handle = target->proc->fd_map[fd];
    if (handle == OBJECT_HANDLE_INVALID || !target->proc->objects)
    {
        spin_unlock_irqrestore(&target->proc->fd_lock, irq);
        return -EBADF;
    }
    rc = object_close_detach(target->proc->objects, handle, &object, &granted);
    if (rc == OBJ_OK)
        target->proc->fd_map[fd] = OBJECT_HANDLE_INVALID;
    spin_unlock_irqrestore(&target->proc->fd_lock, irq);

    if (rc == OBJ_OK)
        object_close_finish(object, granted);
    return errno_from_object(rc);
}

int fd_close(int fd)
{
    return fd_close_for_task(task_get_current(), fd);
}

int fd_resolve_for_transfer(struct sched_task *sender, int cap_fd,
                            uint32_t req_rights,
                            object_header_t **out_obj,
                            uint32_t *out_rights)
{
    object_header_t *obj = NULL;
    uint32_t granted = 0;
    uint32_t effective;
    uint32_t irq;
    int rc;

    if (!out_obj || !out_rights)
        return -EINVAL;
    *out_obj = NULL;
    *out_rights = 0;

    if (cap_fd == -1)
        return 0;
    if (!sender || !sender->proc || !fd_in_range(cap_fd))
        return -EBADF;

    spin_lock_irqsave(&sender->proc->fd_lock, &irq);
    if (!sender->proc->objects ||
        sender->proc->fd_map[cap_fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&sender->proc->fd_lock, irq);
        return -EBADF;
    }
    rc = object_handle_lookup(sender->proc->objects,
                              sender->proc->fd_map[cap_fd], &obj, &granted);
    if (rc != OBJ_OK || !obj)
    {
        spin_unlock_irqrestore(&sender->proc->fd_lock, irq);
        return -EBADF;
    }
    if ((granted & OBJECT_ACCESS_TRANSFER) == 0)
    {
        spin_unlock_irqrestore(&sender->proc->fd_lock, irq);
        return -EACCES;
    }
    if (req_rights == FD_TRANSFER_RIGHTS_SAME)
    {
        effective = granted;
    }
    else
    {
        if ((req_rights & ~granted) != 0)
        {
            spin_unlock_irqrestore(&sender->proc->fd_lock, irq);
            return -EACCES;
        }
        effective = req_rights;
    }
    object_reference(obj);
    spin_unlock_irqrestore(&sender->proc->fd_lock, irq);

    *out_obj = obj;
    *out_rights = effective;
    return 0;
}

int fd_capability_transfer(struct sched_task *sender, int cap_fd,
                           struct sched_task *receiver, int *out_fd)
{
    object_header_t *obj = NULL;
    uint32_t rights = 0;
    int rc;

    if (!out_fd)
        return -EINVAL;
    if (cap_fd == -1)
    {
        *out_fd = -1;
        return 0;
    }
    rc = fd_resolve_for_transfer(sender, cap_fd, FD_TRANSFER_RIGHTS_SAME,
                                 &obj, &rights);
    if (rc < 0)
        return -1;
    int newfd = fd_install_object_for_task(receiver, obj, rights);
    if (newfd < 0)
    {
        object_dereference(obj);
        return -1;
    }
    *out_fd = newfd;
    return 0;
}

static int host_transfer_fd(process_t *src, int src_fd, process_t *dst,
                            uint32_t restrict_mask)
{
    object_header_t *obj = NULL;
    uint32_t granted = 0;
    uint32_t irq;
    int rc;

    spin_lock_irqsave(&src->fd_lock, &irq);
    if (!src->objects || !fd_in_range(src_fd) ||
        src->fd_map[src_fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&src->fd_lock, irq);
        return -EBADF;
    }
    rc = object_handle_lookup(src->objects, src->fd_map[src_fd], &obj, &granted);
    if (rc != OBJ_OK || !obj)
    {
        spin_unlock_irqrestore(&src->fd_lock, irq);
        return -EBADF;
    }
    object_reference(obj);
    spin_unlock_irqrestore(&src->fd_lock, irq);

    sched_task_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.proc = dst;
    int new_fd = fd_install_object_for_task(&tmp, obj, granted & restrict_mask);
    if (new_fd < 0)
        object_dereference(obj);
    return new_fd;
}

static void unregister_all_devices(void)
{
    mupix_device_info_t snap[DEVICE_MAX];
    int n = device_list(snap, DEVICE_MAX, NULL);
    for (int i = 0; i < n; i++)
        (void)device_unregister(snap[i].dev_id, snap[i].dev_gen);
}

/* ------------------------------------------------------------------ */
/* Simulated VirtIO-MMIO v2 Disk Hardware (with real IRQ dispatch)     */
/* ------------------------------------------------------------------ */

#define SIM_MAX_DISKS      8
#define SIM_DISK_SECTORS   64u
#define SIM_DISK_BYTES     (SIM_DISK_SECTORS * 512u)

typedef struct sim_vblk_hw
{
    int             in_use;
    uint64_t        mmio_base;
    uint32_t        mmio_size;
    uint32_t        irq;
    uint8_t         mmio_regs[4096];
    uint8_t         storage[SIM_DISK_BYTES];

    uint32_t        dev_feat_sel;
    uint32_t        features_lo;
    uint32_t        features_hi;
    uint16_t        qsize_max;
    uint16_t        qsize_sel;
    uint32_t        queue_sel;
    uint32_t        queue_ready;
    uint64_t        desc_pa;
    uint64_t        avail_pa;
    uint64_t        used_pa;
    uint16_t        last_avail;
    uint8_t         status;
    uint32_t        isr;

    uint32_t        read_count;
    uint32_t        write_count;
    uint32_t        reset_count;
    uint32_t        mmio_touches_after_unmap;
    pthread_mutex_t lock;
} sim_vblk_hw_t;

static sim_vblk_hw_t g_hw[SIM_MAX_DISKS];
static pthread_mutex_t g_hw_tbl_mtx = PTHREAD_MUTEX_INITIALIZER;

static void hw_write_u32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off + 0] = (uint8_t)(v & 0xFFu);
    buf[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    buf[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    buf[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void hw_reset_all(void)
{
    pthread_mutex_lock(&g_hw_tbl_mtx);
    for (int i = 0; i < SIM_MAX_DISKS; i++)
    {
        if (g_hw[i].in_use)
            pthread_mutex_destroy(&g_hw[i].lock);
        memset(&g_hw[i], 0, sizeof(g_hw[i]));
    }
    pthread_mutex_unlock(&g_hw_tbl_mtx);
}

static sim_vblk_hw_t *hw_alloc(uint64_t mmio_base, uint32_t irq)
{
    pthread_mutex_lock(&g_hw_tbl_mtx);
    sim_vblk_hw_t *h = NULL;
    for (int i = 0; i < SIM_MAX_DISKS; i++)
    {
        if (!g_hw[i].in_use)
        {
            h = &g_hw[i];
            memset(h, 0, sizeof(*h));
            h->in_use = 1;
            pthread_mutex_init(&h->lock, NULL);
            h->mmio_base = mmio_base;
            h->mmio_size = 0x1000u;
            h->irq = irq;
            h->qsize_max = 16u;
            h->features_lo = 0u;
            h->features_hi = 1u; /* VIRTIO_F_VERSION_1 */
            hw_write_u32_le(h->mmio_regs, 0x000, 0x74726976u); /* "virt" */
            hw_write_u32_le(h->mmio_regs, 0x004, 2u);          /* version 2 */
            hw_write_u32_le(h->mmio_regs, 0x008, 2u);          /* block */
            hw_write_u32_le(h->mmio_regs, 0x00C, 0x554D4551u); /* QEMU */
            hw_write_u32_le(h->mmio_regs, 0x010, h->features_lo);
            hw_write_u32_le(h->mmio_regs, 0x034, h->qsize_max);
            hw_write_u32_le(h->mmio_regs, 0x100, SIM_DISK_SECTORS);
            hw_write_u32_le(h->mmio_regs, 0x104, 0u);
            break;
        }
    }
    pthread_mutex_unlock(&g_hw_tbl_mtx);
    return h;
}

static sim_vblk_hw_t *hw_find_mmio(uint64_t mmio_base)
{
    pthread_mutex_lock(&g_hw_tbl_mtx);
    sim_vblk_hw_t *found = NULL;
    for (int i = 0; i < SIM_MAX_DISKS; i++)
    {
        if (g_hw[i].in_use && g_hw[i].mmio_base == mmio_base)
        {
            found = &g_hw[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_hw_tbl_mtx);
    return found;
}

static void hw_process_queue_locked(sim_vblk_hw_t *h)
{
    if (!h->queue_ready || !h->desc_pa || !h->avail_pa || !h->used_pa)
        return;

    vblk_virtq_desc_t *desc =
        (vblk_virtq_desc_t *)test_phys_to_virt((phys_addr_t)h->desc_pa);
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
        uint8_t st_byte = 1u;
        uint32_t written = 1u;

        if (head < h->qsize_sel && (desc[head].flags & 1u))
        {
            const vblk_req_hdr_t *hdr =
                (const vblk_req_hdr_t *)test_phys_to_virt((phys_addr_t)desc[head].addr);
            const uint16_t d1 = desc[head].next;
            if (hdr && d1 < h->qsize_sel)
            {
                if (hdr->type == 4u) /* FLUSH */
                {
                    uint8_t *st = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d1].addr);
                    if (st)
                    {
                        st_byte = 0u;
                        *st = 0u;
                    }
                }
                else if ((desc[d1].flags & 1u) && desc[d1].next < h->qsize_sel)
                {
                    const uint16_t d2 = desc[d1].next;
                    uint8_t *data = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d1].addr);
                    uint8_t *st = (uint8_t *)test_phys_to_virt((phys_addr_t)desc[d2].addr);
                    const uint32_t len = desc[d1].len;
                    const uint64_t boff = hdr->sector * 512ULL;

                    if (data && st && (len & 511u) == 0 &&
                        boff <= SIM_DISK_BYTES && len <= SIM_DISK_BYTES - boff)
                    {
                        if (hdr->type == 0u) /* READ */
                        {
                            memcpy(data, h->storage + boff, len);
                            st_byte = 0u;
                            written = len + 1u;
                            h->read_count++;
                        }
                        else if (hdr->type == 1u) /* WRITE */
                        {
                            memcpy(h->storage + boff, data, len);
                            st_byte = 0u;
                            h->write_count++;
                        }
                        *st = st_byte;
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
    }
}

static void hw_on_mmio_write(sim_vblk_hw_t *h, size_t off, uint32_t val)
{
    uint32_t fire_irq = 0;

    pthread_mutex_lock(&h->lock);
    switch (off)
    {
    case 0x014:
        h->dev_feat_sel = val;
        hw_write_u32_le(h->mmio_regs, 0x010,
                        val == 0 ? h->features_lo : h->features_hi);
        break;
    case 0x030:
        h->queue_sel = val;
        hw_write_u32_le(h->mmio_regs, 0x034, val == 0 ? h->qsize_max : 0u);
        break;
    case 0x038: h->qsize_sel = (uint16_t)val; break;
    case 0x044: h->queue_ready = val; h->last_avail = 0; break;
    case 0x050:
        hw_process_queue_locked(h);
        hw_write_u32_le(h->mmio_regs, 0x060, h->isr);
        fire_irq = h->irq;
        break;
    case 0x064:
        h->isr &= ~val;
        hw_write_u32_le(h->mmio_regs, 0x060, h->isr);
        break;
    case 0x070:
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
        hw_write_u32_le(h->mmio_regs, 0x070, h->status);
        break;
    case 0x080: h->desc_pa = (h->desc_pa & 0xFFFFFFFF00000000ULL) | val; break;
    case 0x084: h->desc_pa = (h->desc_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); break;
    case 0x090: h->avail_pa = (h->avail_pa & 0xFFFFFFFF00000000ULL) | val; break;
    case 0x094: h->avail_pa = (h->avail_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); break;
    case 0x0A0: h->used_pa = (h->used_pa & 0xFFFFFFFF00000000ULL) | val; break;
    case 0x0A4: h->used_pa = (h->used_pa & 0xFFFFFFFFULL) | ((uint64_t)val << 32); break;
    default: break;
    }
    pthread_mutex_unlock(&h->lock);

    if (fire_irq)
        device_irq_dispatch(fire_irq);
}

/* ------------------------------------------------------------------ */
/* SDK syscall shims (wired directly to real kernel device.c/shmem.c)  */
/* ------------------------------------------------------------------ */

static int set_host_rc(int rc)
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
    return set_host_rc(device_get_info(dev_fd, out));
}

int sdk_mmio_map(int dev_fd, void *vaddr)
{
    return set_host_rc(device_mmio_map(dev_fd, (uintptr_t)vaddr));
}

int sdk_device_mmio_unmap(int dev_fd, void *vaddr)
{
    return set_host_rc(device_mmio_unmap(dev_fd, (uintptr_t)vaddr));
}

int sdk_io_in(int dev_fd, uint32_t port, uint32_t width)
{
    return set_host_rc(device_io_in(dev_fd, port, width));
}

int sdk_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    return set_host_rc(device_io_out(dev_fd, port, value, width));
}

int sdk_device_dma_alloc(int dev_fd, size_t size, uint32_t flags)
{
    return set_host_rc(device_dma_alloc(dev_fd, size, flags));
}

int sdk_device_dma_quiesce(int dev_fd)
{
    return set_host_rc(device_dma_quiesce(dev_fd));
}

static _Thread_local phys_addr_t g_tls_last_dma_pa = 0;

uintptr_t sdk_dma_phys(int fd)
{
    phys_addr_t pa = 0;
    int rc = dma_phys(fd, &pa);
    if (rc < 0)
    {
        HOST_ERRNO = -rc;
        return (uintptr_t)-1;
    }
    g_tls_last_dma_pa = pa;
    return (uintptr_t)pa;
}

int sdk_shm_map(int fd, void *vaddr, uint32_t flags)
{
    return set_host_rc(shm_map(fd, (uintptr_t)vaddr, flags));
}

int sdk_shm_unmap(void *vaddr)
{
    return set_host_rc(shm_unmap((uintptr_t)vaddr));
}

int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    return set_host_rc(device_irq_wait(dev_fd, timeout_ms, count_out));
}

int sdk_device_irq_ack(int dev_fd)
{
    return set_host_rc(device_irq_ack(dev_fd));
}

int sdk_device_release(int dev_fd)
{
    return set_host_rc(device_release(dev_fd));
}

int sdk_service_open(const char *name, unsigned int access)
{
    return set_host_rc(host_open(name, access));
}

int sdk_ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    return set_host_rc(ipc_call_v2(ep_fd, msg));
}

int sdk_close(int fd)
{
    return set_host_rc(fd_close(fd));
}

static volatile int g_stop_pipe_flags[64];

ssize_t sdk_read(int fd, void *buf, size_t count)
{
    if (fd >= 1000 && fd < 1064 && count > 0)
    {
        if (__atomic_load_n(&g_stop_pipe_flags[fd - 1000], __ATOMIC_ACQUIRE))
        {
            *(uint8_t *)buf = 'S';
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
        phys_addr_t pa = g_tls_last_dma_pa;
        g_tls_last_dma_pa = 0;
        void *va = test_phys_to_virt(pa);
        if (va)
            return va;
    }
    static uint64_t next_va = 0x20000000ULL;
    const size_t aligned = (len + 4095u) & ~(size_t)4095u;
    uint64_t va = __atomic_fetch_add(&next_va, aligned + 4096u, __ATOMIC_RELAXED);
    return (void *)(uintptr_t)va;
}

int sdk_munmap(void *addr, size_t len)
{
    (void)addr; (void)len;
    return 0;
}

/* Override driver_sdk MMIO accessors to route to our simulated VirtIO HW AND
 * verify that the calling process STILL has a live VMA_KIND_DEVICE mapping! */
static int proc_has_device_vma(process_t *p, uintptr_t vaddr)
{
    if (!p)
        return 0;
    int ok = 0;
    spin_lock(&p->mm_lock);
    for (vma_t *n = p->vmas; n; n = n->next)
    {
        if (n->kind == VMA_KIND_DEVICE && vaddr >= n->start && vaddr < n->end)
        {
            ok = 1;
            break;
        }
    }
    spin_unlock(&p->mm_lock);
    return ok;
}

int mupix_drv_mmio_read8(const mupix_drv_ctx_t *ctx, size_t off, uint8_t *out)
{
    if (!ctx || !ctx->mmio_mapped || !out || off >= ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
    {
        sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
        if (h)
            __atomic_add_fetch(&h->mmio_touches_after_unmap, 1, __ATOMIC_RELAXED);
        return -1;
    }
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    pthread_mutex_lock(&h->lock);
    *out = h->mmio_regs[off];
    pthread_mutex_unlock(&h->lock);
    return 0;
}

int mupix_drv_mmio_read16(const mupix_drv_ctx_t *ctx, size_t off, uint16_t *out)
{
    if (!ctx || !ctx->mmio_mapped || !out || off + 2 > ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
        return -1;
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    pthread_mutex_lock(&h->lock);
    *out = (uint16_t)h->mmio_regs[off] | ((uint16_t)h->mmio_regs[off + 1] << 8);
    pthread_mutex_unlock(&h->lock);
    return 0;
}

int mupix_drv_mmio_read32(const mupix_drv_ctx_t *ctx, size_t off, uint32_t *out)
{
    if (!ctx || !ctx->mmio_mapped || !out || off + 4 > ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
        return -1;
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    pthread_mutex_lock(&h->lock);
    *out = (uint32_t)h->mmio_regs[off] |
           ((uint32_t)h->mmio_regs[off + 1] << 8) |
           ((uint32_t)h->mmio_regs[off + 2] << 16) |
           ((uint32_t)h->mmio_regs[off + 3] << 24);
    pthread_mutex_unlock(&h->lock);
    return 0;
}

int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t off, uint8_t val)
{
    if (!ctx || !ctx->mmio_mapped || off >= ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
    {
        sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
        if (h)
            __atomic_add_fetch(&h->mmio_touches_after_unmap, 1, __ATOMIC_RELAXED);
        return -1;
    }
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    hw_on_mmio_write(h, off, val);
    return 0;
}

int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t off, uint16_t val)
{
    if (!ctx || !ctx->mmio_mapped || off + 2 > ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
        return -1;
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    hw_on_mmio_write(h, off, val);
    return 0;
}

int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t off, uint32_t val)
{
    if (!ctx || !ctx->mmio_mapped || off + 4 > ctx->info.mmio_size)
        return -1;
    if (!proc_has_device_vma(current_proc(), (uintptr_t)ctx->mmio_map_base))
    {
        sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
        if (h)
            __atomic_add_fetch(&h->mmio_touches_after_unmap, 1, __ATOMIC_RELAXED);
        return -1;
    }
    sim_vblk_hw_t *h = hw_find_mmio(ctx->info.mmio_base);
    if (!h)
        return -1;
    hw_on_mmio_write(h, off, val);
    return 0;
}

/* ================================================================== */
/* TEST 1: Cross-Process MMIO Revocation, Close-Cleanup & TOCTOU       */
/* ================================================================== */

typedef struct toctou_ctx
{
    process_t        *drv_proc;
    process_t        *mgr_proc;
    uint32_t          dev_id;
    uint32_t          dev_gen;
    int               claim_fd;
    pthread_barrier_t barrier;
    int               map_rc;
} toctou_ctx_t;

static void *toctou_mapper_thread(void *arg)
{
    toctou_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->drv_proc);
    pthread_barrier_wait(&c->barrier);
    c->map_rc = device_mmio_map(c->claim_fd, DEVICE_MMIO_AREA_BASE);
    host_task_detach(ht);
    return NULL;
}

static void *toctou_revoker_thread(void *arg)
{
    toctou_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->mgr_proc);
    pthread_barrier_wait(&c->barrier);
    (void)device_revoke(c->dev_id, c->dev_gen);
    host_task_detach(ht);
    return NULL;
}

static void test_cross_process_mmio_revocation_and_toctou(void)
{
    TEST_BEGIN("Cross-process MMIO VMA revocation, close-cleanup & 200x TOCTOU stress");

    pmm_reset();
    hw_reset_all();
    irq_hw_reset();
    unmap_log_reset();
    object_init();
    host_registry_sweep();
    device_init();
    unregister_all_devices();

    process_t *p_mgr = host_proc_create(0);
    process_t *p_drv1 = host_proc_create(0);
    process_t *p_drv2 = host_proc_create(0);
    process_t *p_drv3 = host_proc_create(0);
    host_task_t *t_mgr = host_task_attach(p_mgr);

    sim_vblk_hw_t *hw = hw_alloc(0x41000000ULL, 9u);
    TEST_ASSERT(hw != NULL, "alloc hw for MMIO revoke tests");

    device_desc_t desc = {
        .name = "mmio-rev0",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u,
        .device_id = 2u,
        .bus_addr = 0x41000000ULL,
        .mmio_base = 0x41000000u,
        .mmio_size = 0x1000u,
        .irq = 9u,
    };
    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&desc, &dev_id, &dev_gen), 0,
                   "register mmio-rev0");

    /* --- 1a: External device_revoke() unmaps p_drv1's MMIO VMA on p_drv1->page_dir --- */
    host_task_t *t_drv1 = host_task_attach(p_drv1);
    int fd1 = device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(fd1 >= 0, "p_drv1 claims mmio-rev0");
    TEST_ASSERT_EQ(device_mmio_map(fd1, DEVICE_MMIO_AREA_BASE), 0,
                   "p_drv1 maps MMIO");
    TEST_ASSERT(p_drv1->vmas != NULL, "p_drv1 holds live VMA_KIND_DEVICE");

    unmap_log_reset();
    tls_host_task = t_mgr;
    TEST_ASSERT_EQ(device_revoke(dev_id, dev_gen), 0,
                   "external p_mgr force-revokes mmio-rev0");
    TEST_ASSERT(p_drv1->vmas == NULL,
                "p_drv1 MMIO VMA immediately unmapped cross-process on device_revoke()");
    TEST_ASSERT(unmap_log_has(p_drv1->page_dir, DEVICE_MMIO_AREA_BASE, 4096u),
                "paging_user_unmap_range targeted p_drv1->page_dir with TLB shootdown");

    tls_host_task = t_drv1;
    mupix_device_info_t info;
    TEST_ASSERT_EQ(device_get_info(fd1, &info), -ENODEV,
                   "revoked claim fd rejected on device_get_info");
    TEST_ASSERT_EQ(device_mmio_map(fd1, DEVICE_MMIO_AREA_BASE), -ENODEV,
                   "revoked claim fd rejected on device_mmio_map");
    TEST_ASSERT_EQ(device_dma_alloc(fd1, 4096u, 0u), -ENODEV,
                   "revoked claim fd rejected on device_dma_alloc");
    TEST_ASSERT_EQ(device_irq_wait(fd1, 0u, NULL), -ENODEV,
                   "revoked claim fd rejected on device_irq_wait");
    TEST_ASSERT_EQ(fd_close(fd1), 0, "close revoked fd1");

    /* --- 1b: Closing claim_fd WITHOUT device_mmio_unmap() still tears down MMIO VMA --- */
    host_task_t *t_drv2 = host_task_attach(p_drv2);
    int fd2 = device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(fd2 >= 0, "p_drv2 claims mmio-rev0 after revoke");
    TEST_ASSERT_EQ(device_mmio_map(fd2, DEVICE_MMIO_AREA_BASE + 0x2000u), 0,
                   "p_drv2 maps MMIO");
    TEST_ASSERT(p_drv2->vmas != NULL, "p_drv2 has live MMIO VMA");

    unmap_log_reset();
    TEST_ASSERT_EQ(fd_close(fd2), 0, "p_drv2 closes claim fd without unmapping MMIO");
    TEST_ASSERT(p_drv2->vmas == NULL,
                "device_handle_remove() tore down orphaned MMIO VMA on close(fd)");
    TEST_ASSERT(unmap_log_has(p_drv2->page_dir, DEVICE_MMIO_AREA_BASE + 0x2000u, 4096u),
                "TLB shootdown fired for p_drv2->page_dir on close(fd)");

    /* --- 1c: Hot-unplug device_unregister() unmaps p_drv3 MMIO & mupix_drv_is_alive()==0 --- */
    host_task_t *t_drv3 = host_task_attach(p_drv3);
    uint32_t og3 = 0;
    int fd3 = device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &og3);
    TEST_ASSERT(fd3 >= 0, "p_drv3 claims mmio-rev0");
    mupix_drv_ctx_t sdk3;
    TEST_ASSERT_EQ(mupix_drv_init_from_fd(&sdk3, fd3, dev_id, dev_gen, og3), 0,
                   "p_drv3 initializes Driver SDK");
    TEST_ASSERT_EQ(mupix_drv_mmio_map(&sdk3), 0, "p_drv3 maps MMIO via SDK");
    TEST_ASSERT_EQ(mupix_drv_is_alive(&sdk3), 1, "mupix_drv_is_alive() == 1 before unplug");
    TEST_ASSERT(p_drv3->vmas != NULL, "p_drv3 holds SDK MMIO VMA");

    unmap_log_reset();
    tls_host_task = t_mgr;
    TEST_ASSERT_EQ(device_unregister(dev_id, dev_gen), 0,
                   "external p_mgr hot-unplugs mmio-rev0");
    TEST_ASSERT(p_drv3->vmas == NULL,
                "p_drv3 MMIO VMA immediately unmapped on hot-unplug device_unregister()");
    TEST_ASSERT(unmap_log_count() >= 1,
                "paging_user_unmap_range fired on hot-unplug");

    tls_host_task = t_drv3;
    TEST_ASSERT_EQ(mupix_drv_is_alive(&sdk3), 0,
                   "mupix_drv_is_alive() returns 0 after hot-unplug");
    TEST_ASSERT_EQ(sdk3.mmio_mapped, 0,
                   "mupix_drv_is_alive() cleared mmio_mapped so teardown never faults");
    mupix_drv_shutdown(&sdk3, 0);
    TEST_ASSERT_EQ(hw->mmio_touches_after_unmap, 0u,
                   "zero register touches against unmapped MMIO during shutdown");

    /* --- 1d: 200x concurrent device_mmio_map() vs device_revoke() TOCTOU stress --- */
    tls_host_task = t_mgr;
    uint32_t stress_id = 0, stress_gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&desc, &stress_id, &stress_gen), 0,
                   "re-register mmio-rev0 for TOCTOU stress");
    int leaked_vmas = 0;
    int map_wins = 0, map_rejected = 0;

    for (int round = 0; round < 200; round++)
    {
        tls_host_task = t_drv1;
        int cfd = device_claim(stress_id, stress_gen,
                               OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
        if (cfd < 0)
        {
            leaked_vmas++;
            break;
        }
        toctou_ctx_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.drv_proc = p_drv1;
        tc.mgr_proc = p_mgr;
        tc.dev_id = stress_id;
        tc.dev_gen = stress_gen;
        tc.claim_fd = cfd;
        pthread_barrier_init(&tc.barrier, NULL, 2);

        pthread_t th_map, th_rev;
        pthread_create(&th_map, NULL, toctou_mapper_thread, &tc);
        pthread_create(&th_rev, NULL, toctou_revoker_thread, &tc);
        pthread_join(th_map, NULL);
        pthread_join(th_rev, NULL);
        pthread_barrier_destroy(&tc.barrier);

        if (tc.map_rc == 0)
            map_wins++;
        else
            map_rejected++;

        if (p_drv1->vmas != NULL)
            leaked_vmas++;

        tls_host_task = t_drv1;
        (void)fd_close(cfd);
    }

    TEST_ASSERT_EQ(leaked_vmas, 0,
                   "ZERO leaked MMIO VMAs across 200 concurrent map-vs-revoke races");
    TEST_ASSERT(map_wins + map_rejected == 200,
                "all 200 TOCTOU rounds completed cleanly");

    tls_host_task = t_mgr;
    TEST_ASSERT_EQ(device_unregister(stress_id, stress_gen), 0, "cleanup stress device");

    host_task_detach(t_drv3);
    host_task_detach(t_drv2);
    host_task_detach(t_drv1);
    host_task_detach(t_mgr);
    host_proc_destroy(p_drv3);
    host_proc_destroy(p_drv2);
    host_proc_destroy(p_drv1);
    host_proc_destroy(p_mgr);
}

/* ================================================================== */
/* Multi-Threaded Real IPC v2 Block Driver Worker Infrastructure       */
/* ================================================================== */

typedef struct vblk_worker
{
    int             in_use;
    int             pid;
    int             stop_pipe_slot;
    uint32_t        dev_id;
    uint32_t        dev_gen;
    uint32_t        owner_gen;
    char            dev_name[DEVICE_NAME_MAX];
    char            svc_name[64];

    process_t      *proc;
    int             claim_fd;
    int             ep_fd;

    /* Crash injection controls (real in-flight IPC write interruption). */
    volatile int    pause_on_write;    /* set to 1 to pause mid-WRITE before reply */
    volatile int    paused_in_write;   /* worker sets to 1 when holding client's write */
    volatile int    force_crash;       /* test sets to 1 to kill worker mid-flight */
    volatile int    ready;             /* 1 once /services/block.<dev> is published */
    volatile int    exited;            /* 1 once thread has stopped */
    volatile int    exit_status;
    volatile int    requests_served;
    volatile int    stale_owner_rejects;
    volatile int    clean_dma_pages;   /* pages allocated by this worker */

    pthread_t       thread;
    int             thread_started;
} vblk_worker_t;

#define MAX_WORKERS 16

typedef struct sim_cluster
{
    process_t      *drvmgr_proc;
    host_task_t    *drvmgr_task;
    drvmgr_t       *mgr;
    vblk_worker_t   workers[MAX_WORKERS];
    int             next_pid;
    int             next_stop_slot;
    pthread_mutex_t lock;
} sim_cluster_t;

static void make_block_svc_name(char *dst, size_t cap, const char *dev_name)
{
    snprintf(dst, cap, "%s%s", BLOCK_V2_SVC_PREFIX, dev_name);
}

static void *vblk_worker_main(void *arg)
{
    vblk_worker_t *w = arg;
    host_task_t *ht = host_task_attach(w->proc);

    mupix_drv_ctx_t sdk;
    vblk_dev_t vdev;
    memset(&vdev, 0, sizeof(vdev));

    if (mupix_drv_init_from_fd(&sdk, w->claim_fd, w->dev_id, w->dev_gen,
                               w->owner_gen) < 0)
    {
        w->exit_status = 2;
        __atomic_store_n(&w->exited, 1, __ATOMIC_RELEASE);
        host_task_detach(ht);
        return NULL;
    }
    sdk.stop_fd = 1000 + w->stop_pipe_slot;

    if (vblk_init(&vdev, &sdk) < 0)
    {
        mupix_drv_shutdown(&sdk, 1);
        w->exit_status = 3;
        __atomic_store_n(&w->exited, 1, __ATOMIC_RELEASE);
        host_task_detach(ht);
        return NULL;
    }

    w->clean_dma_pages = (int)((vdev.ring_dma.size + vdev.req_dma.size +
                                vdev.bounce_dma.size) / 4096u);

    w->ep_fd = ipc_endpoint_create(0);
    make_block_svc_name(w->svc_name, sizeof(w->svc_name), w->dev_name);
    uint32_t registration;
    if (w->ep_fd < 0 || host_publish(w->ep_fd, w->svc_name, &registration) < 0)
    {
        if (w->ep_fd >= 0)
            fd_close(w->ep_fd);
        vblk_shutdown(&vdev);
        mupix_drv_shutdown(&sdk, 1);
        w->exit_status = 4;
        __atomic_store_n(&w->exited, 1, __ATOMIC_RELEASE);
        host_task_detach(ht);
        return NULL;
    }

    __atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);

    /* Serve IPC v2 requests identically to drivers/virtio_blk/main.c! */
    int crashed = 0;
    for (;;)
    {
        if (__atomic_load_n(&w->force_crash, __ATOMIC_ACQUIRE))
        {
            crashed = 1;
            break;
        }
        if (mupix_drv_should_stop(&sdk))
            break;

        mupix_ipc_msg_t req;
        memset(&req, 0, sizeof(req));
        req.version = MUPIX_IPC_V2_VERSION;
        req.size = sizeof(req);
        req.cap_fd = -1;
        req.deadline_ns = 20ULL * 1000000ULL; /* 20ms slice */

        const int rc = ipc_recv_v2(w->ep_fd, &req);
        if (rc == -ETIMEDOUT || rc == -EAGAIN || rc == -EINTR)
        {
            if (!mupix_drv_is_alive(&sdk))
                break;
            continue;
        }
        if (rc < 0)
            break;

        mupix_ipc_msg_t rep;
        memset(&rep, 0, sizeof(rep));
        rep.version = MUPIX_IPC_V2_VERSION;
        rep.size = sizeof(rep);
        rep.proto = BLOCK_V2_IPC_PROTO;
        rep.cap_fd = -1;

        const uint32_t op = block_v2_req_op(req.words[0]);
        const uint32_t sectors = block_v2_req_sectors(req.words[0]);
        const uint32_t exp_owner = (uint32_t)req.words[3];

        if (op == BLOCK_V2_OP_QUERY)
        {
            rep.words[0] = 0;
            rep.words[1] = (uint64_t)vdev.sector_size |
                           ((uint64_t)(vdev.read_only ? BLOCK_V2_FLAG_RO : 0u) << 32);
            rep.words[2] = vdev.sector_count;
            rep.words[3] = block_v2_pack_identity(sdk.dev_id, sdk.dev_gen,
                                                  sdk.owner_gen);
        }
        else if (op == BLOCK_V2_OP_READ || op == BLOCK_V2_OP_WRITE)
        {
            if (exp_owner != 0 && exp_owner != sdk.owner_gen)
            {
                __atomic_add_fetch(&w->stale_owner_rejects, 1, __ATOMIC_RELAXED);
                rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
            }
            else if (op == BLOCK_V2_OP_WRITE &&
                     __atomic_load_n(&w->pause_on_write, __ATOMIC_ACQUIRE))
            {
                /*
                 * Freeze mid-request BEFORE calling ipc_reply_v2 so the test
                 * harness can simulate SIGKILL while the client is blocked in
                 * ipc_call_v2()!
                 */
                __atomic_store_n(&w->paused_in_write, 1, __ATOMIC_RELEASE);
                while (!__atomic_load_n(&w->force_crash, __ATOMIC_ACQUIRE))
                    host_sleep_ms(2);
                crashed = 1;
                break; /* Abrupt crash: DO NOT reply, DO NOT quiesce, DO NOT reset! */
            }
            else
            {
                phys_addr_t pa = 0;
                int io_rc = (req.cap_fd >= 0 && dma_phys(req.cap_fd, &pa) == 0)
                                ? (op == BLOCK_V2_OP_READ
                                       ? vblk_read_phys(&vdev, req.words[1], sectors, pa)
                                       : vblk_write_phys(&vdev, req.words[1], sectors, pa))
                                : -EINVAL;
                rep.words[0] = (uint64_t)(int64_t)io_rc;
                rep.words[1] = io_rc == 0 ? (uint64_t)sectors * 512ULL : 0;
                rep.words[2] = (uint64_t)sdk.owner_gen;
                if (io_rc == 0)
                    __atomic_add_fetch(&w->requests_served, 1, __ATOMIC_RELAXED);
            }
        }
        else
        {
            rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        }

        if (req.cap_fd >= 0)
            (void)fd_close(req.cap_fd);
        (void)ipc_reply_v2(&rep);
    }

    if (crashed)
    {
        /*
         * Simulate abrupt SIGKILL / page-fault death:
         *   1. Abort pending IPC reply (wakes blocked caller with -EPIPE),
         *   2. Mark process exited and tear down address space + handle table
         *      WITHOUT calling vblk_shutdown(), device_dma_quiesce(), or
         *      service_unpublish() — kernel ipc.c and device.c MUST do all
         *      cleanup and quarantine automatically!
         */
        w->exit_status = 137;
        host_task_detach(ht);
        host_proc_destroy(w->proc);
        w->proc = NULL;
        __atomic_store_n(&w->exited, 1, __ATOMIC_RELEASE);
        return NULL;
    }

    /* Clean graceful teardown (identical to drivers/virtio_blk/main.c). */
    pthread_mutex_lock(&registry_mutex);
    registry_remove(&host_registry, w->svc_name, task_get_current()->proc->pid, registration);
    pthread_mutex_unlock(&registry_mutex);
    (void)fd_close(w->ep_fd);
    w->ep_fd = -1;
    vblk_shutdown(&vdev);
    mupix_drv_shutdown(&sdk, 1);
    w->exit_status = 0;
    host_task_detach(ht);
    host_proc_destroy(w->proc);
    w->proc = NULL;
    __atomic_store_n(&w->exited, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* drvmgr ops wired to our multi-threaded worker cluster. */
static int cl_device_list(void *ctx, mupix_device_info_t *buf, uint32_t max,
                          uint64_t *seq_out)
{
    (void)ctx;
    return device_list(buf, max, seq_out);
}

static int cl_poll_event(void *ctx, uint64_t *after_seq, mupix_device_event_t *ev)
{
    (void)ctx;
    return device_poll_event(after_seq, ev);
}

static int cl_device_claim(void *ctx, uint32_t dev_id, uint32_t dev_gen,
                           uint32_t access, uint32_t *out_owner_gen)
{
    (void)ctx;
    return device_claim(dev_id, dev_gen, access, out_owner_gen);
}

static int cl_device_release(void *ctx, int dev_fd)
{
    (void)ctx;
    return device_release(dev_fd);
}

static void cl_close_fd(void *ctx, int fd)
{
    (void)ctx;
    (void)fd_close(fd);
}

static int cl_spawn_driver(void *ctx, const drv_manifest_t *drv,
                           const mupix_device_info_t *dev,
                           int claim_fd, uint32_t owner_gen, int *out_pid)
{
    sim_cluster_t *cl = ctx;
    (void)drv;

    pthread_mutex_lock(&cl->lock);
    int slot = -1;
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        if (!cl->workers[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        pthread_mutex_unlock(&cl->lock);
        return -EAGAIN;
    }

    vblk_worker_t *w = &cl->workers[slot];
    memset(w, 0, sizeof(*w));
    w->in_use = 1;
    w->pid = cl->next_pid++;
    w->stop_pipe_slot = (cl->next_stop_slot++) % 64;
    __atomic_store_n(&g_stop_pipe_flags[w->stop_pipe_slot], 0, __ATOMIC_RELEASE);
    w->dev_id = dev->dev_id;
    w->dev_gen = dev->dev_gen;
    w->owner_gen = owner_gen;
    snprintf(w->dev_name, sizeof(w->dev_name), "%s", dev->name);

    w->proc = host_proc_create(0);
    w->claim_fd = host_transfer_fd(cl->drvmgr_proc, claim_fd, w->proc,
                                   OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (w->claim_fd < 0)
    {
        host_proc_destroy(w->proc);
        w->proc = NULL;
        w->in_use = 0;
        pthread_mutex_unlock(&cl->lock);
        return -ENOMEM;
    }

    w->thread_started = 1;
    pthread_create(&w->thread, NULL, vblk_worker_main, w);
    *out_pid = w->pid;
    pthread_mutex_unlock(&cl->lock);
    return 0;
}

static int cl_stop_driver(void *ctx, int pid, int force)
{
    sim_cluster_t *cl = ctx;
    pthread_mutex_lock(&cl->lock);
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        vblk_worker_t *w = &cl->workers[i];
        if (w->in_use && w->pid == pid)
        {
            if (force)
                __atomic_store_n(&w->force_crash, 1, __ATOMIC_RELEASE);
            else
                __atomic_store_n(&g_stop_pipe_flags[w->stop_pipe_slot], 1,
                                 __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&cl->lock);
    return 0;
}

static int cl_poll_driver_pid(void *ctx, int pid, int *out_exit_status)
{
    sim_cluster_t *cl = ctx;
    pthread_mutex_lock(&cl->lock);
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        vblk_worker_t *w = &cl->workers[i];
        if (w->in_use && w->pid == pid)
        {
            if (__atomic_load_n(&w->exited, __ATOMIC_ACQUIRE))
            {
                if (out_exit_status)
                    *out_exit_status = w->exit_status;
                pthread_mutex_unlock(&cl->lock);
                return SVC_DRV_STATE_EXITED;
            }
            pthread_mutex_unlock(&cl->lock);
            return SVC_DRV_STATE_RUNNING;
        }
    }
    pthread_mutex_unlock(&cl->lock);
    return SVC_DRV_STATE_UNKNOWN;
}

static const drvmgr_ops_t g_cluster_ops = {
    .device_list     = cl_device_list,
    .poll_event      = cl_poll_event,
    .device_claim    = cl_device_claim,
    .device_release  = cl_device_release,
    .close_fd        = cl_close_fd,
    .spawn_driver    = cl_spawn_driver,
    .stop_driver     = cl_stop_driver,
    .poll_driver_pid = cl_poll_driver_pid,
};

static void cluster_init(sim_cluster_t *cl, drvmgr_t *mgr)
{
    memset(cl, 0, sizeof(*cl));
    pthread_mutex_init(&cl->lock, NULL);
    cl->next_pid = 500;
    cl->drvmgr_proc = host_proc_create(0);
    cl->drvmgr_task = host_task_attach(cl->drvmgr_proc);
    cl->mgr = mgr;

    drvmgr_init(mgr, MUPIX_DRV_SDK_VERSION, &g_cluster_ops, cl);
    static const char *manifest =
        "[driver]\n"
        "name=virtio-blk-mmio\n"
        "version=0.7\n"
        "exec=/drv_virtio_blk\n"
        "interface=block.v2\n"
        "[match]\n"
        "bus=virtio-mmio\n"
        "transport=mmio\n"
        "vendor=0x1af4\n"
        "device=0x0002\n"
        "kind=block\n"
        "priority=200\n"
        "sdk_min=1\n"
        "sdk_max=1\n"
        "[resources]\n"
        "mmio=1\n"
        "dma=1\n"
        "enabled=1\n";
    (void)drvmgr_parse_manifests(mgr, manifest, strlen(manifest));
}

static vblk_worker_t *cluster_find_live_worker(sim_cluster_t *cl, const char *dev_name)
{
    vblk_worker_t *found = NULL;
    pthread_mutex_lock(&cl->lock);
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        if (cl->workers[i].in_use &&
            !__atomic_load_n(&cl->workers[i].exited, __ATOMIC_ACQUIRE) &&
            strcmp(cl->workers[i].dev_name, dev_name) == 0)
        {
            found = &cl->workers[i];
            break;
        }
    }
    pthread_mutex_unlock(&cl->lock);
    return found;
}

static int cluster_wait_ready(sim_cluster_t *cl, vblk_worker_t *w, uint64_t now_ms)
{
    if (!w)
        return -1;
    for (int i = 0; i < 200; i++)
    {
        if (__atomic_load_n(&w->ready, __ATOMIC_ACQUIRE))
        {
            (void)drvmgr_handle_bind_report(cl->mgr, w->dev_id, w->dev_gen,
                                            w->owner_gen, w->pid, 0, now_ms);
            return 0;
        }
        if (__atomic_load_n(&w->exited, __ATOMIC_ACQUIRE))
            return -1;
        host_sleep_ms(5);
    }
    return -1;
}

static void cluster_wait_exit(vblk_worker_t *w)
{
    if (!w || !w->thread_started)
        return;
    pthread_join(w->thread, NULL);
    w->thread_started = 0;
}

static void cluster_shutdown_all(sim_cluster_t *cl)
{
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        if (cl->workers[i].in_use)
            __atomic_store_n(&g_stop_pipe_flags[cl->workers[i].stop_pipe_slot],
                             1, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < MAX_WORKERS; i++)
    {
        if (cl->workers[i].in_use && cl->workers[i].thread_started)
            cluster_wait_exit(&cl->workers[i]);
    }
    host_task_detach(cl->drvmgr_task);
    host_proc_destroy(cl->drvmgr_proc);
    pthread_mutex_destroy(&cl->lock);
}

/* Client IPC v2 helper (strictly no auto-retry on error!). */
static int client_v2_query(int ep_fd, uint32_t *out_dev_id,
                           uint32_t *out_dev_gen, uint32_t *out_owner_gen,
                           uint64_t *out_sectors)
{
    mupix_ipc_msg_t m;
    memset(&m, 0, sizeof(m));
    m.version = MUPIX_IPC_V2_VERSION;
    m.size = sizeof(m);
    m.proto = BLOCK_V2_IPC_PROTO;
    m.cap_fd = -1;
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_QUERY, 0u);
    m.deadline_ns = 2000ULL * 1000000ULL;

    int rc = ipc_call_v2(ep_fd, &m);
    if (rc < 0)
        return rc;
    int st = (int)(int64_t)m.words[0];
    if (st < 0)
        return st;
    if (out_sectors)
        *out_sectors = m.words[2];
    if (out_dev_id)
        *out_dev_id = block_v2_id_dev_id(m.words[3]);
    if (out_dev_gen)
        *out_dev_gen = block_v2_id_dev_gen(m.words[3]);
    if (out_owner_gen)
        *out_owner_gen = block_v2_id_owner_gen(m.words[3]);
    return 0;
}

static int client_v2_io(int ep_fd, uint32_t op, uint64_t lba, uint32_t owner_gen,
                        int shm_fd, uint64_t timeout_ns)
{
    mupix_ipc_msg_t m;
    memset(&m, 0, sizeof(m));
    m.version = MUPIX_IPC_V2_VERSION;
    m.size = sizeof(m);
    m.proto = BLOCK_V2_IPC_PROTO;
    m.words[0] = block_v2_pack_req0(op, 1u);
    m.words[1] = lba;
    m.words[2] = 0;
    m.words[3] = (uint64_t)owner_gen;
    m.cap_fd = shm_fd;
    m.cap_rights = OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE;
    m.deadline_ns = timeout_ns;

    int rc = ipc_call_v2(ep_fd, &m);
    if (rc < 0)
        return rc; /* NEVER silently retry an ambiguous write! */
    return (int)(int64_t)m.words[0];
}

/* ================================================================== */
/* TEST 2: In-Flight IPC Crash, Sibling Isolation & Quarantine Order   */
/* ================================================================== */

typedef struct sibling_io_ctx
{
    process_t   *proc;
    uint32_t     owner_gen;
    int          ep_fd;
    int          rounds;
    volatile int errors;
    volatile int completed;
} sibling_io_ctx_t;

static void *sibling_io_thread(void *arg)
{
    sibling_io_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->proc);

    int buf_fd = dma_create(4096u);
    phys_addr_t pa = 0;
    if (buf_fd < 0 || dma_phys(buf_fd, &pa) < 0)
    {
        c->errors++;
        host_task_detach(ht);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)test_phys_to_virt(pa);

    for (int i = 0; i < c->rounds; i++)
    {
        const uint64_t lba = (uint64_t)(i % 32);
        const uint8_t pat = (uint8_t)(0xA0u + (i & 0x3Fu));
        memset(buf, pat, 512u);
        if (client_v2_io(c->ep_fd, BLOCK_V2_OP_WRITE, lba, c->owner_gen,
                         buf_fd, 2000ULL * 1000000ULL) != 0)
        {
            c->errors++;
            break;
        }
        memset(buf, 0, 512u);
        if (client_v2_io(c->ep_fd, BLOCK_V2_OP_READ, lba, c->owner_gen,
                         buf_fd, 2000ULL * 1000000ULL) != 0)
        {
            c->errors++;
            break;
        }
        for (size_t k = 0; k < 512u; k++)
        {
            if (buf[k] != pat)
            {
                c->errors++;
                break;
            }
        }
        c->completed++;
        host_sleep_ms(2);
    }

    (void)fd_close(buf_fd);
    host_task_detach(ht);
    return NULL;
}

typedef struct blocked_client_ctx
{
    process_t   *proc;
    int          ep_fd;
    int          shm_fd;
    uint32_t     owner_gen;
    volatile int call_rc;
    volatile uint64_t elapsed_ns;
    volatile int done;
} blocked_client_ctx_t;

static void *blocked_write_client_thread(void *arg)
{
    blocked_client_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->proc);

    const uint64_t t0 = time_monotonic_ns();
    /* 5-second deadline: MUST wake immediately on driver death, not timeout! */
    c->call_rc = client_v2_io(c->ep_fd, BLOCK_V2_OP_WRITE, 3u, c->owner_gen,
                              c->shm_fd, 5000ULL * 1000000ULL);
    c->elapsed_ns = time_monotonic_ns() - t0;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);

    host_task_detach(ht);
    return NULL;
}

static void test_inflight_ipc_driver_death_and_sibling_isolation(void)
{
    TEST_BEGIN("In-flight IPC v2 write during driver crash, quarantine & sibling disk isolation");

    pmm_reset();
    hw_reset_all();
    irq_hw_reset();
    object_init();
    host_registry_sweep();
    device_init();
    unregister_all_devices();

    sim_cluster_t cl;
    drvmgr_t mgr;
    cluster_init(&cl, &mgr);

    sim_vblk_hw_t *hw1 = hw_alloc(0x42001000ULL, 11u);
    sim_vblk_hw_t *hw2 = hw_alloc(0x42002000ULL, 11u);
    TEST_ASSERT(hw1 && hw2, "alloc dual disks sharing IRQ 11");

    device_desc_t d1 = {
        .name = "vdb", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x42001000ULL, .mmio_base = 0x42001000u, .mmio_size = 0x1000u,
        .irq = 11u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    device_desc_t d2 = {
        .name = "vdc", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x42002000ULL, .mmio_base = 0x42002000u, .mmio_size = 0x1000u,
        .irq = 11u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    uint32_t id1 = 0, gen1 = 0, id2 = 0, gen2 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1, &gen1), 0, "register vdb");
    TEST_ASSERT_EQ(device_register_ex(&d2, &id2, &gen2), 0, "register vdc");

    uint64_t now_ms = 1000;
    drvmgr_step(&mgr, now_ms);

    vblk_worker_t *w1 = cluster_find_live_worker(&cl, "vdb");
    vblk_worker_t *w2 = cluster_find_live_worker(&cl, "vdc");
    TEST_ASSERT(w1 && w2, "drvmgr spawned both vdb and vdc drivers");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w1, now_ms), 0, "vdb ready");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w2, now_ms), 0, "vdc ready");

    /* Client 1 opens /services/block.vdb; Client 2 opens /services/block.vdc. */
    process_t *p_cli1 = host_proc_create(0);
    process_t *p_cli2 = host_proc_create(0);
    host_task_t *t_cli1 = host_task_attach(p_cli1);
    int ep1 = host_open("block.vdb", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(ep1 >= 0, "client 1 opened /services/block.vdb");
    uint32_t q_id1 = 0, q_gen1 = 0, q_og1 = 0;
    TEST_ASSERT_EQ(client_v2_query(ep1, &q_id1, &q_gen1, &q_og1, NULL), 0,
                   "client 1 queried vdb");
    TEST_ASSERT_EQ(q_og1, w1->owner_gen, "vdb query returned matching owner_gen");

    int c1_buf_fd = dma_create(4096u);
    phys_addr_t c1_pa = 0;
    TEST_ASSERT(c1_buf_fd >= 0 && dma_phys(c1_buf_fd, &c1_pa) == 0,
                "client 1 allocated transfer SHM");
    memset(test_phys_to_virt(c1_pa), 0x5Au, 512u);

    /* Start Client 2 continuous concurrent I/O on sibling disk vdc. */
    host_task_t *t_cli2 = host_task_attach(p_cli2);
    int ep2 = host_open("block.vdc", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(ep2 >= 0, "client 2 opened /services/block.vdc");
    uint32_t q_og2 = 0;
    TEST_ASSERT_EQ(client_v2_query(ep2, NULL, NULL, &q_og2, NULL), 0,
                   "client 2 queried vdc");
    host_task_detach(t_cli2);

    sibling_io_ctx_t sib = {
        .proc = p_cli2,
        .owner_gen = q_og2,
        .ep_fd = ep2,
        .rounds = 40,
    };
    pthread_t th_sib;
    pthread_create(&th_sib, NULL, sibling_io_thread, &sib);

    /* Arm vdb worker to freeze mid-WRITE and dispatch Client 1's write. */
    __atomic_store_n(&w1->pause_on_write, 1, __ATOMIC_RELEASE);
    const uint32_t hw1_writes_before = hw1->write_count;
    const int w1_dma_pages = w1->clean_dma_pages;

    host_task_detach(t_cli1);
    blocked_client_ctx_t bc = {
        .proc = p_cli1,
        .ep_fd = ep1,
        .shm_fd = c1_buf_fd,
        .owner_gen = q_og1,
    };
    pthread_t th_cli1;
    pthread_create(&th_cli1, NULL, blocked_write_client_thread, &bc);

    /* Wait until vdb driver is holding Client 1's in-flight write. */
    for (int i = 0; i < 200 && !__atomic_load_n(&w1->paused_in_write, __ATOMIC_ACQUIRE); i++)
        host_sleep_ms(5);
    TEST_ASSERT(__atomic_load_n(&w1->paused_in_write, __ATOMIC_ACQUIRE) == 1,
                "vdb driver received in-flight WRITE and client 1 is blocked");

    /* Abruptly kill vdb driver mid-request! */
    __atomic_store_n(&w1->force_crash, 1, __ATOMIC_RELEASE);
    cluster_wait_exit(w1);
    pthread_join(th_cli1, NULL);

    /* 1. Pending client call woke IMMEDIATELY with -EPIPE (not 5s timeout!). */
    TEST_ASSERT_EQ(bc.call_rc, -EPIPE,
                   "blocked IPC v2 client woke immediately with -EPIPE on driver death");
    TEST_ASSERT(bc.elapsed_ns < 1500ULL * 1000000ULL,
                "wakeup was immediate (<1.5s vs 5s deadline)");
    TEST_ASSERT_EQ(hw1->write_count, hw1_writes_before,
                   "ambiguous interrupted write was NOT silently retried");

    /* 2. /services/block.vdb was unreachable after endpoint death and registry lookup. */
    tls_host_task = cl.drvmgr_task;
    TEST_ASSERT_EQ(host_open("block.vdb", OBJECT_ACCESS_IPC_CALL), -ENOENT,
                   "/services/block.vdb automatically unlinked when driver died");

    /* 3. drvmgr transitions vdb cleanly to DRV_BIND_QUARANTINED without spinning! */
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);
    mupix_drv_binding_info_t rows[DRV_MAX_BINDINGS];
    uint32_t rcount = drvmgr_snapshot_bindings(&mgr, rows, DRV_MAX_BINDINGS);
    int saw_vdb_q = 0, saw_vdc_bound = 0;
    for (uint32_t i = 0; i < rcount; i++)
    {
        if (strcmp(rows[i].dev_name, "vdb") == 0 &&
            rows[i].bind_state == DRV_BIND_QUARANTINED &&
            rows[i].last_error == DRV_ERR_QUARANTINED)
            saw_vdb_q = 1;
        if (strcmp(rows[i].dev_name, "vdc") == 0 &&
            rows[i].bind_state == DRV_BIND_BOUND)
            saw_vdc_bound = 1;
    }
    TEST_ASSERT(saw_vdb_q == 1,
                "drvmgr transitioned crashed DMA disk vdb to DRV_BIND_QUARANTINED");
    TEST_ASSERT(saw_vdc_bound == 1,
                "sibling disk vdc stayed DRV_BIND_BOUND");

    /* Stepping drvmgr repeatedly MUST NOT retry or resync-loop on quarantined vdb. */
    const uint32_t resyncs_after = mgr.full_resyncs;
    for (int step = 0; step < 5; step++)
    {
        now_ms += 5000;
        drvmgr_step(&mgr, now_ms);
    }
    TEST_ASSERT_EQ(mgr.full_resyncs, resyncs_after,
                   "drvmgr did NOT loop or retry claims on quarantined vdb");
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr, id1, now_ms), -ENODEV,
                   "drvmgr_cmd_rebind refuses quarantined disk with -ENODEV");
    TEST_ASSERT_EQ(drvmgr_cmd_unbind(&mgr, id1, now_ms), -ENODEV,
                   "drvmgr_cmd_unbind refuses to clear quarantine state");

    /* 4. Sibling disk vdc finished ALL 40 concurrent write+readback rounds cleanly! */
    pthread_join(th_sib, NULL);
    TEST_ASSERT_EQ(sib.errors, 0, "sibling disk vdc had ZERO I/O errors during vdb crash");
    TEST_ASSERT_EQ(sib.completed, 40, "sibling disk vdc completed all 40 concurrent rounds");

    /* Clean up client 1/2 handles & sibling driver, verify exact PMM quarantine accounting. */
    t_cli1 = host_task_attach(p_cli1);
    (void)fd_close(c1_buf_fd);
    (void)fd_close(ep1);
    host_task_detach(t_cli1);
    host_proc_destroy(p_cli1);

    t_cli2 = host_task_attach(p_cli2);
    (void)fd_close(ep2);
    host_task_detach(t_cli2);
    host_proc_destroy(p_cli2);

    tls_host_task = cl.drvmgr_task;
    cluster_shutdown_all(&cl);
    unregister_all_devices();

    /* Only w1's unquiesced DMA pages stay out of PMM; w2's + client SHMs are all freed! */
    TEST_ASSERT_EQ(pmm_live_count(), w1_dma_pages,
                   "exact PMM accounting: healthy sibling freed all pages, only crashed unquiesced DMA quarantined");

    /* --- Sub-test 2b: Reversed handle-slot order (DMA handle < claim handle) on crash! --- */
    pmm_reset();
    device_desc_t d_ord = {
        .name = "dma-order0", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .bus_addr = 0x42009000ULL,
        .mmio_base = 0x42009000u, .mmio_size = 0x1000u,
    };
    process_t *p_reaper = host_proc_create(0);
    process_t *p_rev = host_proc_create(0);
    host_task_t *t_rev = host_task_attach(p_rev);

    uint32_t ord_id = 0, ord_gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&d_ord, &ord_id, &ord_gen), 0, "register dma-order0");

    /* Occupy handle slot 1 with a dummy endpoint so claim_fd lands in slot 2,
     * then close slot 1 so device_dma_alloc() lands in slot 1 (< claim_fd)! */
    int dummy_ep = ipc_endpoint_create(0);
    int cfd_hi = device_claim(ord_id, ord_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(dummy_ep >= 0 && cfd_hi >= 0, "installed dummy slot 1 and claim slot 2");
    TEST_ASSERT_EQ(fd_close(dummy_ep), 0, "freed lower handle slot 1");
    int dma_lo = device_dma_alloc(cfd_hi, 8192u, 0u);
    TEST_ASSERT(dma_lo >= 0, "DMA buffer allocated in lower handle slot than claim_fd");
    TEST_ASSERT_EQ(pmm_live_count(), 2, "2 PMM pages live before reversed-slot crash");

    /* Crash p_rev and reap it from parent p_reaper (object_handle_table_destroy
     * closes dma_lo BEFORE cfd_hi!). */
    host_task_detach(t_rev);
    host_task_t *t_reaper = host_task_attach(p_reaper);
    host_proc_destroy(p_rev);

    TEST_ASSERT_EQ(pmm_live_count(), 2,
                   "reversed handle-slot crash STILL quarantined DMA frames (never returned to PMM)");
    TEST_ASSERT_EQ(device_claim(ord_id, ord_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL),
                   -ENODEV, "reversed handle-slot crash quarantined device slot");
    TEST_ASSERT_EQ(device_unregister(ord_id, ord_gen), 0, "cleanup dma-order0");
    host_task_detach(t_reaper);
    host_proc_destroy(p_reaper);
}

/* ================================================================== */
/* TEST 3: Hot-Unplug, Slot Reuse at dev_gen+1 & Stale Cap Rejection   */
/* ================================================================== */

static void test_hot_unplug_replug_generation_and_stale_handles(void)
{
    TEST_BEGIN("Hot-unplug, slot reuse at dev_gen+1, stale endpoint/owner_gen rejection & quarantine recovery");

    pmm_reset();
    hw_reset_all();
    irq_hw_reset();
    object_init();
    host_registry_sweep();
    device_init();
    unregister_all_devices();

    sim_cluster_t cl;
    drvmgr_t mgr;
    cluster_init(&cl, &mgr);

    sim_vblk_hw_t *hw1 = hw_alloc(0x43001000ULL, 11u);
    sim_vblk_hw_t *hw2 = hw_alloc(0x43002000ULL, 11u);
    TEST_ASSERT(hw1 && hw2, "alloc hotplug dual disks");

    device_desc_t d1 = {
        .name = "vdb", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x43001000ULL, .mmio_base = 0x43001000u, .mmio_size = 0x1000u,
        .irq = 11u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    device_desc_t d2 = {
        .name = "vdc", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x43002000ULL, .mmio_base = 0x43002000u, .mmio_size = 0x1000u,
        .irq = 11u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    uint32_t id1 = 0, g1 = 0, id2 = 0, g2 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1, &g1), 0, "register vdb gen1");
    TEST_ASSERT_EQ(device_register_ex(&d2, &id2, &g2), 0, "register vdc");

    uint64_t now_ms = 2000;
    drvmgr_step(&mgr, now_ms);

    vblk_worker_t *w1 = cluster_find_live_worker(&cl, "vdb");
    vblk_worker_t *w2 = cluster_find_live_worker(&cl, "vdc");
    TEST_ASSERT(w1 && w2, "bound both vdb and vdc");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w1, now_ms), 0, "vdb gen1 ready");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w2, now_ms), 0, "vdc ready");
    const uint32_t og1 = w1->owner_gen;

    /* Client opens vdb gen1 and keeps stale_ep across unplug & replug! */
    process_t *p_cli = host_proc_create(0);
    host_task_t *t_cli = host_task_attach(p_cli);
    int stale_ep = host_open("block.vdb", OBJECT_ACCESS_IPC_CALL);
    int cli_shm = dma_create(4096u);
    phys_addr_t cli_pa = 0;
    TEST_ASSERT(stale_ep >= 0 && cli_shm >= 0 && dma_phys(cli_shm, &cli_pa) == 0,
                "client opened vdb gen1 & SHM");
    TEST_ASSERT_EQ(client_v2_io(stale_ep, BLOCK_V2_OP_READ, 0u, og1, cli_shm,
                                2000ULL * 1000000ULL), 0, "vdb gen1 read ok");

    /* Hot-unplug vdb (generation g1) while bound! */
    tls_host_task = cl.drvmgr_task;
    TEST_ASSERT_EQ(device_unregister(id1, g1), 0, "hot-unplug vdb gen1");
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);
    cluster_wait_exit(w1);

    TEST_ASSERT_EQ(hw1->mmio_touches_after_unmap, 0u,
                   "unplugged driver did not touch kernel-unmapped MMIO on exit");

    /* Stale client handle immediately gets -EPIPE. */
    tls_host_task = t_cli;
    TEST_ASSERT_EQ(client_v2_query(stale_ep, NULL, NULL, NULL, NULL), -EPIPE,
                   "stale endpoint returns -EPIPE after hot-unplug");

    /* Hot-plug replacement vdb into the SAME slot at g1 + 1! */
    tls_host_task = cl.drvmgr_task;
    uint32_t id1_new = 0, g1_new = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1_new, &g1_new), 0,
                   "hot-plug replacement vdb");
    TEST_ASSERT_EQ(id1_new, id1, "re-plugged vdb reused slot id1");
    TEST_ASSERT(g1_new > g1, "re-plugged vdb bumped dev_gen");

    /* Claiming with old dev_gen is rejected with -ENODEV. */
    TEST_ASSERT_EQ(device_claim(id1, g1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL),
                   -ENODEV, "claim with stale dev_gen rejected with -ENODEV");

    now_ms += 100;
    drvmgr_step(&mgr, now_ms);
    vblk_worker_t *w1_new = cluster_find_live_worker(&cl, "vdb");
    TEST_ASSERT(w1_new != NULL && w1_new != w1,
                "drvmgr bound fresh driver to re-plugged vdb");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w1_new, now_ms), 0,
                   "replacement vdb driver ready");

    /* CRITICAL: old stale_ep STILL fails with -EPIPE — cannot reach new driver! */
    tls_host_task = t_cli;
    TEST_ASSERT_EQ(client_v2_query(stale_ep, NULL, NULL, NULL, NULL), -EPIPE,
                   "old client handle NEVER reconnects to replacement driver");

    /* Open fresh /services/block.vdb; stale owner_gen rejected with -ENODEV! */
    int fresh_ep = host_open("block.vdb", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(fresh_ep >= 0, "opened replacement /services/block.vdb");
    TEST_ASSERT_EQ(client_v2_io(fresh_ep, BLOCK_V2_OP_WRITE, 1u, og1, cli_shm,
                                2000ULL * 1000000ULL), -ENODEV,
                   "replacement driver rejects stale owner_gen from gen1 with -ENODEV");
    uint32_t q_id = 0, q_gen = 0, q_og = 0;
    TEST_ASSERT_EQ(client_v2_query(fresh_ep, &q_id, &q_gen, &q_og, NULL), 0,
                   "query replacement vdb");
    TEST_ASSERT_EQ(q_id, id1_new, "replacement dev_id matches");
    TEST_ASSERT_EQ(q_gen, g1_new, "replacement dev_gen matches");
    TEST_ASSERT(q_og != og1, "replacement owner_gen is fresh");

    memset(test_phys_to_virt(cli_pa), 0x77u, 512u);
    TEST_ASSERT_EQ(client_v2_io(fresh_ep, BLOCK_V2_OP_WRITE, 5u, q_og, cli_shm,
                                2000ULL * 1000000ULL), 0, "write to replacement vdb ok");

    /* Crash replacement driver -> quarantine -> recover cleanly via hot-unplug + replug! */
    __atomic_store_n(&w1_new->force_crash, 1, __ATOMIC_RELEASE);
    cluster_wait_exit(w1_new);
    tls_host_task = cl.drvmgr_task;
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr, id1_new, now_ms), -ENODEV,
                   "quarantined replacement cannot rebind in place");

    /* Hot-unplug quarantined device + hot-plug fresh gen3 -> drvmgr binds cleanly! */
    TEST_ASSERT_EQ(device_unregister(id1_new, g1_new), 0, "unplug quarantined vdb");
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);

    uint32_t id1_g3 = 0, g3 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1_g3, &g3), 0, "re-plug vdb gen3");
    TEST_ASSERT(g3 > g1_new, "gen3 strictly greater than quarantined gen2");
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);
    vblk_worker_t *w1_g3 = cluster_find_live_worker(&cl, "vdb");
    TEST_ASSERT(w1_g3 != NULL, "drvmgr cleanly bound gen3 after quarantine unplug/replug");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w1_g3, now_ms), 0, "vdb gen3 ready");

    /* Cleanup. */
    tls_host_task = t_cli;
    (void)fd_close(fresh_ep);
    (void)fd_close(stale_ep);
    (void)fd_close(cli_shm);
    host_task_detach(t_cli);
    host_proc_destroy(p_cli);

    tls_host_task = cl.drvmgr_task;
    cluster_shutdown_all(&cl);
    unregister_all_devices();
}

/* ================================================================== */
/* TEST 4: Shared-IRQ In-Flight Drain During Concurrent Hot-Unplug     */
/* ================================================================== */

typedef struct irq_storm_ctx
{
    volatile int stop;
    volatile int dispatches;
} irq_storm_ctx_t;

static void *irq_storm_thread(void *arg)
{
    irq_storm_ctx_t *c = arg;
    while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE))
    {
        device_irq_dispatch(12u);
        __atomic_add_fetch(&c->dispatches, 1, __ATOMIC_RELAXED);
        sched_yield();
    }
    return NULL;
}

typedef struct irq_waiter_ctx
{
    process_t   *proc;
    int          claim_fd;
    volatile int stop;
    volatile int rc;
    volatile int received;
    volatile int entered;
} irq_waiter_ctx_t;

static void *irq_blocked_waiter_thread(void *arg)
{
    irq_waiter_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->proc);
    /* Enable subscription then block indefinitely until unplugged (-ENODEV). */
    __atomic_store_n(&c->entered, 1, __ATOMIC_RELEASE);
    uint32_t cnt = 0;
    c->rc = device_irq_wait(c->claim_fd, DEVICE_IRQ_WAIT_INFINITE, &cnt);
    host_task_detach(ht);
    return NULL;
}

static void *irq_neighbor_consumer_thread(void *arg)
{
    irq_waiter_ctx_t *c = arg;
    host_task_t *ht = host_task_attach(c->proc);
    while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE))
    {
        uint32_t cnt = 0;
        int rc = device_irq_wait(c->claim_fd, 100u, &cnt);
        if (rc == 0 && cnt > 0)
        {
            __atomic_add_fetch(&c->received, 1, __ATOMIC_RELAXED);
            (void)device_irq_ack(c->claim_fd);
        }
        else if (rc == -ENODEV)
        {
            break;
        }
    }
    host_task_detach(ht);
    return NULL;
}

static void test_shared_irq_inflight_drain_during_hot_unplug(void)
{
    TEST_BEGIN("Shared-IRQ in-flight drain, waiter wakeup (-ENODEV) & neighbor line preservation");

    irq_hw_reset();
    object_init();
    device_init();
    unregister_all_devices();

    process_t *p_mgr = host_proc_create(0);
    process_t *p_a = host_proc_create(0);
    process_t *p_b = host_proc_create(0);
    host_task_t *t_mgr = host_task_attach(p_mgr);

    device_desc_t da = {
        .name = "irq-a", .kind = DEVICE_KIND_OTHER, .bus_type = DEVICE_BUS_PLATFORM,
        .bus_addr = 0x50001000ULL, .irq = 12u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    device_desc_t db = {
        .name = "irq-b", .kind = DEVICE_KIND_OTHER, .bus_type = DEVICE_BUS_PLATFORM,
        .bus_addr = 0x50002000ULL, .irq = 12u, .flags = DEVICE_FLAG_IRQ_SHARED,
    };
    uint32_t ida = 0, gena = 0, idb = 0, genb = 0;
    TEST_ASSERT_EQ(device_register_ex(&da, &ida, &gena), 0, "register irq-a");
    TEST_ASSERT_EQ(device_register_ex(&db, &idb, &genb), 0, "register irq-b");

    host_task_t *t_a = host_task_attach(p_a);
    int fda = device_claim(ida, gena, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(fda >= 0, "claim irq-a");
    /* Enable subscription (poll=0 -> -EAGAIN enables irq_enabled). */
    TEST_ASSERT_EQ(device_irq_wait(fda, 0u, NULL), -EAGAIN, "subscribe irq-a");
    host_task_detach(t_a);

    host_task_t *t_b = host_task_attach(p_b);
    int fdb = device_claim(idb, genb, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(fdb >= 0, "claim irq-b");
    TEST_ASSERT_EQ(device_irq_wait(fdb, 0u, NULL), -EAGAIN, "subscribe irq-b");
    host_task_detach(t_b);

    TEST_ASSERT_EQ(irq_hw_is_enabled(12u), 1, "shared IRQ 12 hardware-enabled");

    /* Start blocked waiter on irq-a (with NO IRQs firing yet so it truly blocks). */
    irq_waiter_ctx_t wa = { .proc = p_a, .claim_fd = fda };
    pthread_t th_wa;
    pthread_create(&th_wa, NULL, irq_blocked_waiter_thread, &wa);
    while (!__atomic_load_n(&wa.entered, __ATOMIC_ACQUIRE))
        host_sleep_ms(1);
    host_sleep_ms(15);

    /* Unplug irq-a while waiter is blocked -> MUST wake with -ENODEV & keep IRQ 12 enabled! */
    tls_host_task = t_mgr;
    TEST_ASSERT_EQ(device_unregister(ida, gena), 0, "unregister irq-a while waiter blocked");
    pthread_join(th_wa, NULL);
    TEST_ASSERT_EQ(wa.rc, -ENODEV, "blocked irq-a waiter woke with -ENODEV on unplug");
    TEST_ASSERT_EQ(irq_hw_is_enabled(12u), 1,
                   "shared IRQ 12 stayed hardware-enabled for neighbor irq-b");

    /* Now re-register irq-a, run high-frequency IRQ storm, and hot-unplug irq-a
     * mid-storm while neighbor irq-b consumes live IRQs! */
    TEST_ASSERT_EQ(device_register_ex(&da, &ida, &gena), 0, "re-register irq-a for storm");
    t_a = host_task_attach(p_a);
    int fda2 = device_claim(ida, gena, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(fda2 >= 0, "claim irq-a for storm");
    TEST_ASSERT_EQ(device_irq_wait(fda2, 0u, NULL), -EAGAIN, "subscribe irq-a for storm");
    host_task_detach(t_a);

    irq_storm_ctx_t storm = {0};
    irq_waiter_ctx_t wb = { .proc = p_b, .claim_fd = fdb };
    pthread_t th_storm, th_wb;
    pthread_create(&th_wb, NULL, irq_neighbor_consumer_thread, &wb);
    pthread_create(&th_storm, NULL, irq_storm_thread, &storm);

    /* Let storm deliver IRQs to both, then hot-unplug irq-a mid-storm! */
    host_sleep_ms(25);
    const int rx_before = __atomic_load_n(&wb.received, __ATOMIC_ACQUIRE);
    tls_host_task = t_mgr;
    TEST_ASSERT_EQ(device_unregister(ida, gena), 0,
                   "hot-unplug irq-a mid-IRQ-storm drained in-flight dispatch cleanly");
    TEST_ASSERT_EQ(irq_hw_is_enabled(12u), 1,
                   "shared IRQ 12 STILL hardware-enabled for irq-b after mid-storm unplug");

    /* Verify irq-b keeps receiving IRQs AFTER irq-a was unplugged! */
    for (int i = 0; i < 100; i++)
    {
        if (__atomic_load_n(&wb.received, __ATOMIC_ACQUIRE) > rx_before + 3)
            break;
        host_sleep_ms(5);
    }
    const int rx_after = __atomic_load_n(&wb.received, __ATOMIC_ACQUIRE);
    TEST_ASSERT(rx_after > rx_before,
                "neighbor irq-b kept receiving IRQs after irq-a was removed");

    /* Now remove last listener irq-b -> hardware IRQ 12 MUST be disabled! */
    __atomic_store_n(&storm.stop, 1, __ATOMIC_RELEASE);
    pthread_join(th_storm, NULL);
    __atomic_store_n(&wb.stop, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_EQ(device_unregister(idb, genb), 0, "unregister last shared listener irq-b");
    pthread_join(th_wb, NULL);
    TEST_ASSERT_EQ(irq_hw_is_enabled(12u), 0,
                   "shared IRQ 12 hardware-disabled once last listener removed");

    host_task_detach(t_mgr);
    host_proc_destroy(p_a);
    host_proc_destroy(p_b);
    host_proc_destroy(p_mgr);
}

/* ================================================================== */
/* TEST 5: Clean Teardown Resource & Memory Accounting Audit           */
/* ================================================================== */

static void test_clean_teardown_resource_audit(void)
{
    TEST_BEGIN("Clean multi-driver lifecycle leaves zero leaked PMM frames or kmalloc blocks");

    pmm_reset();
    hw_reset_all();
    irq_hw_reset();
    object_init();
    host_registry_sweep();
    device_init();
    unregister_all_devices();

    const int kmalloc_baseline = __atomic_load_n(&g_live_kmallocs, __ATOMIC_ACQUIRE);

    sim_cluster_t cl;
    drvmgr_t mgr;
    cluster_init(&cl, &mgr);

    sim_vblk_hw_t *hw = hw_alloc(0x44001000ULL, 14u);
    TEST_ASSERT(hw != NULL, "alloc audit disk");

    device_desc_t d = {
        .name = "vda_audit", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x44001000ULL, .mmio_base = 0x44001000u, .mmio_size = 0x1000u,
        .irq = 14u,
    };
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0, "register vda_audit");

    uint64_t now_ms = 5000;
    drvmgr_step(&mgr, now_ms);
    vblk_worker_t *w = cluster_find_live_worker(&cl, "vda_audit");
    TEST_ASSERT(w != NULL, "spawned vda_audit driver");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w, now_ms), 0, "vda_audit ready");

    /* Execute real client read/write/query over IPC v2. */
    process_t *p_cli = host_proc_create(0);
    host_task_t *t_cli = host_task_attach(p_cli);
    int ep = host_open("block.vda_audit", OBJECT_ACCESS_IPC_CALL);
    int shm = dma_create(4096u);
    phys_addr_t pa = 0;
    TEST_ASSERT(ep >= 0 && shm >= 0 && dma_phys(shm, &pa) == 0, "client ready");
    memset(test_phys_to_virt(pa), 0x3Cu, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep, BLOCK_V2_OP_WRITE, 2u, w->owner_gen, shm,
                                2000ULL * 1000000ULL), 0, "audit write ok");
    memset(test_phys_to_virt(pa), 0, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep, BLOCK_V2_OP_READ, 2u, w->owner_gen, shm,
                                2000ULL * 1000000ULL), 0, "audit read ok");
    TEST_ASSERT(((uint8_t *)test_phys_to_virt(pa))[0] == 0x3Cu, "audit data intact");
    (void)fd_close(shm);
    (void)fd_close(ep);
    host_task_detach(t_cli);
    host_proc_destroy(p_cli);

    /* Graceful unbind -> driver resets hardware, quiesces DMA, unpublishes, exits! */
    tls_host_task = cl.drvmgr_task;
    TEST_ASSERT_EQ(drvmgr_cmd_unbind(&mgr, id, now_ms), 0, "graceful unbind vda_audit");
    cluster_wait_exit(w);
    now_ms += 100;
    drvmgr_step(&mgr, now_ms);

    TEST_ASSERT_EQ(host_open("block.vda_audit", OBJECT_ACCESS_IPC_CALL), -ENOENT,
                   "/services/block.vda_audit cleanly unpublished on unbind");
    TEST_ASSERT(hw->reset_count >= 2u, "hardware reset on clean unbind");

    /* Rebind -> verify proxy-style reconnect picks up fresh endpoint & preserves disk data! */
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr, id, now_ms), 0, "rebind vda_audit");
    vblk_worker_t *w2 = cluster_find_live_worker(&cl, "vda_audit");
    TEST_ASSERT(w2 != NULL && w2 != w, "rebind spawned fresh vda_audit worker");
    TEST_ASSERT_EQ(cluster_wait_ready(&cl, w2, now_ms), 0, "rebound vda_audit ready");

    process_t *p_proxy = host_proc_create(0);
    host_task_t *t_proxy = host_task_attach(p_proxy);
    int ep_new = host_open("block.vda_audit", OBJECT_ACCESS_IPC_CALL);
    int pshm = dma_create(4096u);
    phys_addr_t ppa = 0;
    TEST_ASSERT(ep_new >= 0 && pshm >= 0 && dma_phys(pshm, &ppa) == 0,
                "proxy reconnected to rebound /services/block.vda_audit");
    uint32_t new_og = 0;
    TEST_ASSERT_EQ(client_v2_query(ep_new, NULL, NULL, &new_og, NULL), 0,
                   "reconnected proxy QUERY succeeded");
    TEST_ASSERT(new_og != w->owner_gen && new_og == w2->owner_gen,
                "reconnected proxy received new owner_gen");

    /* Verify non-destructive save -> write -> verify -> restore leaves original bytes untouched! */
    uint8_t *pbuf = (uint8_t *)test_phys_to_virt(ppa);
    uint8_t orig_sec[512];
    memset(pbuf, 0, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep_new, BLOCK_V2_OP_READ, 2u, new_og, pshm,
                                2000ULL * 1000000ULL), 0, "read original sector 2");
    TEST_ASSERT(pbuf[0] == 0x3Cu, "rebound disk persisted earlier sector 2 contents");
    memcpy(orig_sec, pbuf, 512u);
    memset(pbuf, 0xE7u, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep_new, BLOCK_V2_OP_WRITE, 2u, new_og, pshm,
                                2000ULL * 1000000ULL), 0, "write test pattern");
    memcpy(pbuf, orig_sec, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep_new, BLOCK_V2_OP_WRITE, 2u, new_og, pshm,
                                2000ULL * 1000000ULL), 0, "restore original sector");
    memset(pbuf, 0, 512u);
    TEST_ASSERT_EQ(client_v2_io(ep_new, BLOCK_V2_OP_READ, 2u, new_og, pshm,
                                2000ULL * 1000000ULL), 0, "read back restored sector");
    TEST_ASSERT(memcmp(pbuf, orig_sec, 512u) == 0,
                "non-destructive restore left original sector byte-identical");

    (void)fd_close(pshm);
    (void)fd_close(ep_new);
    host_task_detach(t_proxy);
    host_proc_destroy(p_proxy);

    tls_host_task = cl.drvmgr_task;
    cluster_shutdown_all(&cl);
    unregister_all_devices();

    host_registry_sweep();
    TEST_ASSERT_EQ(pmm_live_count(), 0,
                   "ZERO leaked PMM pages after full clean lifecycle");
    TEST_ASSERT_EQ(__atomic_load_n(&g_live_kmallocs, __ATOMIC_ACQUIRE),
                   kmalloc_baseline,
                   "ZERO leaked kernel kmalloc allocations (endpoints, VMAs, objects)");
}

int main(void)
{
    printf("=== MUPIX 0.7-I Hotplug & Driver Recovery Integration Tests ===\n\n");

    test_cross_process_mmio_revocation_and_toctou();
    test_inflight_ipc_driver_death_and_sibling_isolation();
    test_hot_unplug_replug_generation_and_stale_handles();
    test_shared_irq_inflight_drain_during_hot_unplug();
    test_clean_teardown_resource_audit();

    printf("\n=== Results: %d passed, %d failed ===\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
