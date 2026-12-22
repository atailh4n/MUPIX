// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Real-code host test suite for MUPIX 0.7-C Dynamic Device Manager.
 *
 * Compiles the REAL kernel/device/device.c, kernel/object/object.c,
 * kernel/mm/vma.c and kernel/syscall/errno.c with lightweight paging/fd fakes
 * backed by the real object_handle_table_t.
 */

#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/kstat.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vma.h>

#include <arch/paging.h>

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(kstat_id_t id, int64_t delta)
{
    (void)id;
    (void)delta;
}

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
/* Kernel allocator, console, paging & process/fd fakes                */
/* ------------------------------------------------------------------ */

static int g_live_kmallocs = 0;

void *kmalloc(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (p)
        g_live_kmallocs++;
    return p;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    g_live_kmallocs--;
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
    g_map_calls++;
    return 0;
}

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    (void)dir_phys;
    (void)vaddr;
    (void)len;
    g_unmap_calls++;
}

static sched_task_t *g_current_task = NULL;

sched_task_t *sched_get_current(void) { return g_current_task; }
task_t *task_get_current(void) { return g_current_task; }
process_t *current_proc(void) { return g_current_task ? g_current_task->proc : NULL; }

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
    task_t *t = task_get_current();
    object_header_t *obj = NULL;
    uint32_t granted = 0;

    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!t || !t->proc || fd < 0 || fd >= FD_MAX)
        return -EBADF;
    if (!t->proc->objects || t->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
        return -EBADF;
    if (object_handle_lookup(t->proc->objects, t->proc->fd_map[fd],
                             &obj, &granted) != OBJ_OK || !obj)
        return -EBADF;
    if ((access & ~granted) != 0)
        return -EACCES;
    object_reference(obj);
    *out = obj;
    return 0;
}

int fd_install_object(object_header_t *object, uint32_t granted_access)
{
    task_t *t = task_get_current();
    handle_t h;
    int fd;

    if (!t || !t->proc || !t->proc->objects || !object)
        return -EINVAL;
    fd = fd_slot_alloc(t->proc);
    if (fd < 0)
        return -EMFILE;
    int rc = object_handle_insert_granted(t->proc->objects, object,
                                          granted_access, &h);
    if (rc != OBJ_OK)
        return (rc == OBJ_ERR_NO_MEMORY) ? -EMFILE : errno_from_object(rc);
    t->proc->fd_map[fd] = h;
    return fd;
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    task_t *t = task_get_current();
    handle_t h = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;
    int fd;

    if (!t || !t->proc || !t->proc->objects || !dir || !name)
        return -EBADF;
    fd = fd_slot_alloc(t->proc);
    if (fd < 0)
        return -EMFILE;
    int rc = object_open(dir, name, access, t->proc->cred, t->proc->objects,
                         &h, &granted);
    if (rc != OBJ_OK)
        return errno_from_object(rc);
    t->proc->fd_map[fd] = h;
    return fd;
}

int fd_close(int fd)
{
    task_t *t = task_get_current();
    object_header_t *obj = NULL;
    uint32_t granted = 0;

    if (!t || !t->proc || fd < 0 || fd >= FD_MAX)
        return -EBADF;
    if (!t->proc->objects || t->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
        return -EBADF;
    int rc = object_close_detach(t->proc->objects, t->proc->fd_map[fd],
                                 &obj, &granted);
    if (rc == OBJ_OK)
    {
        t->proc->fd_map[fd] = OBJECT_HANDLE_INVALID;
        object_close_finish(obj, granted);
    }
    return errno_from_object(rc);
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static void test_abi_layout(void)
{
    TEST_BEGIN("Device Manager ABI layout (128B info, 64B event)");
    TEST_ASSERT_EQ(sizeof(mupix_device_info_t), 128u, "mupix_device_info_t == 128B");
    TEST_ASSERT_EQ(offsetof(mupix_device_info_t, bus_addr), 48u, "bus_addr at 48");
    TEST_ASSERT_EQ(offsetof(mupix_device_info_t, mmio_base), 56u, "mmio_base at 56");
    TEST_ASSERT_EQ(offsetof(mupix_device_info_t, name), 88u, "name at 88");
    TEST_ASSERT_EQ(sizeof(mupix_device_event_t), 64u, "mupix_device_event_t == 64B");
    TEST_ASSERT_EQ(offsetof(mupix_device_event_t, name), 32u, "event name at 32");
}

static void test_two_identical_devices_and_single_owner(void)
{
    TEST_BEGIN("Two identical models separated and single-owner rule (kernel + user)");

    device_desc_t d1 = {
        .name = "vda",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_VIRTIO_MMIO,
        .vendor_id = 0x1AF4u,
        .device_id = 2u,
        .class_code = 0x018000u,
        .bus_addr = 0x10001000ULL,
        .mmio_base = 0x10001000ULL,
        .mmio_size = 4096,
        .irq = 1,
    };
    device_desc_t d2 = d1;
    d2.name = "vdb";
    d2.bus_addr = 0x10002000ULL;
    d2.mmio_base = 0x10002000ULL;
    d2.irq = 2;

    uint32_t id1 = 0, gen1 = 0, id2 = 0, gen2 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d1, &id1, &gen1), 0, "register vda");
    TEST_ASSERT_EQ(device_register_ex(&d2, &id2, &gen2), 0, "register vdb");
    TEST_ASSERT(id1 != id2, "two identical models get distinct dev_ids");

    /* Duplicate name or duplicate active (bus_type, bus_addr) rejected. */
    TEST_ASSERT_EQ(device_register(&d1), -EEXIST, "duplicate name rejected");
    device_desc_t dup_addr = d1;
    dup_addr.name = "vdc";
    TEST_ASSERT_EQ(device_register(&dup_addr), -EEXIST,
                   "duplicate active (bus_type, bus_addr) rejected");

    mupix_device_info_t snap[8];
    uint64_t seq = 0;
    TEST_ASSERT_EQ(device_list(snap, 8, &seq), 2, "device_list shows both devices");

    /* Single-owner rule includes kernel drivers. */
    uint32_t kgen = 0;
    TEST_ASSERT_EQ(device_kernel_claim(id1, gen1, &kgen), 0, "kernel claims vda");
    TEST_ASSERT_EQ(device_kernel_claim(id1, gen1, &kgen), -EBUSY,
                   "second kernel claim -> EBUSY");

    process_t *p1 = make_proc(10, 0);
    sched_task_t *t1 = make_task(p1);
    process_t *p2 = make_proc(11, 0);
    sched_task_t *t2 = make_task(p2);
    process_t *p_unpriv = make_proc(12, 1000);
    sched_task_t *t_unpriv = make_task(p_unpriv);

    g_current_task = t1;
    TEST_ASSERT_EQ(device_claim(id1, gen1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                                NULL), -EBUSY, "user claim while kernel owns -> EBUSY");

    /* Legacy device_open handle is ALSO blocked while kernel owns vda! */
    int legacy_fd = device_open("vda", OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    TEST_ASSERT(legacy_fd >= 0, "legacy device_open succeeds (opening != claiming)");
    TEST_ASSERT_EQ(device_mmio_map(legacy_fd, DEVICE_MMIO_AREA_BASE), -EBUSY,
                   "legacy handle refused MMIO while kernel owns vda");

    /* Kernel releases vda -> user driver 1 claims vda, driver 2 claims vdb! */
    TEST_ASSERT_EQ(device_kernel_release(id1, gen1, kgen), 0, "kernel releases vda");

    TEST_ASSERT_EQ(device_mmio_map(legacy_fd, DEVICE_MMIO_AREA_BASE), -EACCES,
                   "unclaimed device requires a claim for MMIO");
    TEST_ASSERT_EQ(device_irq_ack(legacy_fd), -EACCES,
                   "unclaimed device requires a claim for IRQ");

    uint32_t og1 = 0, og2 = 0;
    int cfd1 = device_claim(id1, gen1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &og1);
    TEST_ASSERT(cfd1 >= 0 && og1 > 0, "driver 1 claims vda");

    /* Non-root denied */
    g_current_task = t_unpriv;
    TEST_ASSERT_EQ(device_claim(id2, gen2, OBJECT_ACCESS_READ, NULL), -EPERM,
                   "device_claim without CAP_DEVICE_CLAIM -> EPERM");

    /* Driver 2 gets EBUSY on vda, succeeds on identical second disk vdb! */
    g_current_task = t2;
    TEST_ASSERT_EQ(device_claim(id1, gen1, OBJECT_ACCESS_READ, NULL), -EBUSY,
                   "driver 2 claim on vda -> EBUSY");
    int cfd2 = device_claim(id2, gen2, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &og2);
    TEST_ASSERT(cfd2 >= 0, "driver 2 independently claims second disk vdb");

    /* Removing vda leaves vdb completely unaffected! */
    TEST_ASSERT_EQ(device_unregister(id1, gen1), 0, "unregister vda");
    TEST_ASSERT_EQ(device_mmio_map(cfd2, DEVICE_MMIO_AREA_BASE), 0,
                   "vdb still maps cleanly after vda removed");

    /* Clean up */
    TEST_ASSERT_EQ(device_release(cfd2), 0, "driver 2 releases vdb");
    fd_close(cfd2);

    g_current_task = t1;
    TEST_ASSERT_EQ(device_mmio_map(cfd1, DEVICE_MMIO_AREA_BASE), -ENODEV,
                   "removed vda claim handle returns -ENODEV");
    TEST_ASSERT_EQ(device_mmio_map(legacy_fd, DEVICE_MMIO_AREA_BASE), -ENODEV,
                   "removed vda legacy handle returns -ENODEV");
    fd_close(cfd1);
    fd_close(legacy_fd);

    TEST_ASSERT_EQ(device_unregister(id2, gen2), 0, "unregister vdb");
    g_current_task = NULL;
    destroy_proc(p1); free(t1);
    destroy_proc(p2); free(t2);
    destroy_proc(p_unpriv); free(t_unpriv);
}

static void test_hotplug_reuse_stale_gen_and_mmio_revoke(void)
{
    TEST_BEGIN("Hotplug slot reuse, stale generation rejection, MMIO unmap, crash auto-release");

    device_desc_t d = {
        .name = "nvme0",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1B36u,
        .device_id = 0x0010u,
        .class_code = 0x010802u,
        .bus_addr = device_pci_addr(0, 0, 4, 0),
        .mmio_base = 0xFEB00000ULL,
        .mmio_size = 8192,
        .irq = 11,
    };

    uint32_t id1 = 0, gen1 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id1, &gen1), 0, "register nvme0 gen1");

    process_t *p1 = make_proc(20, 0);
    sched_task_t *t1 = make_task(p1);
    g_current_task = t1;

    /* Claim, map MMIO, then call device_release -> immediate VMA unmap & revoke! */
    int cfd = device_claim(id1, gen1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(cfd >= 0, "claim nvme0");
    g_map_calls = 0;
    g_unmap_calls = 0;
    TEST_ASSERT_EQ(device_mmio_map(cfd, DEVICE_MMIO_AREA_BASE), 0, "map 8 KiB MMIO");
    TEST_ASSERT_EQ(g_map_calls, 2, "mapped 2 pages");
    TEST_ASSERT(p1->vmas != NULL, "VMA recorded");

    TEST_ASSERT_EQ(device_release(cfd), 0, "device_release succeeds");
    TEST_ASSERT_EQ(g_unmap_calls, 1, "MMIO VMA unmapped immediately on release");
    TEST_ASSERT(p1->vmas == NULL, "VMA list empty after release");
    TEST_ASSERT_EQ(device_mmio_map(cfd, DEVICE_MMIO_AREA_BASE), -ENODEV,
                   "revoked claim handle cannot re-map MMIO (-ENODEV)");
    fd_close(cfd);

    /* Re-claim, then simulate driver crash (destroy_proc without release)! */
    cfd = device_claim(id1, gen1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(cfd >= 0, "re-claim nvme0");
    g_current_task = NULL;
    destroy_proc(p1);
    free(t1);

    /* Ownership must have auto-released when crashed process closed handles! */
    process_t *p2 = make_proc(21, 0);
    sched_task_t *t2 = make_task(p2);
    g_current_task = t2;
    int cfd_old = device_claim(id1, gen1, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(cfd_old >= 0, "new driver claims nvme0 after prior driver crash");

    /* Hot-unplug gen1 and immediately hot-plug SAME bus_addr + SAME name! */
    TEST_ASSERT_EQ(device_unregister(id1, gen1), 0, "hot-unplug nvme0 gen1");
    TEST_ASSERT_EQ(device_open("nvme0", OBJECT_ACCESS_READ), -ENOENT,
                   "/devices/nvme0 unlinked after unregister");

    uint32_t id2 = 0, gen2 = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id2, &gen2), 0, "hot-plug nvme0 gen2");
    TEST_ASSERT_EQ(id2, id1, "reused freed slot");
    TEST_ASSERT(gen2 > gen1, "slot generation bumped on reuse");

    /* Stale gen1 claim request AND stale gen1 fd MUST be rejected! */
    TEST_ASSERT_EQ(device_claim(id1, gen1, OBJECT_ACCESS_READ, NULL), -ENODEV,
                   "claim with stale generation rejected (-ENODEV)");
    TEST_ASSERT_EQ(device_mmio_map(cfd_old, DEVICE_MMIO_AREA_BASE), -ENODEV,
                   "old gen1 handle cannot touch gen2 device (-ENODEV)");
    fd_close(cfd_old);

    /* Fresh gen2 claim succeeds! */
    int cfd_new = device_claim(id2, gen2, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, NULL);
    TEST_ASSERT(cfd_new >= 0, "fresh gen2 claim succeeds");
    fd_close(cfd_new);

    TEST_ASSERT_EQ(device_unregister(id2, gen2), 0, "cleanup nvme0 gen2");
    g_current_task = NULL;
    destroy_proc(p2);
    free(t2);
}

static void test_event_ring_and_overflow_resync(void)
{
    TEST_BEGIN("Event sequence ordering and ring overflow (-ERANGE) resync");

    mupix_device_info_t snap[4];
    uint64_t seq = 0;
    device_list(snap, 4, &seq);

    mupix_device_event_t ev;
    TEST_ASSERT_EQ(device_poll_event(&seq, &ev), -EAGAIN,
                   "caught-up cursor returns -EAGAIN");

    uint64_t stale_seq = seq;

    /* Emit 40 register + 40 unregister = 80 events (> 64 ring capacity). */
    for (int i = 0; i < 40; i++)
    {
        device_desc_t d = {
            .name = "evdev",
            .kind = DEVICE_KIND_INPUT,
            .bus_type = DEVICE_BUS_VIRTUAL,
            .bus_addr = (uint64_t)(i + 1),
        };
        uint32_t id = 0, gen = 0;
        TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0, "register evdev");
        TEST_ASSERT_EQ(device_unregister(id, gen), 0, "unregister evdev");
    }

    TEST_ASSERT_EQ(device_poll_event(&stale_seq, &ev), -ERANGE,
                   "dropped events trigger -ERANGE resync signal");

    /* Resync via device_list() -> fresh cursor works cleanly. */
    uint64_t fresh_seq = 0;
    TEST_ASSERT_EQ(device_list(snap, 4, &fresh_seq), 0, "list resync shows 0 active");
    device_desc_t d = {
        .name = "evlast",
        .kind = DEVICE_KIND_INPUT,
        .bus_type = DEVICE_BUS_VIRTUAL,
        .bus_addr = 999,
    };
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0, "register evlast");
    TEST_ASSERT_EQ(device_poll_event(&fresh_seq, &ev), 0, "poll delivers ADDED");
    TEST_ASSERT_EQ(ev.type, DEVICE_EVENT_ADDED, "event type is ADDED");
    TEST_ASSERT(strcmp(ev.name, "evlast") == 0, "event name matches");
    TEST_ASSERT_EQ(device_unregister(id, gen), 0, "unregister evlast");
    TEST_ASSERT_EQ(device_poll_event(&fresh_seq, &ev), 0, "poll delivers REMOVED");
    TEST_ASSERT_EQ(ev.type, DEVICE_EVENT_REMOVED, "event type is REMOVED");
}

static void test_shared_ata_ports(void)
{
    device_desc_t d = {
        .name = "master", .kind = DEVICE_KIND_BLOCK, .bus_type = DEVICE_BUS_ISA,
        .bus_addr = 1, .io_base = 0x1f0, .io_size = 8,
    };
    uint32_t id, gen, owner, slave, slave_gen;
    TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0, "register master");
    d.name = "slave";
    d.bus_addr++;
    TEST_ASSERT_EQ(device_register_ex(&d, &slave, &slave_gen), 0, "register slave");
    TEST_ASSERT_EQ(device_kernel_claim(id, gen, &owner), 0, "reserve ATA channel");
    process_t *p = make_proc(20, 0);
    g_current_task = make_task(p);
    TEST_ASSERT_EQ(device_claim(slave, slave_gen, OBJECT_ACCESS_READ, NULL),
                   -EBUSY, "shared ATA ports cannot have independent owners");
    TEST_ASSERT_EQ(device_kernel_release(id, gen, owner), 0, "release ATA channel");
    int fd = device_claim(slave, slave_gen, OBJECT_ACCESS_READ, NULL);
    TEST_ASSERT(fd >= 0, "secondary drive can claim released ports");
    TEST_ASSERT_EQ(device_kernel_claim(id, gen, &owner), -EBUSY,
                   "kernel cannot steal active ports");
    fd_close(fd);
    sched_task_t *task = g_current_task;
    g_current_task = NULL;
    destroy_proc(p);
    free(task);
    TEST_ASSERT_EQ(device_unregister(id, gen), 0, "remove master");
    TEST_ASSERT_EQ(device_unregister(slave, slave_gen), 0, "remove slave");
}

/* ------------------------------------------------------------------ */
/* Discovery / Inspection / Ownership matrix (task 02 VD1/VD2)          */
/* ------------------------------------------------------------------ */

/*
 * Deterministic PCI config space for the host simulation: every BDF reads
 * back the expected vendor/device id at offset 0 and a position-dependent
 * pattern elsewhere.  This is a strong override of device.c's weak hook.
 */
int arch_pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint16_t off,
                         uint8_t width, uint32_t *out)
{
    if (!out || width == 0 || (off & (width - 1u)) != 0 || off + width > 256u)
        return -1;
    uint32_t v = 0;
    for (uint8_t i = 0; i < width; i++) {
        const uint16_t o = (uint16_t)(off + i);
        uint8_t b;
        if (o == 0) b = 0xF4;
        else if (o == 1) b = 0x1A;
        else if (o == 2) b = 0x01;
        else if (o == 3) b = 0x10;
        else b = (uint8_t)(bus ^ (slot << 1) ^ func ^ o);
        v |= (uint32_t)b << (8u * i);
    }
    *out = v;
    return 0;
}

static void test_access_matrix(void)
{
    TEST_BEGIN("Discovery / Inspection / Ownership access matrix");

    const uintptr_t area = DEVICE_MMIO_AREA_BASE;
    mupix_device_info_t snap[DEVICE_MAX];
    mupix_device_info_t info;
    uint64_t seq = 0;
    uint32_t val = 0, count = 0;
    int nfd, wfd, rwfd, cfd, cfd2;
    uint32_t o1 = 0, o2 = 0;

    device_desc_t d = {
        .name = "mat0",
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_PCI,
        .vendor_id = 0x1AF4u,
        .device_id = 0x1001u,
        .class_code = 0x010000u,
        .bus_addr = device_pci_addr(0, 0, 8, 0),
        .mmio_base = 0xFEC00000u,
        .mmio_size = 0x1000u,
        .io_base = 0x3000u,
        .io_size = 0x10u,
        .irq = 12,
    };
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(device_register_ex(&d, &id, &gen), 0,
                   "register matrix device");

    process_t *p1 = make_proc(30, 0);
    sched_task_t *t1 = make_task(p1);
    g_current_task = t1;

    /* Row 1: enumeration without a handle. */
    int n = device_list(snap, DEVICE_MAX, &seq);
    int found = 0;
    for (int i = 0; i < n; i++)
        if (snap[i].dev_id == id && snap[i].dev_gen == gen)
            found = 1;
    TEST_ASSERT(found, "device_list enumerates the device without a claim");

    /* Row 2/3: read-only inspection on the namespace handle. */
    nfd = device_open("mat0", OBJECT_ACCESS_READ);
    TEST_ASSERT(nfd >= 0, "device_open(name, R) succeeds without a claim");
    if (nfd >= 0) {
        TEST_ASSERT_EQ(device_get_info(nfd, &info), 0,
                       "device_info works on an unclaimed namespace handle");
        TEST_ASSERT_EQ(info.dev_id, id, "device_info reports the device id");
        TEST_ASSERT_EQ(device_pci_read(nfd, 0, 4, &val), 0,
                       "PCI config inspection works without a claim");
        TEST_ASSERT_EQ(val, 0x10011AF4u,
                       "PCI config returns the device header");
        TEST_ASSERT_EQ(device_pci_read(nfd, 0, 3, &val), -EINVAL,
                       "invalid PCI config width is EINVAL");
        TEST_ASSERT_EQ(device_pci_read(nfd, 254, 4, &val), -EINVAL,
                       "out-of-range PCI config offset is EINVAL");
    }

    /* Row 2/3: WRITE on the node never becomes READ inspection. */
    wfd = device_open("mat0", OBJECT_ACCESS_WRITE);
    TEST_ASSERT(wfd >= 0, "device_open(name, W) succeeds");
    if (wfd >= 0) {
        TEST_ASSERT_EQ(device_get_info(wfd, &info), -EACCES,
                       "device_open(name, W) does not grant device_info");
        TEST_ASSERT_EQ(device_pci_read(wfd, 0, 4, &val), -EACCES,
                       "device_open(name, W) does not grant PCI inspection");
        fd_close(wfd);
    }

    /* Rows 5..8 negative: a namespace handle gets no operational control. */
    rwfd = device_open("mat0", OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    TEST_ASSERT(rwfd >= 0, "device_open(name, R|W) succeeds");
    if (rwfd >= 0) {
        TEST_ASSERT_EQ(device_mmio_map(rwfd, area), -EACCES,
                       "namespace handle cannot map MMIO");
        TEST_ASSERT_EQ(device_io_in(rwfd, 0x3000, 1), -EACCES,
                       "namespace handle cannot read I/O ports");
        TEST_ASSERT_EQ(device_irq_wait(rwfd, 0, &count), -EACCES,
                       "namespace handle cannot subscribe to IRQ");
        TEST_ASSERT_EQ(device_dma_alloc(rwfd, 4096, 0), -EACCES,
                       "namespace handle cannot allocate DMA");
        TEST_ASSERT_EQ(device_dma_quiesce(rwfd), -EINVAL,
                       "namespace handle cannot quiesce DMA");
    }

    /* Ownership: exclusive, generation-stamped, refcounted by handles. */
    TEST_ASSERT_EQ(device_claim(id, gen + 77u, OBJECT_ACCESS_READ, &o1),
                   -ENODEV, "stale dev_gen claim is ENODEV");
    cfd = device_claim(id, gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &o1);
    TEST_ASSERT(cfd >= 0 && o1 > 0, "claim succeeds and returns owner_gen");
    TEST_ASSERT_EQ(device_claim(id, gen, OBJECT_ACCESS_READ, &o2), -EBUSY,
                   "a second claim is EBUSY");
    if (cfd >= 0) {
        TEST_ASSERT_EQ(device_get_info(cfd, &info), 0, "claim handle info");
        TEST_ASSERT_EQ(info.owner_gen, o1, "claim info carries owner_gen");
        TEST_ASSERT_EQ(info.owner_pid, 30u, "claim info carries owner pid");
    }

    /* Row 2/3 positive while another process owns it: a second process can
     * still inspect (metadata + PCI config) but not operate the device. */
    process_t *p2 = make_proc(31, 0);
    sched_task_t *t2 = make_task(p2);
    g_current_task = t2;
    int ns2 = device_open("mat0", OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    TEST_ASSERT(ns2 >= 0, "second process opens the namespace node");
    if (ns2 >= 0) {
        TEST_ASSERT_EQ(device_get_info(ns2, &info), 0,
                       "metadata stays readable while another process owns it");
        TEST_ASSERT_EQ(device_pci_read(ns2, 0, 4, &val), 0,
                       "PCI inspection stays available while owned");
        TEST_ASSERT_EQ(device_mmio_map(ns2, area), -EBUSY,
                       "namespace handle of an owned device cannot map MMIO");
        TEST_ASSERT_EQ(device_claim(id, gen, OBJECT_ACCESS_READ, &o2), -EBUSY,
                       "second process claim is EBUSY");
        fd_close(ns2);
    }
    g_current_task = t1;

    /* Revocation: release invalidates the old capability immediately. */
    if (cfd >= 0) {
        TEST_ASSERT_EQ(device_release(cfd), 0, "device_release succeeds");
        TEST_ASSERT_EQ(device_get_info(cfd, &info), -ENODEV,
                       "released claim fd is ENODEV");
        TEST_ASSERT_EQ(device_mmio_map(cfd, area), -ENODEV,
                       "released claim fd cannot map MMIO");
        TEST_ASSERT_EQ(device_dma_alloc(cfd, 4096, 0), -ENODEV,
                       "released claim fd cannot allocate DMA");
        fd_close(cfd);
    }

    /* A new claim starts a new ownership generation. */
    cfd2 = device_claim(id, gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &o2);
    TEST_ASSERT(cfd2 >= 0 && o2 != o1, "re-claim gets a new owner_gen");
    if (cfd2 >= 0) {
        /* Row 5 positive: the owner maps the window, and release unmaps it. */
        const int unmaps_before = g_unmap_calls;
        TEST_ASSERT_EQ(device_mmio_map(cfd2, area), 0,
                       "the claim owner maps MMIO");
        TEST_ASSERT_EQ(device_release(cfd2), 0,
                       "release with a live MMIO mapping succeeds");
        TEST_ASSERT(g_unmap_calls > unmaps_before,
                       "release tears down the owner's MMIO mapping");
        TEST_ASSERT_EQ(device_get_info(cfd2, &info), -ENODEV,
                       "claim fd is ENODEV after release");
        fd_close(cfd2);
    }

    /* Metadata on the namespace handle survives every ownership change. */
    if (nfd >= 0) {
        TEST_ASSERT_EQ(device_get_info(nfd, &info), 0,
                       "namespace inspection survives claim/release cycles");
        fd_close(nfd);
    }

    /* Row 2 negative: a non-PCI device has no config space to inspect. */
    device_desc_t dv = {
        .name = "matv",
        .kind = DEVICE_KIND_NET,
        .bus_type = DEVICE_BUS_VIRTUAL,
        .bus_addr = 77,
    };
    uint32_t vid = 0, vgen = 0;
    TEST_ASSERT_EQ(device_register_ex(&dv, &vid, &vgen), 0,
                   "register virtual device");
    int vfd = device_open("matv", OBJECT_ACCESS_READ);
    TEST_ASSERT(vfd >= 0, "open the virtual namespace node");
    if (vfd >= 0) {
        TEST_ASSERT_EQ(device_pci_read(vfd, 0, 4, &val), -ENODEV,
                       "PCI inspection refuses a non-PCI device");
        TEST_ASSERT_EQ(device_get_info(vfd, &info), 0,
                       "non-PCI metadata is still readable");
        fd_close(vfd);
    }
    TEST_ASSERT_EQ(device_unregister(vid, vgen), 0,
                   "unregister virtual device");

    TEST_ASSERT_EQ(device_unregister(id, gen), 0, "unregister matrix device");
    g_current_task = NULL;
    destroy_proc(p1);
    destroy_proc(p2);
    free(t1);
    free(t2);
}

int main(void)
{
    TEST_ASSERT_EQ(object_init(), OBJ_OK, "object_init");
    TEST_ASSERT_EQ(device_init(), 0, "device_init");
    const int baseline_allocs = g_live_kmallocs;

    test_abi_layout();
    test_two_identical_devices_and_single_owner();
    test_hotplug_reuse_stale_gen_and_mmio_revoke();
    test_shared_ata_ports();
    test_access_matrix();
    test_event_ring_and_overflow_resync();

    TEST_ASSERT_EQ(g_live_kmallocs, baseline_allocs,
                   "zero leaked kernel kmalloc allocations across all device tests");

    printf("\nDynamic Device Manager host tests: %d passed, %d failed\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}
