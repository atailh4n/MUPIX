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

/*
 * Real-code host test suite for MUPIX 0.7-D Driver Manager & Device Matching.
 *
 * Compiles and links the REAL user/drvmgr/drvmgr_core.c directly against the
 * REAL kernel/device/device.c, kernel/object/object.c, kernel/mm/vma.c, and
 * kernel/syscall/errno.c, including a real pthread barrier race on
 * device_claim() to prove single-owner atomicity under TSan/ASan/UBSan.
 */

#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vma.h>

#include <arch/paging.h>

/*
 * Prevent libc/include/device.h from redeclaring the identical ABI structs
 * already brought in by <kernel/device.h> above.
 */
#define DEVICE_H
#define DEVICE_ACCESS_READ     OBJECT_ACCESS_READ
#define DEVICE_ACCESS_WRITE    OBJECT_ACCESS_WRITE
#define DEVICE_ACCESS_TRANSFER OBJECT_ACCESS_TRANSFER

#include <drv_ipc.h>
#include <svc_ipc.h>
#include "user/drvmgr/drvmgr_core.h"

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
/* Thread-safe kernel stubs for device.c / object.c / vma.c            */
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

bool paging_user_range_free(uintptr_t addr, size_t len)
{
    (void)addr;
    (void)len;
    return true;
}

int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags)
{
    (void)vaddr;
    (void)paddr;
    (void)flags;
    return 0;
}

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    (void)dir_phys;
    (void)vaddr;
    (void)len;
}

static _Thread_local sched_task_t *g_current_task = NULL;

sched_task_t *sched_get_current(void) { return g_current_task; }
task_t *task_get_current(void) { return g_current_task; }
process_t *current_proc(void) { return g_current_task ? g_current_task->proc : NULL; }
void kstat_add(int id, long long delta) { (void)id; (void)delta; }

/* Stubs for 0.7-E IRQ/DMA hooks (fully exercised in tests/test_driver_sdk.c). */
void sched_block_prepare(wait_queue_t *wq) { (void)wq; }
void sched_block_timeout(wait_queue_t *wq, uint32_t ticks) { (void)wq; (void)ticks; }
int sched_block_finish(void) { return -ETIMEDOUT; }
sched_task_t *sched_wq_pop(wait_queue_t *wq) { (void)wq; return NULL; }
void sched_wake(sched_task_t *t, int status) { (void)t; (void)status; }
int time_timespec_to_ticks(int64_t sec, int64_t nsec, uint64_t *out)
{
    (void)sec; (void)nsec;
    if (out) *out = 1;
    return 0;
}
int dma_create_for_device(size_t size, uint32_t dev_id, uint32_t dev_gen,
                          uint32_t owner_gen, object_header_t **out_obj)
{
    (void)size; (void)dev_id; (void)dev_gen; (void)owner_gen; (void)out_obj;
    return -ENOSYS;
}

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
    if (p->objects)
    {
        object_handle_table_destroy(p->objects);
        free(p->objects);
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
    if (object_handle_lookup(p->objects, p->fd_map[fd], &obj, &granted) != OBJ_OK ||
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
                             &granted) != OBJ_OK ||
        !obj)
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

/* ------------------------------------------------------------------ */
/* Simulated PID 1 + real kernel/device/device.c bridge for drvmgr     */
/* ------------------------------------------------------------------ */

#define SIM_MAX_PROCS 32

typedef struct sim_drv_proc
{
    int        in_use;
    int        alive;
    int        pid;
    int        exit_status;
    int        term_count;
    int        kill_count;
    int        claim_fd;
    process_t *proc;
    uint32_t   dev_id;
    uint32_t   dev_gen;
    uint32_t   owner_gen;
    char       exec_path[DRV_EXEC_MAX];
} sim_drv_proc_t;

typedef struct sim_env
{
    process_t     *drvmgr_proc;
    sched_task_t  *drvmgr_task;
    sim_drv_proc_t procs[SIM_MAX_PROCS];
    int            next_pid;
    int            fail_next_spawn;
    int            spawn_calls;
    int            release_calls;
    int            term_calls;
    int            kill_calls;
} sim_env_t;

static void sim_init(sim_env_t *env)
{
    memset(env, 0, sizeof(*env));
    env->drvmgr_proc = make_proc(20, 0);
    env->drvmgr_task = make_task(env->drvmgr_proc);
    env->next_pid = 200;
    g_current_task = env->drvmgr_task;
}

static void sim_destroy(sim_env_t *env)
{
    for (int i = 0; i < SIM_MAX_PROCS; i++)
    {
        if (env->procs[i].proc)
        {
            destroy_proc(env->procs[i].proc);
            env->procs[i].proc = NULL;
        }
    }
    g_current_task = NULL;
    free(env->drvmgr_task);
    destroy_proc(env->drvmgr_proc);
}

static sim_drv_proc_t *sim_find_pid(sim_env_t *env, int pid)
{
    for (int i = 0; i < SIM_MAX_PROCS; i++)
    {
        if (env->procs[i].in_use && env->procs[i].pid == pid)
            return &env->procs[i];
    }
    return NULL;
}

/* Crash or exit a simulated driver process (closes all its handles!). */
static void sim_kill_driver_process(sim_env_t *env, int pid, int exit_code)
{
    sim_drv_proc_t *sp = sim_find_pid(env, pid);
    if (!sp || !sp->alive)
        return;
    sp->alive = 0;
    sp->exit_status = exit_code;
    if (sp->proc)
    {
        destroy_proc(sp->proc);
        sp->proc = NULL;
    }
    sp->claim_fd = -1;
}

static int bridge_device_list(void *ctx, mupix_device_info_t *buf, uint32_t max,
                              uint64_t *seq_out)
{
    sim_env_t *env = ctx;
    g_current_task = env->drvmgr_task;
    return device_list(buf, max, seq_out);
}

static int bridge_poll_event(void *ctx, uint64_t *after_seq_inout,
                             mupix_device_event_t *ev_out)
{
    sim_env_t *env = ctx;
    g_current_task = env->drvmgr_task;
    return device_poll_event(after_seq_inout, ev_out);
}

static int bridge_device_claim(void *ctx, uint32_t dev_id, uint32_t expected_gen,
                               uint32_t access, uint32_t *owner_gen_out)
{
    sim_env_t *env = ctx;
    g_current_task = env->drvmgr_task;
    return device_claim(dev_id, expected_gen, access, owner_gen_out);
}

static int bridge_device_release(void *ctx, int claim_fd)
{
    sim_env_t *env = ctx;
    env->release_calls++;
    g_current_task = env->drvmgr_task;
    return device_release(claim_fd);
}

static void bridge_close_fd(void *ctx, int fd)
{
    sim_env_t *env = ctx;
    (void)host_close_fd(env->drvmgr_proc, fd);
}

static int bridge_spawn_driver(void *ctx, const drv_manifest_t *drv,
                               const mupix_device_info_t *dev, int claim_fd,
                               uint32_t owner_gen, int *out_pid)
{
    sim_env_t *env = ctx;
    env->spawn_calls++;
    if (env->fail_next_spawn)
    {
        env->fail_next_spawn = 0;
        return -ENOENT;
    }

    int slot = -1;
    for (int i = 0; i < SIM_MAX_PROCS; i++)
    {
        if (!env->procs[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return -EAGAIN;

    const int pid = env->next_pid++;
    process_t *child = make_proc((uint32_t)pid, 0);
    /* Transfer restricted claim capability (READ|WRITE, no TRANSFER) just like PID 1. */
    const int child_fd = host_transfer_fd(env->drvmgr_proc, claim_fd, child,
                                          OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (child_fd < 0)
    {
        destroy_proc(child);
        return child_fd;
    }

    sim_drv_proc_t *sp = &env->procs[slot];
    memset(sp, 0, sizeof(*sp));
    sp->in_use = 1;
    sp->alive = 1;
    sp->pid = pid;
    sp->claim_fd = child_fd;
    sp->proc = child;
    sp->dev_id = dev->dev_id;
    sp->dev_gen = dev->dev_gen;
    sp->owner_gen = owner_gen;
    strncpy(sp->exec_path, drv->exec_path, sizeof(sp->exec_path) - 1);

    *out_pid = pid;
    return 0;
}

static int bridge_stop_driver(void *ctx, int pid, int force)
{
    sim_env_t *env = ctx;
    sim_drv_proc_t *sp = sim_find_pid(env, pid);
    if (!sp)
        return -ESRCH;
    if (force)
    {
        env->kill_calls++;
        sp->kill_count++;
        /* SIGKILL immediately terminates and closes all handles. */
        sim_kill_driver_process(env, pid, 137);
    }
    else
    {
        env->term_calls++;
        sp->term_count++;
    }
    return 0;
}

static int bridge_poll_driver_pid(void *ctx, int pid, int *out_exit_status)
{
    sim_env_t *env = ctx;
    sim_drv_proc_t *sp = sim_find_pid(env, pid);
    if (!sp)
        return SVC_DRV_STATE_UNKNOWN;
    if (sp->alive)
        return SVC_DRV_STATE_RUNNING;
    if (out_exit_status)
        *out_exit_status = sp->exit_status;
    sp->in_use = 0;
    return SVC_DRV_STATE_EXITED;
}

static int bridge_list_drivers(void *ctx, mupix_svc_drv_info_t *buf, uint32_t max)
{
    sim_env_t *env = ctx;
    uint32_t count = 0;
    for (int i = 0; i < SIM_MAX_PROCS && count < max; i++)
    {
        const sim_drv_proc_t *sp = &env->procs[i];
        if (!sp->in_use || !sp->alive)
            continue;
        memset(&buf[count], 0, sizeof(buf[count]));
        buf[count].pid = sp->pid;
        buf[count].state = SVC_DRV_STATE_RUNNING;
        buf[count].dev_id = sp->dev_id;
        buf[count].dev_gen = sp->dev_gen;
        buf[count].owner_gen = sp->owner_gen;
        strncpy(buf[count].exec_path, sp->exec_path, SVC_DRV_EXEC_MAX - 1);
        count++;
    }
    return (int)count;
}

static const drvmgr_ops_t g_bridge_ops = {
    .device_list     = bridge_device_list,
    .poll_event      = bridge_poll_event,
    .device_claim    = bridge_device_claim,
    .device_release  = bridge_device_release,
    .close_fd        = bridge_close_fd,
    .spawn_driver    = bridge_spawn_driver,
    .stop_driver     = bridge_stop_driver,
    .poll_driver_pid = bridge_poll_driver_pid,
    .list_drivers    = bridge_list_drivers,
    .log             = NULL,
};

static void reset_kernel_devices(void)
{
    object_init();
    device_init();
}

static mupix_device_info_t make_pci_dev(uint32_t id, uint32_t vid, uint32_t did,
                                        uint32_t class_code, uint32_t kind,
                                        uint64_t mmio_sz, uint32_t io_sz)
{
    mupix_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.dev_id = id;
    d.dev_gen = 1;
    d.bus_type = DEVICE_BUS_PCI;
    d.kind = kind;
    d.vendor_id = vid;
    d.device_id = did;
    d.class_code = class_code;
    d.mmio_size = mmio_sz;
    d.io_size = io_sz;
    return d;
}

/* ------------------------------------------------------------------ */
/* Test 1: ABI layouts & SVC_OP_SPAWN_DRV packing                      */
/* ------------------------------------------------------------------ */

static void test_abi_and_packing(void)
{
    TEST_BEGIN("Driver Manager ABI layouts (128B) & SVC_OP_SPAWN_DRV packing");

    TEST_ASSERT_EQ(sizeof(mupix_drv_manifest_info_t), 128u,
                   "mupix_drv_manifest_info_t == 128 bytes");
    TEST_ASSERT_EQ(sizeof(mupix_drv_binding_info_t), 128u,
                   "mupix_drv_binding_info_t == 128 bytes");
    TEST_ASSERT_EQ(offsetof(mupix_drv_binding_info_t, bus_addr), 32u,
                   "bus_addr naturally 8-byte aligned at offset 32");

    const uint64_t w0 = svc_spawn_drv_word0(42u, 0x12345678u);
    TEST_ASSERT_EQ((uint32_t)(w0 & 0xFFFFu), SVC_OP_SPAWN_DRV, "op in low 16 bits");
    TEST_ASSERT_EQ(svc_spawn_drv_dev_id(w0), 42u, "dev_id roundtrips");
    TEST_ASSERT_EQ(svc_spawn_drv_dev_gen(w0), 0x12345678u, "dev_gen roundtrips");

    uint64_t words[4] = { w0, 0, 0, 0 };
    uint32_t out_own = 0;
    char out_exec[SVC_DRV_EXEC_MAX];
    svc_ipc_pack_drv_exec(words, 0xCAFEBABEu, "/drv_virtio_blk");
    svc_ipc_unpack_drv_exec(words, &out_own, out_exec);
    TEST_ASSERT_EQ(out_own, 0xCAFEBABEu, "owner_gen roundtrips in words[1]");
    TEST_ASSERT(strcmp(out_exec, "/drv_virtio_blk") == 0,
                "exec_path roundtrips in words[1..3]");
}

/* ------------------------------------------------------------------ */
/* Test 2: Real profiles/drivers.conf parsing & invalid isolation      */
/* ------------------------------------------------------------------ */

static void test_manifest_parsing(void)
{
    TEST_BEGIN("Real profiles/drivers.conf parsing & invalid block isolation");

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, NULL, NULL);

    size_t len = 0;
    char *txt = read_file_text("profiles/drivers.conf", &len);
    TEST_ASSERT(txt != NULL, "read profiles/drivers.conf");
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, txt, len), 8,
                   "profiles/drivers.conf loads 8 valid manifests");
    free(txt);

    /* Verify CON.md [driver]/[match]/[resources] + class/subclass/prog_if composition. */
    TEST_ASSERT(strcmp(mgr.manifests[0].name, "virtio-blk-pci") == 0,
                "first manifest is virtio-blk-pci");
    TEST_ASSERT_EQ(mgr.manifests[0].vendor_id, 0x1AF4u, "virtio vendor_id");
    TEST_ASSERT_EQ(mgr.manifests[0].device_id, 0x1001u, "virtio-blk device_id");
    TEST_ASSERT_EQ(mgr.manifests[0].flags & DRV_MANIFEST_ENABLED, 0u,
                   "modular profile ships disabled until 0.7-H");

    TEST_ASSERT(strcmp(mgr.manifests[3].name, "nvme") == 0, "4th manifest is nvme");
    TEST_ASSERT_EQ(mgr.manifests[3].class_code, 0x010802u,
                   "nvme class/subclass/prog_if composed to 0x010802");
    TEST_ASSERT_EQ(mgr.manifests[3].class_mask, 0xFFFFFFu,
                   "nvme full 24-bit class_mask");
    TEST_ASSERT_EQ(mgr.manifests[4].class_code, 0x0C0330u,
                   "xhci class/subclass/prog_if composed to 0x0C0330");
    TEST_ASSERT(strcmp(mgr.manifests[5].name, "ahci") == 0, "6th manifest is ahci");
    TEST_ASSERT_EQ(mgr.manifests[5].class_code, 0x010601u,
                   "ahci class/subclass/prog_if composed to 0x010601");
    TEST_ASSERT(strcmp(mgr.manifests[6].name, "e1000") == 0, "7th manifest is e1000");
    TEST_ASSERT_EQ(mgr.manifests[6].vendor_id, 0x8086u, "e1000 vendor_id 0x8086");
    TEST_ASSERT(strcmp(mgr.manifests[7].name, "hda") == 0, "8th manifest is hda");
    TEST_ASSERT_EQ(mgr.manifests[7].class_code, 0x040300u, "hda class 04:03");
    TEST_ASSERT_EQ(mgr.manifests[7].class_mask, 0xFFFF00u, "hda matches any prog_if");

    /* Verify standalone plug-in driver manifest (drivers/null/manifest.conf) parses cleanly. */
    char *null_mf = read_file_text("drivers/null/manifest.conf", &len);
    TEST_ASSERT(null_mf != NULL, "read drivers/null/manifest.conf");
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, null_mf, len), 1,
                   "plug-in drivers/null/manifest.conf merges cleanly");
    TEST_ASSERT(strcmp(mgr.manifests[8].name, "null-virtual") == 0,
                "plug-in manifest name == null-virtual");
    TEST_ASSERT_EQ(mgr.manifests[8].bus_type, DEVICE_BUS_VIRTUAL,
                   "plug-in manifest targets DEVICE_BUS_VIRTUAL");
    free(null_mf);

    /* Verify drivers/virtio_blk/manifest.conf upgrades disabled placeholders cleanly. */
    char *vblk_mf = read_file_text("drivers/virtio_blk/manifest.conf", &len);
    TEST_ASSERT(vblk_mf != NULL, "read drivers/virtio_blk/manifest.conf");
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, vblk_mf, len), 3,
                   "plug-in drivers/virtio_blk/manifest.conf merges 3 entries");
    TEST_ASSERT((mgr.manifests[0].flags & DRV_MANIFEST_ENABLED) != 0,
                "virtio-blk-pci upgraded in-place to enabled=1");
    TEST_ASSERT((mgr.manifests[1].flags & DRV_MANIFEST_ENABLED) != 0,
                "virtio-blk-mmio upgraded in-place to enabled=1");
    TEST_ASSERT(strcmp(mgr.manifests[9].name, "virtio-blk-pci-modern") == 0,
                "virtio-blk-pci-modern appended cleanly");
    free(vblk_mf);

    /* Invalid blocks must be skipped without discarding neighboring valid ones. */
    const char *mixed =
        "[driver]\n"
        "name=no-matcher\nexec=/bad1\nbus=pci\n"
        "[driver]\n"
        "name=dev-without-vendor\nexec=/bad2\ndevice=0x1001\n"
        "[driver]\n"
        "name=bad-bus\nexec=/bad3\nbus=quantum\nkind=block\n"
        "[driver]\n"
        "name=good-blk\nexec=/drv_blk\nbus=pci\nvendor=0x1af4\ndevice=0x1001\n";
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, NULL, NULL);
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, mixed, strlen(mixed)), 1,
                   "3 malformed blocks skipped, 1 valid block loaded");
    TEST_ASSERT(strcmp(mgr.manifests[0].name, "good-blk") == 0,
                "valid block preserved");
}

/* ------------------------------------------------------------------ */
/* Test 3: Deterministic matching precedence, ambiguity, SDK & bus     */
/* ------------------------------------------------------------------ */

static void test_candidate_matching(void)
{
    TEST_BEGIN("Candidate matching precedence, priority, ambiguity & SDK filter");

    drvmgr_t mgr;
    drvmgr_init(&mgr, 1u, NULL, NULL);

    const char *conf =
        "[driver]\nname=generic-kind\nexec=/d_kind\nbus=pci\nkind=block\npriority=900\n"
        "[driver]\nname=class-low\nexec=/d_cls1\nbus=pci\nclass=0x010000\nclass_mask=0xFFFF00\npriority=100\n"
        "[driver]\nname=class-high\nexec=/d_cls2\nbus=pci\nclass=0x010000\nclass_mask=0xFFFF00\npriority=150\n"
        "[driver]\nname=vendor-cls\nexec=/d_vend\nbus=pci\nvendor=0x1af4\nclass=0x010000\nclass_mask=0xFF0000\npriority=50\n"
        "[driver]\nname=exact-id\nexec=/d_exact\nbus=pci\nvendor=0x1af4\ndevice=0x1001\npriority=10\n"
        "[driver]\nname=future-sdk\nexec=/d_sdk2\nbus=pci\nvendor=0x8086\ndevice=0x9999\nsdk_min=2\nsdk_max=3\n"
        "[driver]\nname=mmio-only\nexec=/d_mmio\nbus=pci\nvendor=0x1234\ndevice=0x5678\ntransport=mmio\nmmio=1\n";

    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, conf, strlen(conf)), 7,
                   "parsed 7 matching test manifests");

    drv_match_result_t res;

    /* Exact ID (prio 10) MUST beat vendor (50), class (150), and kind (900). */
    mupix_device_info_t vblk = make_pci_dev(1, 0x1AF4, 0x1001, 0x010000,
                                            DEVICE_KIND_BLOCK, 4096, 0);
    drvmgr_select_driver(&mgr, &vblk, &res);
    TEST_ASSERT_EQ(res.error, DRV_ERR_NONE, "exact-id match succeeds");
    TEST_ASSERT_EQ(res.tier, DRV_MATCH_EXACT_ID, "exact-id tier wins");
    TEST_ASSERT(res.manifest_idx >= 0 &&
                strcmp(mgr.manifests[res.manifest_idx].name, "exact-id") == 0,
                "exact-id beats higher-priority lower-tier drivers");
    TEST_ASSERT_EQ(res.candidate_count, 5u, "all 5 compatible drivers counted");

    /* Different device_id from same vendor -> vendor+class beats class & kind. */
    mupix_device_info_t vother = make_pci_dev(2, 0x1AF4, 0x1042, 0x010000,
                                              DEVICE_KIND_BLOCK, 4096, 0);
    drvmgr_select_driver(&mgr, &vother, &res);
    TEST_ASSERT_EQ(res.tier, DRV_MATCH_VENDOR, "vendor tier beats class & kind");
    TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].name, "vendor-cls") == 0,
                "vendor-cls selected");

    /* Different vendor with same class -> higher priority breaks tie within CLASS. */
    mupix_device_info_t other_scsi = make_pci_dev(3, 0x8086, 0x1111, 0x010000,
                                                  DEVICE_KIND_BLOCK, 4096, 0);
    drvmgr_select_driver(&mgr, &other_scsi, &res);
    TEST_ASSERT_EQ(res.tier, DRV_MATCH_CLASS, "class tier selected");
    TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].name, "class-high") == 0,
                "priority 150 beats priority 100 within CLASS tier");

    /* Different class with matching kind -> KIND tier wins. */
    mupix_device_info_t other_blk = make_pci_dev(4, 0x8086, 0x2222, 0x010802,
                                                 DEVICE_KIND_BLOCK, 4096, 0);
    drvmgr_select_driver(&mgr, &other_blk, &res);
    TEST_ASSERT_EQ(res.tier, DRV_MATCH_KIND, "kind tier fallback selected");
    TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].name, "generic-kind") == 0,
                "generic-kind selected");

    /* SDK version mismatch explicitly diagnosed. */
    mupix_device_info_t sdk_dev = make_pci_dev(5, 0x8086, 0x9999, 0x020000,
                                               DEVICE_KIND_NET, 4096, 0);
    drvmgr_select_driver(&mgr, &sdk_dev, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "SDK v2 driver rejected on SDK v1 host");
    TEST_ASSERT_EQ(res.error, DRV_ERR_SDK_MISMATCH, "SDK mismatch diagnosed");

    /* Transport/resource filter: PIO-only device rejected by mmio=1 driver. */
    mupix_device_info_t pio_dev = make_pci_dev(6, 0x1234, 0x5678, 0x070000,
                                               DEVICE_KIND_OTHER, 0, 16);
    drvmgr_select_driver(&mgr, &pio_dev, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "mmio=1 driver skipped for PIO-only device");
    pio_dev.mmio_size = 4096;
    drvmgr_select_driver(&mgr, &pio_dev, &res);
    TEST_ASSERT(res.manifest_idx >= 0 &&
                strcmp(mgr.manifests[res.manifest_idx].name, "mmio-only") == 0,
                "mmio=1 driver matches when MMIO BAR is present");

    /* Ambiguity rule: equal top tier + equal priority => device stays UNBOUND. */
    const char *ambig =
        "[driver]\nname=tie-a\nexec=/a\nbus=pci\nvendor=0x10de\ndevice=0x0001\npriority=100\n"
        "[driver]\nname=tie-b\nexec=/b\nbus=pci\nvendor=0x10de\ndevice=0x0001\npriority=100\n";
    drvmgr_init(&mgr, 1u, NULL, NULL);
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, ambig, strlen(ambig)), 2,
                   "loaded two tied manifests");
    mupix_device_info_t tied_dev = make_pci_dev(7, 0x10DE, 0x0001, 0x030000,
                                                DEVICE_KIND_GPU, 4096, 0);
    drvmgr_select_driver(&mgr, &tied_dev, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "ambiguous tie leaves device unbound");
    TEST_ASSERT_EQ(res.top_tie_count, 2u, "tie count reported as 2");
    TEST_ASSERT_EQ(res.error, DRV_ERR_AMBIGUOUS, "DRV_ERR_AMBIGUOUS reported");
}

/* ------------------------------------------------------------------ */
/* Test 4: Real pthread concurrent dual-claim race (100 rounds)        */
/* ------------------------------------------------------------------ */

typedef struct race_ctx
{
    pthread_barrier_t barrier;
    uint32_t          dev_id;
    uint32_t          dev_gen;
    process_t        *procs[2];
    int               fds[2];
    uint32_t          owner_gens[2];
} race_ctx_t;

typedef struct race_arg
{
    race_ctx_t *ctx;
    int         idx;
} race_arg_t;

static void *claim_race_worker(void *arg)
{
    race_arg_t *ra = arg;
    race_ctx_t *ctx = ra->ctx;
    sched_task_t task;
    memset(&task, 0, sizeof(task));
    task.pid = ctx->procs[ra->idx]->pid;
    task.proc = ctx->procs[ra->idx];
    g_current_task = &task;

    pthread_barrier_wait(&ctx->barrier);
    ctx->fds[ra->idx] = device_claim(ctx->dev_id, ctx->dev_gen,
                                     OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                                     &ctx->owner_gens[ra->idx]);
    g_current_task = NULL;
    return NULL;
}

static void test_concurrent_claim_race(void)
{
    TEST_BEGIN("Concurrent two-thread device_claim race (100 rounds)");

    reset_kernel_devices();

    device_desc_t desc = {
        .name = "race-disk",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u,
        .device_id = 0x1001u,
        .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 8, 0),
        .mmio_base = 0xFE008000u,
        .mmio_size = 0x1000u,
        .irq = 11,
    };
    uint32_t dev_id = 0, dev_gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&desc, &dev_id, &dev_gen), 0,
                   "register race device");

    race_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.dev_id = dev_id;
    ctx.dev_gen = dev_gen;
    ctx.procs[0] = make_proc(301, 0);
    ctx.procs[1] = make_proc(302, 0);
    pthread_barrier_init(&ctx.barrier, NULL, 2);

    int total_wins = 0;
    int total_busy = 0;
    int both_won = 0;

    for (int round = 0; round < 100; round++)
    {
        ctx.fds[0] = -999;
        ctx.fds[1] = -999;
        ctx.owner_gens[0] = 0;
        ctx.owner_gens[1] = 0;

        pthread_t th[2];
        race_arg_t a0 = { &ctx, 0 };
        race_arg_t a1 = { &ctx, 1 };
        pthread_create(&th[0], NULL, claim_race_worker, &a0);
        pthread_create(&th[1], NULL, claim_race_worker, &a1);
        pthread_join(th[0], NULL);
        pthread_join(th[1], NULL);

        const int w0 = ctx.fds[0] >= 0;
        const int w1 = ctx.fds[1] >= 0;
        if (w0 && w1)
            both_won++;
        if (w0)
        {
            total_wins++;
            if (ctx.fds[1] == -EBUSY)
                total_busy++;
            host_close_fd(ctx.procs[0], ctx.fds[0]);
        }
        else if (w1)
        {
            total_wins++;
            if (ctx.fds[0] == -EBUSY)
                total_busy++;
            host_close_fd(ctx.procs[1], ctx.fds[1]);
        }
    }

    pthread_barrier_destroy(&ctx.barrier);
    destroy_proc(ctx.procs[0]);
    destroy_proc(ctx.procs[1]);

    TEST_ASSERT_EQ(both_won, 0, "never two simultaneous owners in 100 races");
    TEST_ASSERT_EQ(total_wins, 100, "exact 1 winner in every single round");
    TEST_ASSERT_EQ(total_busy, 100, "exact 1 -EBUSY loser in every single round");

    TEST_ASSERT_EQ(device_unregister(dev_id, dev_gen), 0, "unregister race device");
}

/* ------------------------------------------------------------------ */
/* Test 5: End-to-end drvmgr_core + real kernel/device/device.c        */
/* ------------------------------------------------------------------ */

static void test_end_to_end_lifecycle(void)
{
    TEST_BEGIN("End-to-end drvmgr + real device.c (2 identical disks, crash, rollback, -ERANGE)");

    reset_kernel_devices();
    const int base_allocs = g_live_kmallocs;

    sim_env_t env;
    sim_init(&env);

    /* Register two identical VirtIO Block PCI devices at distinct BDFs. */
    device_desc_t d1 = {
        .name = "vda",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u,
        .device_id = 0x1001u,
        .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 4, 0),
        .mmio_base = 0xFE010000u,
        .mmio_size = 0x1000u,
        .irq = 10,
    };
    device_desc_t d2 = d1;
    d2.name = "vdb";
    d2.bus_addr = device_pci_addr(0, 0, 5, 0);
    d2.mmio_base = 0xFE020000u;
    d2.irq = 11;

    /* Register a 3rd device owned by a kernel driver (must NOT be claimed). */
    device_desc_t dk = d1;
    dk.name = "vdk";
    dk.bus_addr = device_pci_addr(0, 0, 6, 0);
    dk.mmio_base = 0xFE030000u;

    uint32_t id1 = 0, gen1 = 0, id2 = 0, gen2 = 0, idk = 0, genk = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1, &gen1), 0, "register vda");
    TEST_ASSERT_EQ(device_register_ex(&d2, &id2, &gen2), 0, "register vdb");
    TEST_ASSERT_EQ(device_register_ex(&dk, &idk, &genk), 0, "register vdk");
    uint32_t kown = 0;
    TEST_ASSERT_EQ(device_kernel_claim(idk, genk, &kown), 0, "kernel claims vdk");

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, &g_bridge_ops, &env);
    const char *conf =
        "[driver]\n"
        "name=virtio-blk\n"
        "exec=/drv_virtio_blk\n"
        "interface=block.v1\n"
        "bus=pci\n"
        "vendor=0x1af4\n"
        "device=0x1001\n"
        "priority=200\n"
        "mmio=1\n"
        "bind_timeout_ms=500\n"
        "max_restarts=3\n"
        "window_ms=10000\n"
        "backoff_ms=100\n"
        "enabled=1\n";
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr, conf, strlen(conf)), 1,
                   "parse active virtio-blk manifest");

    uint64_t t = 1000;
    drvmgr_step(&mgr, t);

    mupix_drv_binding_info_t snap[8];
    uint32_t cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    TEST_ASSERT_EQ(cnt, 3u, "3 devices tracked");

    int pid1 = -1, pid2 = -1;
    uint32_t own1 = 0, own2 = 0;
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id1)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING, "vda is BINDING");
            pid1 = snap[i].driver_pid;
            own1 = snap[i].owner_gen;
        }
        else if (snap[i].dev_id == id2)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING, "vdb is BINDING");
            pid2 = snap[i].driver_pid;
            own2 = snap[i].owner_gen;
        }
        else if (snap[i].dev_id == idk)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_KERNEL_OWNED,
                           "vdk stays KERNEL owned");
            TEST_ASSERT_EQ(snap[i].driver_pid, -1, "no user driver spawned for vdk");
        }
    }
    TEST_ASSERT(pid1 > 0 && pid2 > 0 && pid1 != pid2,
                "two identical models spawn two isolated driver PIDs");

    /* Stale owner_gen bind report must be rejected. */
    TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr, id1, gen1, own1 + 99u, pid1, 0, t),
                   -EINVAL, "stale owner_gen BIND_REPORT rejected");

    TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr, id1, gen1, own1, pid2, 0, t),
                   -EACCES, "another driver cannot report readiness for vda");

    /* Genuine bind reports transition both to BOUND. */
    TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr, id1, gen1, own1, pid1, 0, t + 10),
                   0, "vda BIND_REPORT ok");
    TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr, id2, gen2, own2, pid2, 0, t + 10),
                   0, "vdb BIND_REPORT ok");

    uint32_t tracked = 0, bound = 0;
    drvmgr_counts(&mgr, &tracked, &bound);
    TEST_ASSERT_EQ(tracked, 3u, "3 tracked");
    TEST_ASSERT_EQ(bound, 2u, "2 identical disks BOUND simultaneously");

    mupix_drv_manifest_info_t msnap[4];
    TEST_ASSERT_EQ(drvmgr_snapshot_manifests(&mgr, msnap, 4), 1u, "1 manifest in snapshot");
    TEST_ASSERT_EQ(msnap[0].bound_count, 2u, "manifest reports 2 bound instances");

    /* Crash vda driver: vdb must stay BOUND, vda auto-releases & respawns after backoff. */
    sim_kill_driver_process(&env, pid1, 139);
    t += 50;
    drvmgr_step(&mgr, t);

    drvmgr_counts(&mgr, &tracked, &bound);
    TEST_ASSERT_EQ(bound, 1u, "vdb remains BOUND when vda driver crashes");

    /* Advance past 100 ms backoff -> vda must reclaim and respawn with new PID & owner_gen. */
    t += 150;
    drvmgr_step(&mgr, t);
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    int pid1_new = -1;
    uint32_t own1_new = 0;
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id1)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING,
                           "vda respawned into BINDING after backoff");
            pid1_new = snap[i].driver_pid;
            own1_new = snap[i].owner_gen;
        }
        else if (snap[i].dev_id == id2)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BOUND, "vdb untouched");
            TEST_ASSERT_EQ(snap[i].driver_pid, pid2, "vdb PID unchanged");
        }
    }
    TEST_ASSERT(pid1_new > 0 && pid1_new != pid1, "vda got a fresh driver PID");
    TEST_ASSERT(own1_new != own1, "vda got a strictly newer owner_gen");

    /* Bind timeout test on vda's new instance: 500ms -> SIGTERM, +1000ms -> SIGKILL. */
    const int prev_terms = env.term_calls;
    const int prev_kills = env.kill_calls;
    t += 500;
    drvmgr_step(&mgr, t);
    TEST_ASSERT_EQ(env.term_calls, prev_terms + 1, "bind timeout sends SIGTERM");
    t += DRV_DEFAULT_STOP_TIMEOUT;
    drvmgr_step(&mgr, t);
    TEST_ASSERT_EQ(env.kill_calls, prev_kills + 1, "unresponsive driver escalated to SIGKILL");

    /* Next step reaps the SIGKILL'd process and records failure #2 (backoff 200ms). */
    t += 10;
    drvmgr_step(&mgr, t);

    /* Partial-init rollback test: fail next spawn -> claim MUST be released in kernel! */
    env.fail_next_spawn = 1;
    const int prev_rel = env.release_calls;
    t += 300;
    drvmgr_step(&mgr, t);
    TEST_ASSERT_EQ(env.release_calls, prev_rel + 1,
                   "spawn failure invokes immediate device_release rollback");

    /* Verify kernel really released vda (owner_kind == NONE). */
    mupix_device_info_t ksnap[8];
    uint64_t kseq = 0;
    g_current_task = env.drvmgr_task;
    int kn = device_list(ksnap, 8, &kseq);
    for (int i = 0; i < kn; i++)
    {
        if (ksnap[i].dev_id == id1)
            TEST_ASSERT_EQ(ksnap[i].owner_kind, DEVICE_OWNER_NONE,
                           "vda is UNBOUND in kernel after spawn-failure rollback");
    }

    /* 3 failures in window -> 4th failure exhausts restart budget (DRV_BIND_FAILED). */
    env.fail_next_spawn = 1;
    t += 1000;
    drvmgr_step(&mgr, t);
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id1)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_FAILED,
                           "exhausted restart budget enters DRV_BIND_FAILED");
            TEST_ASSERT_EQ(snap[i].last_error, DRV_ERR_BUDGET_EXHAUSTED,
                           "budget exhaustion error recorded");
        }
    }

    /* Manual rebind clears FAILED state and rebinds cleanly. */
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr, id1, t + 50), 0, "rebind vda succeeds");
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id1)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING, "vda binding again");
            TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr, id1, gen1,
                                                     snap[i].owner_gen, snap[i].driver_pid, 0, t + 60),
                           0, "vda rebind report ok");
        }
    }

    /* Manual unbind stops driver and prevents auto-rebind until explicit rebind. */
    TEST_ASSERT_EQ(drvmgr_cmd_unbind(&mgr, id2, t + 70), 0, "manual unbind vdb");
    sim_kill_driver_process(&env, pid2, 0);
    t += 100;
    drvmgr_step(&mgr, t);
    t += 500;
    drvmgr_step(&mgr, t);
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id2)
        {
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_UNBOUND,
                           "manually unbound vdb stays UNBOUND across steps");
            TEST_ASSERT((snap[i].flags & DRV_BIND_FLAG_MANUAL) != 0,
                        "MANUAL flag set");
        }
    }

    /* Release kernel ownership on vdk -> drvmgr discovers RELEASED and binds it! */
    TEST_ASSERT_EQ(device_kernel_release(idk, genk, kown), 0,
                   "kernel releases vdk");
    t += 100;
    drvmgr_step(&mgr, t);
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == idk)
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING,
                           "vdk automatically bound after kernel release");
    }

    /* Overflow the 64-entry event ring with 40 hotplug add+remove pairs (80 events)
     * plus one remaining new disk 'vdc', and verify -ERANGE triggers full resync! */
    const uint32_t resyncs_before = mgr.full_resyncs;
    for (uint32_t i = 0; i < 40; i++)
    {
        device_desc_t tmp = d1;
        tmp.name = "churn";
        tmp.bus_addr = device_pci_addr(0, 1, (uint8_t)(i & 31u), (uint8_t)(i >> 5));
        tmp.mmio_base = 0xFE100000u + i * 0x1000u;
        uint32_t tid = 0, tgen = 0;
        if (device_register_ex(&tmp, &tid, &tgen) == 0)
            (void)device_unregister(tid, tgen);
    }
    device_desc_t d3 = d1;
    d3.name = "vdc";
    d3.bus_addr = device_pci_addr(0, 0, 7, 0);
    d3.mmio_base = 0xFE040000u;
    uint32_t id3 = 0, gen3 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d3, &id3, &gen3), 0, "hotplug vdc after ring overflow");

    t += 100;
    drvmgr_step(&mgr, t);
    TEST_ASSERT(mgr.full_resyncs > resyncs_before,
                "event ring overflow (-ERANGE) triggered automatic full resync");

    int found_vdc = 0;
    int vdc_pid = -1;
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id3)
        {
            found_vdc = 1;
            TEST_ASSERT_EQ(snap[i].bind_state, DRV_BIND_BINDING,
                           "hotplugged vdc matched & claimed after resync");
            vdc_pid = snap[i].driver_pid;
        }
    }
    TEST_ASSERT(found_vdc && vdc_pid > 0, "vdc discovered and spawned");

    /* Hot-unplug vdc -> drvmgr stops its driver and drops the binding. */
    const int terms_before_unplug = env.term_calls;
    TEST_ASSERT_EQ(device_unregister(id3, gen3), 0, "hot-unplug vdc");
    t += 50;
    drvmgr_step(&mgr, t);
    TEST_ASSERT_EQ(env.term_calls, terms_before_unplug + 1,
                   "hot-unplug signaled vdc driver to stop");
    cnt = drvmgr_snapshot_bindings(&mgr, snap, 8);
    int still_vdc = 0;
    for (uint32_t i = 0; i < cnt; i++)
        if (snap[i].dev_id == id3)
            still_vdc = 1;
    TEST_ASSERT_EQ(still_vdc, 0, "removed vdc binding dropped");

    /* Clean up remaining devices and processes. */
    TEST_ASSERT_EQ(device_unregister(id1, gen1), 0, "unregister vda");
    TEST_ASSERT_EQ(device_unregister(id2, gen2), 0, "unregister vdb");
    TEST_ASSERT_EQ(device_unregister(idk, genk), 0, "unregister vdk");
    sim_destroy(&env);
    TEST_ASSERT_EQ(g_live_kmallocs, base_allocs,
                   "zero leaked kernel objects after full lifecycle");
}

/* ------------------------------------------------------------------ */
/* Test 6: drvmgr restart adopts live PID 1-supervised drivers         */
/* ------------------------------------------------------------------ */

static void test_drvmgr_restart_adoption(void)
{
    TEST_BEGIN("drvmgr restart adopts live PID 1 drivers as BOUND & preserves unbind/rebind");

    reset_kernel_devices();
    const int base_allocs = g_live_kmallocs;

    sim_env_t env;
    sim_init(&env);

    static const char *cfg =
        "[driver]\n"
        "name=virtio-blk-mmio\n"
        "exec=/drv_virtio_blk\n"
        "interface=block.v2\n"
        "[match]\n"
        "bus=virtio-mmio\n"
        "transport=mmio\n"
        "vendor=0x1af4\n"
        "device=0x0002\n"
        "kind=block\n"
        "priority=200\n"
        "[resources]\n"
        "mmio=1\n"
        "dma=1\n"
        "enabled=1\n"
        "\n"
        "[driver]\n"
        "name=null-virtual\n"
        "exec=/drv_null\n"
        "interface=null.v1\n"
        "[match]\n"
        "bus=virtual\n"
        "vendor=0xdead\n"
        "device=0x0001\n"
        "priority=100\n"
        "[resources]\n"
        "enabled=1\n";

    device_desc_t dvdb = {
        .name = "vdb_adopt", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 2u, .class_code = 0x018000u,
        .bus_addr = 0x10001000ULL, .mmio_base = 0x10001000u, .mmio_size = 0x1000u,
    };
    device_desc_t dnull = {
        .name = "test-null-adopt", .kind = DEVICE_KIND_OTHER, .bus_type = DEVICE_BUS_VIRTUAL,
        .vendor_id = 0xDEADu, .device_id = 1u, .bus_addr = 99u,
        .flags = DEVICE_FLAG_NO_DMA,
    };
    device_desc_t dnet = {
        .name = "vnet-ext", .kind = DEVICE_KIND_NET, .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u, .device_id = 1u, .bus_addr = 0x10002000ULL,
        .mmio_base = 0x10002000u, .mmio_size = 0x1000u,
    };

    uint32_t id_vdb = 0, gen_vdb = 0, id_null = 0, gen_null = 0, id_net = 0, gen_net = 0;
    TEST_ASSERT_EQ(device_register_ex(&dvdb, &id_vdb, &gen_vdb), 0, "register vdb_adopt");
    TEST_ASSERT_EQ(device_register_ex(&dnull, &id_null, &gen_null), 0, "register test-null-adopt");
    TEST_ASSERT_EQ(device_register_ex(&dnet, &id_net, &gen_net), 0, "register vnet-ext");

    /* External server claims vnet-ext directly (NOT via PID 1 SVC_OP_SPAWN_DRV). */
    process_t *p_ext = make_proc(900, 0);
    sched_task_t *t_ext = make_task(p_ext);
    g_current_task = t_ext;
    int ext_fd = device_claim(id_net, gen_net, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(ext_fd >= 0, "external server claims vnet-ext");

    /* First drvmgr binds vdb_adopt and test-null-adopt. */
    g_current_task = env.drvmgr_task;
    drvmgr_t mgr1;
    drvmgr_init(&mgr1, MUPIX_DRV_SDK_VERSION, &g_bridge_ops, &env);
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr1, cfg, strlen(cfg)), 2, "mgr1 parsed 2 manifests");
    drvmgr_step(&mgr1, 1000);

    mupix_drv_binding_info_t snap[8];
    uint32_t cnt = drvmgr_snapshot_bindings(&mgr1, snap, 8);
    int vdb_pid1 = -1, null_pid1 = -1;
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id_vdb)
        {
            vdb_pid1 = snap[i].driver_pid;
            TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr1, id_vdb, gen_vdb,
                                                     snap[i].owner_gen, snap[i].driver_pid, 0, 1010), 0,
                           "vdb_adopt reports ready");
        }
        if (snap[i].dev_id == id_null)
        {
            null_pid1 = snap[i].driver_pid;
            TEST_ASSERT_EQ(drvmgr_handle_bind_report(&mgr1, id_null, gen_null,
                                                     snap[i].owner_gen, snap[i].driver_pid, 0, 1010), 0,
                           "test-null-adopt reports ready");
        }
    }
    TEST_ASSERT(vdb_pid1 > 0 && null_pid1 > 0, "both drivers spawned by mgr1");

    /* Simulate svcctl restart drvmgr: brand-new mgr2 with empty binding table! */
    drvmgr_t mgr2;
    drvmgr_init(&mgr2, MUPIX_DRV_SDK_VERSION, &g_bridge_ops, &env);
    TEST_ASSERT_EQ(drvmgr_parse_manifests(&mgr2, cfg, strlen(cfg)), 2, "mgr2 parsed 2 manifests");
    TEST_ASSERT_EQ(drvmgr_resync(&mgr2, 2000), 3, "mgr2 initial resync discovers 3 devices");
    drvmgr_step(&mgr2, 2010);

    cnt = drvmgr_snapshot_bindings(&mgr2, snap, 8);
    int adopted_vdb = 0, adopted_null = 0, ext_net = 0;
    for (uint32_t i = 0; i < cnt; i++)
    {
        if (snap[i].dev_id == id_vdb &&
            snap[i].bind_state == DRV_BIND_BOUND &&
            snap[i].driver_pid == vdb_pid1 &&
            strcmp(snap[i].driver_name, "virtio-blk-mmio") == 0)
            adopted_vdb = 1;
        if (snap[i].dev_id == id_null &&
            snap[i].bind_state == DRV_BIND_BOUND &&
            snap[i].driver_pid == null_pid1 &&
            strcmp(snap[i].driver_name, "null-virtual") == 0)
            adopted_null = 1;
        if (snap[i].dev_id == id_net &&
            snap[i].bind_state == DRV_BIND_EXTERNAL_OWNED)
            ext_net = 1;
    }
    TEST_ASSERT_EQ(adopted_vdb, 1, "restarted drvmgr adopted vdb_adopt as BOUND with same PID & manifest");
    TEST_ASSERT_EQ(adopted_null, 1, "restarted drvmgr adopted test-null-adopt as BOUND with same PID & manifest");
    TEST_ASSERT_EQ(ext_net, 1, "true external server vnet-ext remained EXTERNAL (not falsely adopted)");

    /* drvctl unbind on adopted device MUST succeed (NOT -EBUSY!) and stop the original PID! */
    const int terms_before = env.term_calls;
    TEST_ASSERT_EQ(drvmgr_cmd_unbind(&mgr2, id_vdb, 2050), 0,
                   "drvctl unbind succeeds on adopted vdb_adopt (NOT EBUSY)");
    TEST_ASSERT_EQ(env.term_calls, terms_before + 1,
                   "unbind signaled adopted driver PID cleanly");
    sim_kill_driver_process(&env, vdb_pid1, 0);
    drvmgr_step(&mgr2, 2100);

    /* Rebind MUST spawn a fresh driver with a new PID! */
    TEST_ASSERT_EQ(drvmgr_cmd_rebind(&mgr2, id_vdb, 2150), 0,
                   "drvctl rebind succeeds after unbinding adopted driver");
    cnt = drvmgr_snapshot_bindings(&mgr2, snap, 8);
    int rebound_pid = -1;
    for (uint32_t i = 0; i < cnt; i++)
        if (snap[i].dev_id == id_vdb)
            rebound_pid = snap[i].driver_pid;
    TEST_ASSERT(rebound_pid > 0 && rebound_pid != vdb_pid1,
                "rebind spawned a brand-new driver PID");

    /* Cleanup. */
    g_current_task = t_ext;
    (void)host_close_fd(p_ext, ext_fd);
    g_current_task = env.drvmgr_task;
    TEST_ASSERT_EQ(device_unregister(id_vdb, gen_vdb), 0, "unregister vdb_adopt");
    TEST_ASSERT_EQ(device_unregister(id_null, gen_null), 0, "unregister test-null-adopt");
    TEST_ASSERT_EQ(device_unregister(id_net, gen_net), 0, "unregister vnet-ext");
    free(t_ext);
    destroy_proc(p_ext);
    sim_destroy(&env);
    TEST_ASSERT_EQ(g_live_kmallocs, base_allocs,
                   "zero leaked kernel objects after drvmgr restart adoption test");
}

int main(void)
{
    test_abi_and_packing();
    test_manifest_parsing();
    test_candidate_matching();
    test_concurrent_claim_race();
    test_end_to_end_lifecycle();
    test_drvmgr_restart_adoption();

    printf("\nDriver Manager host tests: %d passed, %d failed\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}
