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

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_BEGIN(name) \
    printf("Testing: %s...\n", name)

#define TEST_END() \
    do { } while (0)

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

#define TEST_SUMMARY() \
    do { \
        printf("\nIPC v2 host tests: %d passed, %d failed\n", \
               tests_passed, tests_failed); \
        return tests_failed ? 1 : 0; \
    } while (0)

/*
 * Undefine host errno macros before including MUPIX kernel headers so the
 * kernel's exact Linux-compatible numbers are used without macro redefinition
 * warnings.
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

#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include "tests/fakes/registry_host.h"

#include <arch/paging.h>

/*
 * Real-code host test suite for MUPIX 0.7-A IPC v2.
 *
 * Compiles and drives the REAL kernel/ipc/ipc.c, kernel/object/object.c,
 * user/init/registry.c, kernel/time/time_math.c, and kernel/syscall/errno.c
 * using a pthread-backed multi-threaded scheduler and a handle-table FD bridge
 * backed by the real object_handle_table_t implementation.
 */

/* ------------------------------------------------------------------ */
/* Kernel allocator & panic fakes                                      */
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

/* ------------------------------------------------------------------ */
/* Monotonic clock & usercopy fault injection fakes                    */
/* ------------------------------------------------------------------ */

#define HOST_CLOCK_MONOTONIC 1

uint64_t time_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(HOST_CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#define BAD_USER_PTR ((uintptr_t)0x00000000BAD00000ULL)

static _Thread_local int tls_fail_next_copy_to_user = 0;

bool paging_user_range_ok(uintptr_t addr, size_t len, bool write)
{
    (void)write;
    if (addr == 0 || addr == BAD_USER_PTR || len == 0)
        return false;
    return true;
}

int copy_from_user(void *dest, const void *src, size_t n)
{
    if (!dest || !src || (uintptr_t)src == BAD_USER_PTR)
        return -EFAULT;
    memcpy(dest, src, n);
    return 0;
}

int copy_to_user(void *dest, const void *src, size_t n)
{
    if (!dest || !src || (uintptr_t)dest == BAD_USER_PTR)
        return -EFAULT;
    if (tls_fail_next_copy_to_user)
    {
        tls_fail_next_copy_to_user = 0;
        return -EFAULT;
    }
    memcpy(dest, src, n);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Multi-threaded fake scheduler (pthread condvars)                    */
/* ------------------------------------------------------------------ */

typedef struct host_task
{
    sched_task_t task;
    pthread_cond_t cond;
    int has_deadline;
    struct timespec deadline;
    struct host_task *next;
} host_task_t;

static pthread_mutex_t sched_mtx = PTHREAD_MUTEX_INITIALIZER;
static host_task_t *host_task_list = NULL;
static uint32_t next_tid_counter = 10;
static _Thread_local host_task_t *tls_host_task = NULL;

/* cred.c's process-side helpers for the host build. */
process_t *current_proc(void)
{
    return tls_host_task ? tls_host_task->task.proc : NULL;
}

void kstat_add(int id, long long delta)
{
    (void)id;
    (void)delta;
}

static void host_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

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
    p->cred->gid = p->cred->egid = p->cred->sgid = 0;
    p->cred_lock = (spinlock_t)SPINLOCK_INIT;
    p->page_dir = 0x1000u; /* non-zero = user process */
    p->fd_lock = (spinlock_t)SPINLOCK_INIT;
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
    cred_put(p->cred);
    p->cred = NULL;
    if (p->objects)
    {
        object_handle_table_destroy(p->objects);
        free(p->objects);
        p->objects = NULL;
    }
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
    {
        struct timespec now;
        clock_gettime(HOST_CLOCK_MONOTONIC, &now);
        uint64_t add_ns = (uint64_t)ticks * (uint64_t)MUPIX_TICK_NS;
        uint64_t ns = (uint64_t)now.tv_nsec + add_ns;
        ht->deadline.tv_sec = now.tv_sec + (time_t)(ns / 1000000000ULL);
        ht->deadline.tv_nsec = (long)(ns % 1000000000ULL);
        ht->has_deadline = 1;
    }
    else
    {
        ht->has_deadline = 0;
    }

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
    (void)ticks;
    if (!ht || !wq)
        return;
    pthread_mutex_lock(&sched_mtx);
    ht->task.ipc_status = 0;
    ht->task.state = TASK_BLOCKED;
    ht->has_deadline = 0;
    wq_append_locked(wq, &ht->task);
    pthread_mutex_unlock(&sched_mtx);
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
    if (self_ht->task.proc != target->task.proc &&
        !cred_has_cap(self_ht->task.proc->cred, CAP_IPC_OWNER))
    {
        const cred_t *a = self_ht->task.proc->cred;
        const cred_t *b = target->task.proc->cred;

        if (!a || !b || (a->euid != b->euid && a->euid != b->uid &&
                         a->euid != b->suid))
        {
            pthread_mutex_unlock(&sched_mtx);
            return -EPERM;
        }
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
    if (!task->proc->objects || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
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

/* ------------------------------------------------------------------ */
/* Test payload object type with exact live-object accounting          */
/* ------------------------------------------------------------------ */

typedef struct token_body
{
    uint32_t tag;
} token_body_t;

static volatile int g_live_tokens = 0;

static void token_destroy(object_header_t *obj)
{
    (void)obj;
    __atomic_sub_fetch(&g_live_tokens, 1, __ATOMIC_ACQ_REL);
}

static object_type_t token_type = {
    .name = "test_token",
    .parse = NULL,
    .destroy = token_destroy,
};

static object_header_t *make_token_obj(uint32_t tag)
{
    object_security_t sec;
    object_security_init(&sec, 0, 0, 0777);
    object_header_t *obj = object_create(&token_type, sizeof(token_body_t), &sec);
    if (!obj)
        abort();
    ((token_body_t *)object_body(obj))->tag = tag;
    __atomic_add_fetch(&g_live_tokens, 1, __ATOMIC_ACQ_REL);
    return obj;
}

static int install_token_fd(uint32_t tag, uint32_t rights,
                            object_header_t **out_peek)
{
    object_header_t *obj = make_token_obj(tag);
    if (out_peek)
        *out_peek = obj;
    int fd = fd_install_object(obj, rights);
    if (fd < 0)
        object_dereference(obj);
    return fd;
}

static uint32_t token_tag_of_fd(int fd)
{
    object_header_t *obj = fd_get_object(fd, 0);
    if (!obj || obj->type != &token_type)
    {
        object_dereference(obj);
        return 0;
    }
    uint32_t tag = ((token_body_t *)object_body(obj))->tag;
    object_dereference(obj);
    return tag;
}

static void msg_init(mupix_ipc_msg_t *m, uint32_t proto)
{
    memset(m, 0, sizeof(*m));
    m->size = sizeof(*m);
    m->version = MUPIX_IPC_V2_VERSION;
    m->proto = proto;
    m->cap_fd = -1;
    m->cap_rights = MUPIX_IPC_RIGHTS_SAME;
}

/* ------------------------------------------------------------------ */
/* Test 1: ABI layout & header validation                              */
/* ------------------------------------------------------------------ */

static void test_abi_layout(void)
{
    TEST_BEGIN("IPC v2 ABI layout and header validation");

    TEST_ASSERT_EQ(sizeof(mupix_ipc_msg_t), 64u, "sizeof(mupix_ipc_msg_t) == 64");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, size), 0u, "offset size == 0");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, version), 4u, "offset version == 4");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, flags), 8u, "offset flags == 8");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, proto), 12u, "offset proto == 12");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, cap_fd), 16u, "offset cap_fd == 16");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, cap_rights), 20u, "offset cap_rights == 20");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, deadline_ns), 24u, "offset deadline_ns == 24");
    TEST_ASSERT_EQ(offsetof(mupix_ipc_msg_t, words), 32u, "offset words == 32");

    process_t *p = host_proc_create(0);
    host_task_t *t = host_task_attach(p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT(ep >= 0, "endpoint created");

    mupix_ipc_msg_t m;
    msg_init(&m, 1);
    m.size = 60;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EINVAL, "bad size rejected");

    msg_init(&m, 1);
    m.version = 1;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EINVAL, "bad version rejected");

    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_PEER;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EINVAL, "PEER is receive-only");
    TEST_ASSERT_EQ(ipc_call_v2(ep, &m), -EINVAL, "caller cannot set PEER");
    m.flags = (1u << 16);
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &m), -EINVAL, "unknown flag rejected");

    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_call_v2(ep, &m), -EINVAL, "NONBLOCK on call rejected");
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EAGAIN, "NONBLOCK send with no recv -> EAGAIN");
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &m), -EAGAIN, "NONBLOCK recv with no send -> EAGAIN");

    fd_close(ep);
    host_task_detach(t);
    host_proc_destroy(p);
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 2: Granular capability rights & host_open() protection      */
/* ------------------------------------------------------------------ */

static void test_rights_and_service_open(void)
{
    TEST_BEGIN("Granular rights and service_open RECV protection");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);

    int ep = ipc_endpoint_create(0);
    TEST_ASSERT(ep >= 0, "server endpoint created");
    TEST_ASSERT_EQ(host_publish(ep, "svc_rights", NULL), 0, "service published");

    /* Client process opens service */
    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_t = host_task_attach(cli_p);

    TEST_ASSERT_EQ(host_open("svc_rights", OBJECT_ACCESS_IPC_RECV), -EACCES,
                   "service_open refuses IPC_RECV");
    TEST_ASSERT_EQ(host_open("svc_rights", OBJECT_ACCESS_ALL), -EACCES,
                   "service_open refuses ACCESS_ALL (includes IPC_RECV)");

    int cli_fd = host_open("svc_rights", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(cli_fd >= 0, "service_open grants IPC_CALL");

    mupix_ipc_msg_t m;
    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_recv_v2(cli_fd, &m), -EACCES,
                   "client cannot hijack receive queue (-EACCES)");
    TEST_ASSERT_EQ(ipc_send_v2(cli_fd, &m), -EACCES,
                   "CALL-only client cannot send_v2 (-EACCES)");

    /* Wrong object type -> -EINVAL */
    int tok_fd = install_token_fd(99, OBJECT_ACCESS_ALL, NULL);
    TEST_ASSERT_EQ(ipc_recv_v2(tok_fd, &m), -EINVAL, "non-endpoint fd -> EINVAL");
    TEST_ASSERT_EQ(ipc_call_v2(tok_fd, &m), -EINVAL, "call on non-endpoint -> EINVAL");
    fd_close(tok_fd);
    fd_close(cli_fd);

    host_task_detach(cli_t);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked token objects");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 3: Two concurrent clients with capability transfer             */
/* ------------------------------------------------------------------ */

struct two_cli_ctx
{
    process_t *proc;
    int cli_fd;
    uint32_t id;
    int rc;
    uint64_t reply_w0;
    uint32_t reply_tag;
};

static void *two_cli_worker(void *arg)
{
    struct two_cli_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);

    int cap = install_token_fd(0x100u + ctx->id,
                               OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE |
                               OBJECT_ACCESS_TRANSFER, NULL);
    mupix_ipc_msg_t m;
    msg_init(&m, 0x42u);
    m.words[0] = (uint64_t)ctx->id;
    m.words[1] = 0x1122334455667788ULL + ctx->id;
    m.cap_fd = cap;
    m.cap_rights = OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER;

    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    if (ctx->rc == 0)
    {
        ctx->reply_w0 = m.words[0];
        if (m.cap_fd >= 0)
        {
            ctx->reply_tag = token_tag_of_fd(m.cap_fd);
            fd_close(m.cap_fd);
        }
    }

    /* Sender's original fd must still be open and usable! */
    if (token_tag_of_fd(cap) != 0x100u + ctx->id)
        ctx->rc = -EIO;
    fd_close(cap);
    fd_close(ctx->cli_fd);
    host_task_detach(t);
    return NULL;
}

static void test_two_concurrent_clients_with_caps(void)
{
    TEST_BEGIN("Two concurrent clients with capability transfer");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_two", NULL), 0, "publish svc_two");

    struct two_cli_ctx c[2];
    pthread_t th[2];

    for (int i = 0; i < 2; i++)
    {
        c[i].proc = host_proc_create(100 + i);
        host_task_t *tmp = host_task_attach(c[i].proc);
        c[i].cli_fd = host_open("svc_two", OBJECT_ACCESS_IPC_CALL);
        TEST_ASSERT(c[i].cli_fd >= 0, "client opened svc_two");
        host_task_detach(tmp);
        c[i].id = (uint32_t)(i + 1);
        c[i].rc = -999;
        c[i].reply_w0 = 0;
        c[i].reply_tag = 0;
        pthread_create(&th[i], NULL, two_cli_worker, &c[i]);
    }

    tls_host_task = srv_t;
    for (int i = 0; i < 2; i++)
    {
        mupix_ipc_msg_t req;
        msg_init(&req, 0);
        req.flags = MUPIX_IPC_FLAG_PEER;
        TEST_ASSERT_EQ(ipc_recv_v2(ep, &req), 0, "server recv_v2 ok");
        TEST_ASSERT_EQ(req.proto, 0x42u, "proto matches");
        uint32_t cid = (uint32_t)req.words[0];
        TEST_ASSERT(cid == 1 || cid == 2, "valid client id");
        if (cid == 1 || cid == 2)
        {
            TEST_ASSERT_EQ(req.deadline_ns >> 32, c[cid - 1].proc->cred->euid, "authenticated UID");
            TEST_ASSERT_EQ((uint32_t)req.deadline_ns, c[cid - 1].proc->pid, "authenticated PID");
        }
        TEST_ASSERT_EQ(req.words[1], 0x1122334455667788ULL + cid, "64-bit word intact");
        TEST_ASSERT(req.cap_fd >= 0, "received capability fd");
        TEST_ASSERT_EQ(token_tag_of_fd(req.cap_fd), 0x100u + cid, "cap tag matches client");

        /* Attenuated rights: READ|TRANSFER only, WRITE must fail with EACCES */
        object_header_t *tmp_obj = NULL;
        TEST_ASSERT_EQ(fd_get_object_err(req.cap_fd, OBJECT_ACCESS_WRITE, &tmp_obj),
                       -EACCES, "attenuated cap refuses WRITE");
        fd_close(req.cap_fd);

        int rep_cap = install_token_fd(0x200u + cid,
                                       OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                       NULL);
        mupix_ipc_msg_t rep;
        msg_init(&rep, 0x99u);
        rep.words[0] = 1000u + cid;
        rep.cap_fd = rep_cap;
        rep.cap_rights = OBJECT_ACCESS_READ;
        TEST_ASSERT_EQ(ipc_reply_v2(&rep), 0, "server reply_v2 ok");
        fd_close(rep_cap);
    }

    for (int i = 0; i < 2; i++)
    {
        pthread_join(th[i], NULL);
        TEST_ASSERT_EQ(c[i].rc, 0, "client call succeeded");
        TEST_ASSERT_EQ(c[i].reply_w0, 1000u + c[i].id, "reply routed to right client");
        TEST_ASSERT_EQ(c[i].reply_tag, 0x200u + c[i].id, "reply cap routed to right client");
        host_proc_destroy(c[i].proc);
    }

    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens after 2-client call/reply");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 4: Close & reuse numeric FD while message is queued            */
/* ------------------------------------------------------------------ */

struct reuse_ctx
{
    process_t *proc;
    int cli_fd;
    int cap_fd;
    volatile int started;
    int rc;
};

static void *reuse_caller_thread(void *arg)
{
    struct reuse_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);

    mupix_ipc_msg_t m;
    msg_init(&m, 7);
    m.cap_fd = ctx->cap_fd;
    m.cap_rights = OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER;
    __atomic_store_n(&ctx->started, 1, __ATOMIC_RELEASE);

    /* Blocks on v2_senders because server has not called recv_v2 yet. */
    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    host_task_detach(t);
    return NULL;
}

static void test_close_and_reuse_fd_while_queued(void)
{
    TEST_BEGIN("Close and reuse numeric FD while queued preserves original object");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_reuse", NULL), 0, "publish svc_reuse");

    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_main = host_task_attach(cli_p);
    int cli_fd = host_open("svc_reuse", OBJECT_ACCESS_IPC_CALL);
    int cap_fd = install_token_fd(0xAAAAu,
                                  OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                  NULL);
    TEST_ASSERT(cap_fd >= 0, "installed original token obj1");

    struct reuse_ctx ctx = { cli_p, cli_fd, cap_fd, 0, -999 };
    pthread_t th;
    pthread_create(&th, NULL, reuse_caller_thread, &ctx);

    while (!__atomic_load_n(&ctx.started, __ATOMIC_ACQUIRE))
        sched_yield();
    /* Give caller time to pin cap_obj and block on ep->v2_senders. */
    host_sleep_ms(20);

    /* Sibling thread in SAME process closes cap_fd and reuses the EXACT fd! */
    TEST_ASSERT_EQ(fd_close(cap_fd), 0, "closed numeric cap_fd while queued");
    int reused_fd = install_token_fd(0xBBBBu,
                                     OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                     NULL);
    TEST_ASSERT_EQ(reused_fd, cap_fd, "new obj2 reused exact numeric fd");

    /* Now server receives: MUST receive original 0xAAAA, NOT 0xBBBB! */
    tls_host_task = srv_t;
    mupix_ipc_msg_t req;
    msg_init(&req, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &req), 0, "server recv_v2 ok");
    TEST_ASSERT(req.cap_fd >= 0, "server received pinned cap");
    TEST_ASSERT_EQ(token_tag_of_fd(req.cap_fd), 0xAAAAu,
                   "received original pinned object despite fd close+reuse");
    fd_close(req.cap_fd);

    mupix_ipc_msg_t rep;
    msg_init(&rep, 0);
    TEST_ASSERT_EQ(ipc_reply_v2(&rep), 0, "server reply_v2 ok");

    pthread_join(th, NULL);
    TEST_ASSERT_EQ(ctx.rc, 0, "caller call_v2 succeeded");

    tls_host_task = cli_main;
    TEST_ASSERT_EQ(token_tag_of_fd(reused_fd), 0xBBBBu, "reused fd still holds obj2");
    fd_close(reused_fd);
    fd_close(cli_fd);
    host_task_detach(cli_main);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 5: Capability rights escalation & TRANSFER enforcement         */
/* ------------------------------------------------------------------ */

static void test_cap_transfer_rights_enforcement(void)
{
    TEST_BEGIN("Capability transfer rights subset & TRANSFER check");

    process_t *p = host_proc_create(0);
    host_task_t *t = host_task_attach(p);
    int ep = ipc_endpoint_create(0);

    /* Missing TRANSFER bit -> -EACCES */
    int no_xfer = install_token_fd(1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    mupix_ipc_msg_t m;
    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    m.cap_fd = no_xfer;
    m.cap_rights = MUPIX_IPC_RIGHTS_SAME;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EACCES, "non-transferable fd rejected");

    /* Attempted rights escalation (asking WRITE on READ|TRANSFER) -> -EACCES */
    int ro_xfer = install_token_fd(2, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER, NULL);
    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    m.cap_fd = ro_xfer;
    m.cap_rights = OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EACCES, "rights escalation rejected");

    /* Bad cap_fd -> -EBADF */
    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    m.cap_fd = 55;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EBADF, "closed cap_fd -> EBADF");

    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    m.cap_fd = -2;
    TEST_ASSERT_EQ(ipc_send_v2(ep, &m), -EBADF, "negative cap_fd != -1 -> EBADF");

    fd_close(no_xfer);
    fd_close(ro_xfer);
    fd_close(ep);
    host_task_detach(t);
    host_proc_destroy(p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 6: Full receiver FD table (-EMFILE) in both orderings          */
/* ------------------------------------------------------------------ */

struct emfile_ctx
{
    process_t *proc;
    int fd;
    int is_recv;
    int cap_fd;
    int rc;
};

static void *emfile_worker(void *arg)
{
    struct emfile_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    mupix_ipc_msg_t m;
    msg_init(&m, 3);
    if (ctx->is_recv)
    {
        ctx->rc = ipc_recv_v2(ctx->fd, &m);
    }
    else
    {
        m.cap_fd = ctx->cap_fd;
        m.cap_rights = OBJECT_ACCESS_READ;
        ctx->rc = ipc_call_v2(ctx->fd, &m);
    }
    host_task_detach(t);
    return NULL;
}

static void test_emfile_full_receiver_table(void)
{
    TEST_BEGIN("Full receiver FD table (-EMFILE) without leaking refs");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_emfile", NULL), 0, "publish svc_emfile");

    /*
     * Fill remaining handle slots of srv_p: OBJECT_HANDLE_TABLE_CAPACITY is 64
     * with slot 0 reserved (63 usable handles: 1 endpoint + 62 fillers).
     */
    int filler[FD_MAX];
    int nfill = 0;
    for (;;)
    {
        int fd = install_token_fd(77, OBJECT_ACCESS_READ, NULL);
        if (fd < 0)
            break;
        filler[nfill++] = fd;
    }
    TEST_ASSERT_EQ(nfill, OBJECT_HANDLE_TABLE_CAPACITY - 2,
                   "server handle table completely full (63/63 usable slots)");

    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_t = host_task_attach(cli_p);
    int cli_fd = host_open("svc_emfile", OBJECT_ACCESS_IPC_CALL);
    object_header_t *sent_obj = NULL;
    int cap_fd = install_token_fd(0x5555u, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                  &sent_obj);
    TEST_ASSERT_EQ(sent_obj->ref_count, 1u, "sent_obj starts at ref_count == 1");

    /* Ordering A: sender queues first, then full receiver calls recv_v2 */
    struct emfile_ctx sctx = { cli_p, cli_fd, 0, cap_fd, -999 };
    pthread_t th;
    pthread_create(&th, NULL, emfile_worker, &sctx);
    host_sleep_ms(15);

    tls_host_task = srv_t;
    mupix_ipc_msg_t rmsg;
    msg_init(&rmsg, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &rmsg), -EMFILE, "ordering A: recv_v2 -> EMFILE");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(sctx.rc, -EMFILE, "ordering A: call_v2 -> EMFILE");
    TEST_ASSERT_EQ(sent_obj->ref_count, 1u, "ordering A: zero leaked ref on sent_obj");

    /* Ordering B: full receiver blocks first, then sender calls call_v2 */
    struct emfile_ctx rctx = { srv_p, ep, 1, -1, -999 };
    pthread_create(&th, NULL, emfile_worker, &rctx);
    host_sleep_ms(15);

    tls_host_task = cli_t;
    mupix_ipc_msg_t cmsg;
    msg_init(&cmsg, 3);
    cmsg.cap_fd = cap_fd;
    cmsg.cap_rights = OBJECT_ACCESS_READ;
    TEST_ASSERT_EQ(ipc_call_v2(cli_fd, &cmsg), -EMFILE, "ordering B: call_v2 -> EMFILE");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(rctx.rc, -EMFILE, "ordering B: recv_v2 -> EMFILE");
    TEST_ASSERT_EQ(sent_obj->ref_count, 1u, "ordering B: zero leaked ref on sent_obj");

    fd_close(cap_fd);
    fd_close(cli_fd);
    host_task_detach(cli_t);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    for (int i = 0; i < nfill; i++)
        fd_close(filler[i]);
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens after EMFILE tests");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 7: Bad user output buffer (-EFAULT) rollback                   */
/* ------------------------------------------------------------------ */

struct efault_cli_ctx
{
    process_t *proc;
    int cli_fd;
    int cap_fd;
    int fail_reply_copy;
    int rc;
};

static void *efault_cli_worker(void *arg)
{
    struct efault_cli_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    mupix_ipc_msg_t m;
    msg_init(&m, 9);
    m.cap_fd = ctx->cap_fd;
    m.cap_rights = OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER;
    if (ctx->fail_reply_copy)
        tls_fail_next_copy_to_user = 1;
    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    host_task_detach(t);
    return NULL;
}

static void test_efault_copy_to_user_rollback(void)
{
    TEST_BEGIN("Bad output buffer (-EFAULT) rolls back receiver FD and unblocks caller");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_efault", NULL), 0, "publish svc_efault");

    /* Upfront bad user pointer */
    TEST_ASSERT_EQ(ipc_recv_v2(ep, (mupix_ipc_msg_t *)BAD_USER_PTR), -EFAULT,
                   "upfront bad recv ptr -> EFAULT");
    TEST_ASSERT_EQ(ipc_call_v2(ep, (mupix_ipc_msg_t *)BAD_USER_PTR), -EFAULT,
                   "upfront bad call ptr -> EFAULT");

    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_t = host_task_attach(cli_p);
    int cli_fd = host_open("svc_efault", OBJECT_ACCESS_IPC_CALL);
    object_header_t *cap_obj = NULL;
    int cap_fd = install_token_fd(0xEFA1u, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                  &cap_obj);

    /* Case A: copy_to_user faults AFTER fd installation in ipc_recv_v2 */
    struct efault_cli_ctx ctx = { cli_p, cli_fd, cap_fd, 0, -999 };
    pthread_t th;
    pthread_create(&th, NULL, efault_cli_worker, &ctx);
    host_sleep_ms(15);

    tls_host_task = srv_t;
    uint32_t srv_handles_before = srv_p->objects->count;
    mupix_ipc_msg_t rmsg;
    msg_init(&rmsg, 0);
    tls_fail_next_copy_to_user = 1;
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &rmsg), -EFAULT, "recv_v2 fault -> EFAULT");
    TEST_ASSERT_EQ(srv_p->objects->count, srv_handles_before,
                   "receiver FD slot rolled back cleanly on EFAULT");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(ctx.rc, -EPIPE, "caller aborted cleanly instead of hanging");
    TEST_ASSERT_EQ(cap_obj->ref_count, 1u, "zero leaked ref after recv EFAULT");

    /* Case B: copy_to_user faults AFTER reply cap installation in ipc_call_v2 */
    struct efault_cli_ctx ctx2 = { cli_p, cli_fd, -1, 1, -999 };
    uint32_t cli_handles_before = cli_p->objects->count;
    pthread_create(&th, NULL, efault_cli_worker, &ctx2);
    host_sleep_ms(15);

    tls_host_task = srv_t;
    msg_init(&rmsg, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &rmsg), 0, "server recv_v2 ok");
    object_header_t *rep_obj = NULL;
    int rep_cap = install_token_fd(0xEFA2u, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                   &rep_obj);
    mupix_ipc_msg_t rep;
    msg_init(&rep, 1);
    rep.cap_fd = rep_cap;
    rep.cap_rights = OBJECT_ACCESS_READ;
    TEST_ASSERT_EQ(ipc_reply_v2(&rep), 0, "server reply_v2 ok");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(ctx2.rc, -EFAULT, "caller copy_to_user fault -> EFAULT");
    TEST_ASSERT_EQ(cli_p->objects->count, cli_handles_before,
                   "caller reply FD rolled back on EFAULT");
    TEST_ASSERT_EQ(rep_obj->ref_count, 1u, "zero leaked ref on reply cap");

    fd_close(rep_cap);
    tls_host_task = cli_t;
    fd_close(cap_fd);
    fd_close(cli_fd);
    host_task_detach(cli_t);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens after EFAULT tests");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 8: Monotonic timeout (-ETIMEDOUT) & late reply (-EPIPE)        */
/* ------------------------------------------------------------------ */

struct timeout_ctx
{
    process_t *proc;
    int cli_fd;
    int cap_fd;
    uint64_t timeout_ns;
    int rc;
};

static void *timeout_caller(void *arg)
{
    struct timeout_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    mupix_ipc_msg_t m;
    msg_init(&m, 11);
    m.cap_fd = ctx->cap_fd;
    m.deadline_ns = ctx->timeout_ns;
    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    host_task_detach(t);
    return NULL;
}

static void test_timeout_and_late_reply(void)
{
    TEST_BEGIN("Monotonic timeout (-ETIMEDOUT) and late reply (-EPIPE)");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_tmo", NULL), 0, "publish svc_tmo");

    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_t = host_task_attach(cli_p);
    int cli_fd = host_open("svc_tmo", OBJECT_ACCESS_IPC_CALL);

    /* Past ABSTIME -> immediate -ETIMEDOUT without delivering */
    mupix_ipc_msg_t m;
    msg_init(&m, 1);
    m.flags = MUPIX_IPC_FLAG_ABSTIME;
    m.deadline_ns = 1; /* way in the past */
    TEST_ASSERT_EQ(ipc_call_v2(cli_fd, &m), -ETIMEDOUT,
                   "past ABSTIME returns -ETIMEDOUT immediately");

    /* Pre-delivery relative timeout (20ms): request must never reach server */
    int cap_pre = install_token_fd(0x7101u, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                   NULL);
    msg_init(&m, 2);
    m.cap_fd = cap_pre;
    m.deadline_ns = 20ULL * 1000000ULL;
    TEST_ASSERT_EQ(ipc_call_v2(cli_fd, &m), -ETIMEDOUT,
                   "pre-delivery relative timeout -> ETIMEDOUT");
    fd_close(cap_pre);

    tls_host_task = srv_t;
    msg_init(&m, 0);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &m), -EAGAIN,
                   "pre-delivery timed-out request did not reach server");

    /* Post-delivery timeout: server takes call, client times out, late reply -> EPIPE */
    struct timeout_ctx ctx = { cli_p, cli_fd, -1, 30ULL * 1000000ULL, -999 };
    pthread_t th;
    pthread_create(&th, NULL, timeout_caller, &ctx);

    msg_init(&m, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &m), 0, "server received call");

    /* Wait for caller to time out */
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(ctx.rc, -ETIMEDOUT, "post-delivery caller timed out");

    int late_cap = install_token_fd(0x7102u, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER,
                                    NULL);
    mupix_ipc_msg_t rep;
    msg_init(&rep, 0);
    rep.cap_fd = late_cap;
    TEST_ASSERT_EQ(ipc_reply_v2(&rep), -EPIPE, "late reply rejected with -EPIPE");
    fd_close(late_cap);

    tls_host_task = cli_t;
    fd_close(cli_fd);
    host_task_detach(cli_t);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens after timeout tests");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 9: Concurrent ipc_cancel vs ipc_reply_v2 stress race           */
/* ------------------------------------------------------------------ */

struct race_ctx
{
    process_t *proc;
    int cli_fd;
    volatile uint32_t tid;
    int rc;
};

static void *race_caller(void *arg)
{
    struct race_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    __atomic_store_n(&ctx->tid, t->task.pid, __ATOMIC_RELEASE);

    mupix_ipc_msg_t m;
    msg_init(&m, 0x55u);
    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    host_task_detach(t);
    return NULL;
}

struct canceler_ctx
{
    process_t *proc;
    uint32_t target_tid;
    int rc;
};

static void *race_canceler(void *arg)
{
    struct canceler_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    ctx->rc = ipc_cancel(ctx->target_tid);
    host_task_detach(t);
    return NULL;
}

static void test_cancel_and_race_with_reply(void)
{
    TEST_BEGIN("ipc_cancel pre/post-delivery and 200x cancel-vs-reply race");

    process_t *srv_p = host_proc_create(0);
    host_task_t *srv_t = host_task_attach(srv_p);
    int ep = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep, "svc_cancel", NULL), 0, "publish svc_cancel");

    process_t *cli_p = host_proc_create(0);
    host_task_t *cli_t = host_task_attach(cli_p);
    int cli_fd = host_open("svc_cancel", OBJECT_ACCESS_IPC_CALL);

    /* 1. Pre-delivery cancel: request never reaches server */
    struct race_ctx rctx = { cli_p, cli_fd, 0, -999 };
    pthread_t cth;
    pthread_create(&cth, NULL, race_caller, &rctx);
    while (__atomic_load_n(&rctx.tid, __ATOMIC_ACQUIRE) == 0)
        sched_yield();
    host_sleep_ms(10);
    TEST_ASSERT_EQ(ipc_cancel(rctx.tid), 0, "pre-delivery ipc_cancel ok");
    pthread_join(cth, NULL);
    TEST_ASSERT_EQ(rctx.rc, -ECANCELED, "pre-delivery caller got -ECANCELED");

    tls_host_task = srv_t;
    mupix_ipc_msg_t chk;
    msg_init(&chk, 0);
    chk.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_recv_v2(ep, &chk), -EAGAIN,
                   "canceled pre-delivery request never reached server");

    /* 2. 200 iterations of simultaneous ipc_cancel vs ipc_reply_v2 */
    int reply_wins = 0;
    int cancel_wins = 0;
    int mismatch = 0;

    for (int iter = 0; iter < 200; iter++)
    {
        struct race_ctx call_c = { cli_p, cli_fd, 0, -999 };
        pthread_t t_call, t_cancel;
        pthread_create(&t_call, NULL, race_caller, &call_c);

        tls_host_task = srv_t;
        mupix_ipc_msg_t req;
        msg_init(&req, 0);
        if (ipc_recv_v2(ep, &req) != 0)
        {
            mismatch++;
            break;
        }

        uint32_t ctid = __atomic_load_n(&call_c.tid, __ATOMIC_ACQUIRE);
        struct canceler_ctx can_c = { cli_p, ctid, -999 };
        pthread_create(&t_cancel, NULL, race_canceler, &can_c);

        if ((iter & 1) == 0)
            sched_yield();

        mupix_ipc_msg_t rep;
        msg_init(&rep, 0xAAu);
        int rep_rc = ipc_reply_v2(&rep);

        pthread_join(t_cancel, NULL);
        pthread_join(t_call, NULL);

        if (call_c.rc == 0 && rep_rc == 0)
            reply_wins++;
        else if (call_c.rc == -ECANCELED && rep_rc == -EPIPE)
            cancel_wins++;
        else
            mismatch++;
    }

    TEST_ASSERT_EQ(mismatch, 0, "every cancel-vs-reply race had exact single winner");
    TEST_ASSERT(reply_wins + cancel_wins == 200, "all 200 races completed cleanly");

    /* Invalid TID -> -ESRCH */
    TEST_ASSERT_EQ(ipc_cancel(999999u), -ESRCH, "cancel unknown tid -> ESRCH");

    tls_host_task = cli_t;
    fd_close(cli_fd);
    host_task_detach(cli_t);
    host_proc_destroy(cli_p);

    tls_host_task = srv_t;
    fd_close(ep);
    host_task_detach(srv_t);
    host_proc_destroy(srv_p);
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 10: Server death (-EPIPE), /services republish & late reply    */
/* ------------------------------------------------------------------ */

struct death_cli_ctx
{
    process_t *proc;
    int cli_fd;
    int cap_fd;
    int rc;
};

static void *death_cli_worker(void *arg)
{
    struct death_cli_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    mupix_ipc_msg_t m;
    msg_init(&m, 1);
    m.cap_fd = ctx->cap_fd;
    m.cap_rights = OBJECT_ACCESS_READ;
    ctx->rc = ipc_call_v2(ctx->cli_fd, &m);
    host_task_detach(t);
    return NULL;
}

static void test_server_death_epipe_and_republish(void)
{
    TEST_BEGIN("Server death wakes callers with -EPIPE and allows immediate republish");

    process_t *srv1_p = host_proc_create(0);
    host_task_t *srv1_t = host_task_attach(srv1_p);
    int ep1 = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep1, "svc_live", NULL), 0, "server1 published svc_live");

    /* Two clients open svc_live */
    process_t *c1_p = host_proc_create(0);
    host_task_t *c1_t = host_task_attach(c1_p);
    int c1_fd = host_open("svc_live", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(c1_fd >= 0, "client1 opened svc_live");

    process_t *c2_p = host_proc_create(0);
    host_task_t *c2_t = host_task_attach(c2_p);
    int c2_fd = host_open("svc_live", OBJECT_ACCESS_IPC_CALL);
    int c2_cap = install_token_fd(0xDEADu, OBJECT_ACCESS_READ | OBJECT_ACCESS_TRANSFER, NULL);
    TEST_ASSERT(c2_fd >= 0, "client2 opened svc_live");

    /* Client 1 calls and server1 receives (client1 now awaits reply). */
    struct death_cli_ctx d1 = { c1_p, c1_fd, -1, -999 };
    pthread_t t1, t2;
    pthread_create(&t1, NULL, death_cli_worker, &d1);

    tls_host_task = srv1_t;
    mupix_ipc_msg_t req;
    msg_init(&req, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ep1, &req), 0, "server1 received client1 call");

    /* Client 2 calls with a capability and blocks on v2_senders. */
    struct death_cli_ctx d2 = { c2_p, c2_fd, c2_cap, -999 };
    pthread_create(&t2, NULL, death_cli_worker, &d2);
    host_sleep_ms(15);

    /* Server1 closes its last RECV handle -> endpoint dies immediately! */
    TEST_ASSERT_EQ(fd_close(ep1), 0, "server1 closed ep1");

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    TEST_ASSERT_EQ(d1.rc, -EPIPE, "awaiting-reply client1 woke with -EPIPE");
    TEST_ASSERT_EQ(d2.rc, -EPIPE, "queued-sender client2 woke with -EPIPE");

    /* Old generation late reply from server1 is rejected with -EPIPE! */
    mupix_ipc_msg_t late;
    msg_init(&late, 0);
    TEST_ASSERT_EQ(ipc_reply_v2(&late), -EPIPE, "old-generation late reply -> EPIPE");

    /* Stale client1 handle still returns -EPIPE */
    tls_host_task = c1_t;
    msg_init(&req, 0);
    TEST_ASSERT_EQ(ipc_call_v2(c1_fd, &req), -EPIPE, "stale client1 handle -> EPIPE");

    /* Server2 can IMMEDIATELY republish "svc_live" even while c1_fd/c2_fd are open! */
    process_t *srv2_p = host_proc_create(0);
    host_task_t *srv2_t = host_task_attach(srv2_p);
    int ep2 = ipc_endpoint_create(0);
    TEST_ASSERT_EQ(host_publish(ep2, "svc_live", NULL), 0,
                   "server2 republished svc_live while stale client handles exist");

    int c3_fd = host_open("svc_live", OBJECT_ACCESS_IPC_CALL);
    TEST_ASSERT(c3_fd >= 0, "new client opened generation-2 svc_live");
    fd_close(c3_fd);
    fd_close(ep2);
    host_task_detach(srv2_t);
    host_proc_destroy(srv2_p);

    tls_host_task = c1_t;
    fd_close(c1_fd);
    host_task_detach(c1_t);
    host_proc_destroy(c1_p);

    tls_host_task = c2_t;
    fd_close(c2_cap);
    fd_close(c2_fd);
    host_task_detach(c2_t);
    host_proc_destroy(c2_p);

    tls_host_task = srv1_t;
    host_task_detach(srv1_t);
    host_proc_destroy(srv1_p);
    TEST_ASSERT_EQ(g_live_tokens, 0, "zero leaked tokens after server death");
    TEST_END();
}

/* ------------------------------------------------------------------ */
/* Test 11: In-flight RECV capability handoff & double-recv -EBUSY     */
/* ------------------------------------------------------------------ */

struct handoff_ctx
{
    process_t *proc;
    int ctrl_fd;
    int child_ep_fd;
    volatile int started;
    int rc;
};

static void *handoff_sender(void *arg)
{
    struct handoff_ctx *ctx = arg;
    host_task_t *t = host_task_attach(ctx->proc);
    mupix_ipc_msg_t m;
    msg_init(&m, 0x10u);
    m.cap_fd = ctx->child_ep_fd;
    m.cap_rights = MUPIX_IPC_RIGHTS_SAME;
    __atomic_store_n(&ctx->started, 1, __ATOMIC_RELEASE);
    ctx->rc = ipc_send_v2(ctx->ctrl_fd, &m);
    host_task_detach(t);
    return NULL;
}

static void test_inflight_recv_handoff_and_busy(void)
{
    TEST_BEGIN("In-flight RECV endpoint handoff and -EBUSY/-EINVAL reply rules");

    process_t *p = host_proc_create(0);
    host_task_t *t = host_task_attach(p);
    int ctrl_ep = ipc_endpoint_create(0);
    int child_ep = ipc_endpoint_create(0);

    /* No pending reply -> ipc_reply_v2 returns -EINVAL */
    mupix_ipc_msg_t m;
    msg_init(&m, 0);
    TEST_ASSERT_EQ(ipc_reply_v2(&m), -EINVAL, "reply with no owed call -> EINVAL");

    /* Send child_ep (with RECV) over ctrl_ep, then close sender's copy while queued! */
    struct handoff_ctx hctx = { p, ctrl_ep, child_ep, 0, -999 };
    pthread_t th;
    pthread_create(&th, NULL, handoff_sender, &hctx);
    while (!__atomic_load_n(&hctx.started, __ATOMIC_ACQUIRE))
        sched_yield();
    host_sleep_ms(15);

    /* Close original child_ep while its RECV cap is in flight! */
    TEST_ASSERT_EQ(fd_close(child_ep), 0, "closed sender's child_ep while in flight");

    /* Receive it on ctrl_ep -> child_ep MUST still be alive (not EPIPE)! */
    msg_init(&m, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(ctrl_ep, &m), 0, "received in-flight RECV endpoint");
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(hctx.rc, 0, "send_v2 succeeded");
    TEST_ASSERT(m.cap_fd >= 0, "got transferred child_ep fd");

    int received_ep = m.cap_fd;
    msg_init(&m, 0);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_recv_v2(received_ep, &m), -EAGAIN,
                   "transferred child_ep is ALIVE (EAGAIN, not EPIPE)");

    /* Double recv while owing a reply must return -EBUSY. */
    struct death_cli_ctx busy_c = { p, received_ep, -1, -999 };
    pthread_t bth;
    pthread_create(&bth, NULL, death_cli_worker, &busy_c);
    msg_init(&m, 0);
    TEST_ASSERT_EQ(ipc_recv_v2(received_ep, &m), 0, "first recv_v2 of call ok");
    msg_init(&m, 0);
    m.flags = MUPIX_IPC_FLAG_NONBLOCK;
    TEST_ASSERT_EQ(ipc_recv_v2(received_ep, &m), -EBUSY,
                   "second recv_v2 while owing reply -> EBUSY");
    msg_init(&m, 0);
    TEST_ASSERT_EQ(ipc_reply_v2(&m), 0, "reply_v2 completes call");
    TEST_ASSERT_EQ(ipc_reply_v2(&m), -EINVAL, "duplicate second reply_v2 -> EINVAL");
    pthread_join(bth, NULL);
    TEST_ASSERT_EQ(busy_c.rc, 0, "caller completed cleanly");

    fd_close(received_ep);
    fd_close(ctrl_ep);
    host_task_detach(t);
    host_proc_destroy(p);
    TEST_END();
}

static void test_registry_lifetime(void)
{
    TEST_BEGIN("0.9-E registry generations and endpoint accounting");
    host_registry_sweep();
    process_t *p = host_proc_create(0);
    host_task_t *task = host_task_attach(p);
    int baseline = g_live_kmallocs;
    uint32_t old = 0;
    int rounds = 0;
    for (; rounds < 100; rounds++)
    {
        int ep = ipc_endpoint_create(0);
        uint32_t gen = 0;
        if (ep < 0 || host_publish(ep, "cycle", &gen) < 0 || gen <= old ||
            registry_remove(&host_registry, "cycle", p->pid, old) != -EACCES)
            break;
        int client = host_open("cycle", OBJECT_ACCESS_IPC_CALL);
        if (client < 0 || fd_close(ep) < 0 ||
            host_open("cycle", OBJECT_ACCESS_IPC_CALL) != -ENOENT ||
            fd_close(client) < 0 || p->objects->count || g_live_kmallocs != baseline)
            break;
        old = gen;
    }
    TEST_ASSERT_EQ(rounds, 100, "all generations returned to handle and allocation baseline");
    host_task_detach(task);
    host_proc_destroy(p);
    host_registry_sweep();
}

int main(void)
{
    TEST_ASSERT_EQ(object_init(), OBJ_OK, "object_init");
    host_registry_sweep();
    int baseline_allocs = __atomic_load_n(&g_live_kmallocs, __ATOMIC_ACQUIRE);

    test_abi_layout();
    test_rights_and_service_open();
    test_two_concurrent_clients_with_caps();
    test_close_and_reuse_fd_while_queued();
    test_cap_transfer_rights_enforcement();
    test_emfile_full_receiver_table();
    test_efault_copy_to_user_rollback();
    test_timeout_and_late_reply();
    test_cancel_and_race_with_reply();
    test_server_death_epipe_and_republish();
    test_inflight_recv_handoff_and_busy();
    test_registry_lifetime();

    TEST_ASSERT_EQ(__atomic_load_n(&g_live_kmallocs, __ATOMIC_ACQUIRE),
                   baseline_allocs,
                   "zero leaked kernel kmalloc allocations across all tests");
    TEST_SUMMARY();
}
