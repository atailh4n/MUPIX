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
 * Real-code end-to-end host integration test for MUPIX 0.8-C:
 *   Standalone USB HID (Boot Keyboard & Boot Mouse) + USB Mass Storage (BBB/SCSI)
 *
 * Compiles and links the REAL:
 *   - drivers/usb_hid/usb_hid_core.c   (strictly public SDK headers!)
 *   - drivers/usb_msc/usb_msc_core.c   (strictly public SDK headers!)
 *   - drivers/xhci/xhci_core.c         (real xHCI 1.2 + Stop Endpoint poll cancel)
 *   - libc/src/usb_core.c              (real USB Core descriptor parser)
 *   - libc/src/keymap.c                (real US & Turkish Q UTF-8/AltGr engine)
 *   - libc/src/driver_sdk.c            (Driver SDK runtime)
 *   - kernel/device/device.c + shmem.c + object.c + vma.c + time_math.c + errno.c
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

#include <input.h>
#include <ipc.h>
#include <keymap.h>
#include <mupix_driver.h>
#include <usb_core.h>
#include "drivers/xhci/xhci_core.h"
#include "drivers/usb_hid/usb_hid_core.h"
#include "drivers/usb_msc/usb_msc_core.h"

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
#define SIM_PMM_PHYS_BASE 0x300000000ULL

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

void *kmalloc(size_t size) { return malloc(size ? size : 1); }
void kfree(void *ptr) { free(ptr); }
void panic(const char *msg) { fprintf(stderr, "PANIC: %s\n", msg); abort(); }
void console_puts(const char *s) { (void)s; }
void console_putdec(uint32_t v) { (void)v; }
void console_put_hex(uintptr_t v) { (void)v; }
phys_addr_t paging_current_dir_phys(void) { return 0x1000u; }
bool paging_user_range_ok(uintptr_t addr, size_t len, bool write) { (void)write; return addr != 0 && len > 0; }
bool paging_user_range_free(uintptr_t addr, size_t len) { return addr != 0 && len > 0; }
int map_user_page(uint64_t v, uint64_t p, uint64_t f) { (void)v; (void)p; (void)f; return 0; }
void paging_user_unmap_range(phys_addr_t d, uintptr_t v, size_t l) { (void)d; (void)v; (void)l; }

static _Thread_local sched_task_t *g_current_task = NULL;
static _Thread_local uint64_t g_tls_last_dma_pa = 0;

sched_task_t *sched_get_current(void) { return g_current_task; }
task_t *task_get_current(void) { return g_current_task; }
process_t *current_proc(void) { return g_current_task ? g_current_task->proc : NULL; }
void sched_block_prepare(wait_queue_t *wq) { (void)wq; }
void sched_block_timeout(wait_queue_t *wq, uint32_t t) { (void)wq; (void)t; }
int sched_block_finish(void) { return -ETIMEDOUT; }
sched_task_t *sched_wq_pop(wait_queue_t *wq) { (void)wq; return NULL; }
void sched_wake(sched_task_t *t, int s) { (void)t; (void)s; }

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
    if (!out) return -EINVAL;
    *out = NULL;
    if (!p || !p->objects || fd < 0 || fd >= FD_MAX) return -EBADF;
    spin_lock(&p->fd_lock);
    if (p->fd_map[fd] == OBJECT_HANDLE_INVALID ||
        object_handle_lookup(p->objects, p->fd_map[fd], &obj, &granted) != OBJ_OK || !obj)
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
    if (!p || !p->objects || !object) return -EINVAL;
    spin_lock(&p->fd_lock);
    int fd = fd_slot_alloc(p);
    if (fd < 0) { spin_unlock(&p->fd_lock); return -EMFILE; }
    int rc = object_handle_insert_granted(p->objects, object, granted_access, &h);
    if (rc != OBJ_OK) { spin_unlock(&p->fd_lock); return errno_from_object(rc); }
    p->fd_map[fd] = h;
    spin_unlock(&p->fd_lock);
    return fd;
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    process_t *p = current_proc();
    handle_t h = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;
    if (!p || !p->objects || !dir || !name) return -EBADF;
    spin_lock(&p->fd_lock);
    int fd = fd_slot_alloc(p);
    if (fd < 0) { spin_unlock(&p->fd_lock); return -EMFILE; }
    int rc = object_open(dir, name, access, p->cred, p->objects, &h, &granted);
    if (rc != OBJ_OK) { spin_unlock(&p->fd_lock); return errno_from_object(rc); }
    p->fd_map[fd] = h;
    spin_unlock(&p->fd_lock);
    return fd;
}

static int host_close_fd(process_t *p, int fd)
{
    object_header_t *obj = NULL;
    uint32_t granted = 0;
    if (!p || !p->objects || fd < 0 || fd >= FD_MAX) return -EBADF;
    spin_lock(&p->fd_lock);
    if (p->fd_map[fd] == OBJECT_HANDLE_INVALID) { spin_unlock(&p->fd_lock); return -EBADF; }
    int rc = object_close_detach(p->objects, p->fd_map[fd], &obj, &granted);
    p->fd_map[fd] = OBJECT_HANDLE_INVALID;
    spin_unlock(&p->fd_lock);
    if (rc != OBJ_OK) return errno_from_object(rc);
    object_close_finish(obj, granted);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Simulated xHCI + Live HID Keyboard/Mouse + Live SCSI-BBB Drive      */
/* ------------------------------------------------------------------ */

#define SIM_MMIO_SIZE  0x4000u
#define SIM_CAP_LEN    0x40u
#define SIM_RTS_OFF    0x1000u
#define SIM_DB_OFF     0x2000u
#define SIM_PORTS      4u
#define SIM_SLOTS      16u
#define SIM_MSC_BYTES  (256u * 1024u) /* 512 sectors * 512B */

typedef enum sim_bbb_phase
{
    BBB_EXPECT_CBW  = 0,
    BBB_EXPECT_DATA = 1,
    BBB_EXPECT_CSW  = 2,
} sim_bbb_phase_t;

typedef struct sim_scsi_bbb
{
    sim_bbb_phase_t phase;
    uint32_t        cur_tag;
    uint8_t         cur_op;
    uint64_t        cur_lba;
    uint32_t        cur_len;
    uint8_t         csw_status;
    uint32_t        csw_residue;
    uint8_t         data_buf[65536];

    uint8_t         unit_attention; /* Initial TUR fails once -> REQUEST SENSE clears it */
    uint8_t         sense_key;
    uint8_t         read_only;
    uint8_t         huge_64bit_mode; /* Simulates >2 TiB drive (READ CAP 16 + READ/WRITE 16) */
    uint8_t         stall_next_data_in;
    uint8_t         inject_phase_err;
    uint32_t        bbb_resets;
    uint32_t        flushes;
    uint64_t        last_rw16_lba;

    uint8_t         disk[SIM_MSC_BYTES];
} sim_scsi_bbb_t;

typedef struct sim_port_dev
{
    int               attached;
    uint8_t           speed;
    usb_device_desc_t dev_desc;
    uint8_t           cfg_desc[256];
    uint16_t          cfg_len;
    char              mfg[32];
    char              prod[32];

    /* HID queue (FIFO of up to 8 reports). */
    uint8_t           hid_queue[8][8];
    uint8_t           hid_len[8];
    uint8_t           hid_head, hid_tail, hid_count;
    uint32_t          hid_set_proto_cnt;
    uint32_t          hid_set_idle_cnt;

    /* MSC BBB state. */
    int               is_msc;
    sim_scsi_bbb_t    msc;
} sim_port_dev_t;

typedef struct sim_ep
{
    int      active;
    uint64_t deq_pa;
    uint8_t  cycle;
    uint8_t  halted;
} sim_ep_t;

typedef struct sim_slot
{
    int      allocated;
    uint8_t  port;
    sim_ep_t eps[32];
} sim_slot_t;

typedef struct sim_xhci
{
    uint64_t       mmio_base;
    uint32_t       usbcmd;
    uint32_t       usbsts;
    uint32_t       config_reg;
    uint64_t       dcbaap;
    uint64_t       crcr;
    uint64_t       cmd_deq_pa;
    uint8_t        cmd_cycle;
    uint32_t       iman;
    uint32_t       erstsz;
    uint64_t       erstba;
    uint64_t       erdp;
    uint64_t       ev_ring_base;
    uint32_t       ev_ring_size;
    uint32_t       ev_enqueue;
    uint8_t        ev_cycle;

    uint32_t       portsc[SIM_PORTS + 1u];
    sim_port_dev_t ports[SIM_PORTS + 1u];
    sim_slot_t     slots[SIM_SLOTS + 1u];
    uint32_t       stop_ep_count;

    uint8_t        mmio_regs[SIM_MMIO_SIZE] __attribute__((aligned(4096)));
} sim_xhci_t;

static sim_xhci_t g_xhci;

static void wr32_le(uint8_t *b, size_t off, uint32_t v)
{
    b[off] = (uint8_t)v; b[off + 1] = (uint8_t)(v >> 8);
    b[off + 2] = (uint8_t)(v >> 16); b[off + 3] = (uint8_t)(v >> 24);
}
static void wr64_le(uint8_t *b, size_t off, uint64_t v)
{
    wr32_le(b, off, (uint32_t)v); wr32_le(b, off + 4, (uint32_t)(v >> 32));
}
static uint32_t rd32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t rd64_be(const uint8_t *p)
{
    return ((uint64_t)rd32_be(p) << 32) | rd32_be(p + 4);
}
static void wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void wr64_be(uint8_t *p, uint64_t v)
{
    wr32_be(p, (uint32_t)(v >> 32)); wr32_be(p + 4, (uint32_t)v);
}

static void sync_regs(sim_xhci_t *h)
{
    wr32_le(h->mmio_regs, XHCI_CAP_CAPLENGTH, (0x0110u << 16) | SIM_CAP_LEN);
    wr32_le(h->mmio_regs, XHCI_CAP_HCSPARAMS1, (SIM_PORTS << 24) | (1u << 8) | SIM_SLOTS);
    wr32_le(h->mmio_regs, XHCI_CAP_HCSPARAMS2, 0u);
    wr32_le(h->mmio_regs, XHCI_CAP_HCCPARAMS1, 1u);
    wr32_le(h->mmio_regs, XHCI_CAP_DBOFF, SIM_DB_OFF);
    wr32_le(h->mmio_regs, XHCI_CAP_RTSOFF, SIM_RTS_OFF);
    wr32_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_USBCMD, h->usbcmd);
    wr32_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_USBSTS, h->usbsts);
    wr32_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_PAGESIZE, 1u);
    wr64_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_CRCR, h->crcr);
    wr64_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_DCBAAP, h->dcbaap);
    wr32_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_CONFIG, h->config_reg);
    for (uint32_t p = 1u; p <= SIM_PORTS; p++)
        wr32_le(h->mmio_regs, SIM_CAP_LEN + XHCI_OP_PORTSC_BASE + (p - 1u) * 0x10u, h->portsc[p]);
    const uint32_t ir0 = SIM_RTS_OFF + XHCI_IR0_OFF;
    wr32_le(h->mmio_regs, ir0 + XHCI_IR_IMAN, h->iman);
    wr32_le(h->mmio_regs, ir0 + XHCI_IR_ERSTSZ, h->erstsz);
    wr64_le(h->mmio_regs, ir0 + XHCI_IR_ERSTBA, h->erstba);
    wr64_le(h->mmio_regs, ir0 + XHCI_IR_ERDP, h->erdp);
}

static void push_ev(sim_xhci_t *h, uint64_t param, uint32_t status, uint32_t ctrl)
{
    xhci_trb_t *ring = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)h->ev_ring_base);
    if (!ring || h->ev_ring_size == 0) return;
    xhci_trb_t *e = &ring[h->ev_enqueue];
    e->param = param;
    e->status = status;
    __atomic_store_n(&e->control, (ctrl & ~1u) | (h->ev_cycle & 1u), __ATOMIC_RELEASE);
    if (++h->ev_enqueue >= h->ev_ring_size) { h->ev_enqueue = 0; h->ev_cycle ^= 1u; }
}

static void hid_enqueue(sim_port_dev_t *d, const uint8_t *rep, uint8_t len)
{
    if (d->hid_count >= 8u) return;
    memcpy(d->hid_queue[d->hid_tail], rep, len);
    d->hid_len[d->hid_tail] = len;
    d->hid_tail = (uint8_t)((d->hid_tail + 1u) % 8u);
    d->hid_count++;
}

static void sim_init_bus(sim_xhci_t *h, int msc_ro, int msc_64bit)
{
    memset(h, 0, sizeof(*h));
    h->mmio_base = 0x3A00000000ULL;
    h->usbsts = XHCI_STS_HCH;
    for (uint32_t p = 1u; p <= SIM_PORTS; p++) h->portsc[p] = XHCI_PORTSC_PP;

    /* Port 1: Boot Keyboard (03:01:01), EP 0x81 INTR IN mps=8. */
    sim_port_dev_t *k = &h->ports[1];
    k->attached = 1; k->speed = USB_SPEED_FULL;
    k->dev_desc.bLength = 18; k->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    k->dev_desc.bMaxPacketSize0 = 8; k->dev_desc.idVendor = 0x046Du; k->dev_desc.idProduct = 0xC31Cu;
    k->dev_desc.iManufacturer = 1; k->dev_desc.iProduct = 2; k->dev_desc.bNumConfigurations = 1;
    snprintf(k->mfg, sizeof(k->mfg), "Logitech"); snprintf(k->prod, sizeof(k->prod), "Boot KBD");
    const uint8_t kcfg[] = {
        9, USB_DESC_CONFIG, 25, 0, 1, 1, 0, 0xA0, 50,
        9, USB_DESC_INTERFACE, 0, 0, 1, 0x03, 0x01, 0x01, 0,
        7, USB_DESC_ENDPOINT, 0x81, USB_EP_TYPE_INTR, 8, 0, 10,
    };
    memcpy(k->cfg_desc, kcfg, sizeof(kcfg)); k->cfg_len = sizeof(kcfg);
    h->portsc[1] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | ((uint32_t)USB_SPEED_FULL << 10);

    /* Port 2: Boot Mouse (03:01:02), EP 0x81 INTR IN mps=4. */
    sim_port_dev_t *m = &h->ports[2];
    m->attached = 1; m->speed = USB_SPEED_LOW;
    m->dev_desc.bLength = 18; m->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    m->dev_desc.bMaxPacketSize0 = 8; m->dev_desc.idVendor = 0x046Du; m->dev_desc.idProduct = 0xC077u;
    m->dev_desc.iManufacturer = 1; m->dev_desc.iProduct = 2; m->dev_desc.bNumConfigurations = 1;
    snprintf(m->mfg, sizeof(m->mfg), "Logitech"); snprintf(m->prod, sizeof(m->prod), "Boot Mouse");
    const uint8_t mcfg[] = {
        9, USB_DESC_CONFIG, 25, 0, 1, 1, 0, 0xA0, 50,
        9, USB_DESC_INTERFACE, 0, 0, 1, 0x03, 0x01, 0x02, 0,
        7, USB_DESC_ENDPOINT, 0x81, USB_EP_TYPE_INTR, 4, 0, 10,
    };
    memcpy(m->cfg_desc, mcfg, sizeof(mcfg)); m->cfg_len = sizeof(mcfg);
    h->portsc[2] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | ((uint32_t)USB_SPEED_LOW << 10);

    /* Port 3: USB 3.0 Mass Storage BBB/SCSI (08:06:50), EP 0x02 OUT + 0x82 IN. */
    sim_port_dev_t *s = &h->ports[3];
    s->attached = 1; s->speed = USB_SPEED_SUPER; s->is_msc = 1;
    s->dev_desc.bLength = 18; s->dev_desc.bDescriptorType = USB_DESC_DEVICE;
    s->dev_desc.bMaxPacketSize0 = 9; s->dev_desc.idVendor = 0x0781u; s->dev_desc.idProduct = 0x5583u;
    s->dev_desc.iManufacturer = 1; s->dev_desc.iProduct = 2; s->dev_desc.bNumConfigurations = 1;
    snprintf(s->mfg, sizeof(s->mfg), "MUPIX"); snprintf(s->prod, sizeof(s->prod), "USB3 Flash");
    const uint8_t scfg[] = {
        9, USB_DESC_CONFIG, 32, 0, 1, 1, 0, 0x80, 100,
        9, USB_DESC_INTERFACE, 0, 0, 2, 0x08, 0x06, 0x50, 0,
        7, USB_DESC_ENDPOINT, 0x02, USB_EP_TYPE_BULK, 0x00, 0x04, 0,
        7, USB_DESC_ENDPOINT, 0x82, USB_EP_TYPE_BULK, 0x00, 0x04, 0,
    };
    memcpy(s->cfg_desc, scfg, sizeof(scfg)); s->cfg_len = sizeof(scfg);
    s->msc.unit_attention = 1u; /* Real flash drives report UNIT ATTENTION first! */
    s->msc.read_only = (uint8_t)msc_ro;
    s->msc.huge_64bit_mode = (uint8_t)msc_64bit;
    h->portsc[3] = XHCI_PORTSC_PP | XHCI_PORTSC_CCS | XHCI_PORTSC_PED |
                   ((uint32_t)USB_SPEED_SUPER << 10);

    sync_regs(h);
}

static void scsi_prepare_cbw(sim_scsi_bbb_t *m, const usb_msc_cbw_t *cbw)
{
    m->cur_tag = cbw->tag;
    m->cur_op  = cbw->cb[0];
    m->cur_len = cbw->data_len;
    m->csw_status = USB_MSC_CSW_PASS;
    m->csw_residue = 0;
    m->phase = (cbw->data_len > 0) ? BBB_EXPECT_DATA : BBB_EXPECT_CSW;

    switch (m->cur_op)
    {
    case SCSI_OP_INQUIRY:
        memset(m->data_buf, 0, 36);
        m->data_buf[0] = 0x00u; /* Direct Access Block Device */
        memcpy(m->data_buf + 8,  "MUPIX   ", 8);
        memcpy(m->data_buf + 16, "USB3 Flash      ", 16);
        memcpy(m->data_buf + 32, "1.00", 4);
        break;

    case SCSI_OP_TEST_UNIT_READY:
        if (m->unit_attention)
        {
            m->unit_attention = 0;
            m->sense_key = SCSI_SK_UNIT_ATTENTION;
            m->csw_status = USB_MSC_CSW_FAIL;
        }
        break;

    case SCSI_OP_REQUEST_SENSE:
        memset(m->data_buf, 0, 18);
        m->data_buf[0] = 0x70u;
        m->data_buf[2] = m->sense_key;
        m->sense_key = SCSI_SK_NO_SENSE;
        break;

    case SCSI_OP_READ_CAP_10:
        memset(m->data_buf, 0, 8);
        if (m->huge_64bit_mode)
            wr32_be(m->data_buf, 0xFFFFFFFFu); /* Forces READ CAPACITY (16)! */
        else
            wr32_be(m->data_buf, (SIM_MSC_BYTES / 512u) - 1u);
        wr32_be(m->data_buf + 4, 512u);
        break;

    case SCSI_OP_SERVICE_ACT_IN: /* READ CAPACITY (16) */
        memset(m->data_buf, 0, 32);
        wr64_be(m->data_buf, 0x1000001FFULL); /* > 2 TiB last LBA */
        wr32_be(m->data_buf + 8, 512u);
        break;

    case SCSI_OP_MODE_SENSE_6:
        memset(m->data_buf, 0, 4);
        m->data_buf[0] = 3;
        m->data_buf[2] = m->read_only ? 0x80u : 0x00u;
        break;

    case SCSI_OP_READ_10:
    case SCSI_OP_WRITE_10:
        m->cur_lba = rd32_be(cbw->cb + 2);
        if (m->cur_op == SCSI_OP_READ_10)
        {
            const uint64_t off = (m->cur_lba % 512u) * 512u;
            if (off + m->cur_len <= SIM_MSC_BYTES)
                memcpy(m->data_buf, m->disk + off, m->cur_len);
        }
        break;

    case SCSI_OP_READ_16:
    case SCSI_OP_WRITE_16:
        m->cur_lba = rd64_be(cbw->cb + 2);
        m->last_rw16_lba = m->cur_lba;
        if (m->cur_op == SCSI_OP_READ_16)
        {
            const uint64_t off = (m->cur_lba % 512u) * 512u;
            if (off + m->cur_len <= SIM_MSC_BYTES)
                memcpy(m->data_buf, m->disk + off, m->cur_len);
        }
        break;

    case SCSI_OP_SYNC_CACHE_10:
        m->flushes++;
        break;

    default:
        m->csw_status = USB_MSC_CSW_FAIL;
        m->sense_key = SCSI_SK_ILLEGAL_REQ;
        break;
    }
}

static void sim_cmd_ring(sim_xhci_t *h)
{
    for (int g = 0; g < 32; g++)
    {
        xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)h->cmd_deq_pa);
        if (!t) return;
        const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
        if ((ctrl & 1u) != h->cmd_cycle) return;
        const uint64_t pa = h->cmd_deq_pa;
        const uint32_t type = (ctrl >> 10) & 0x3Fu;
        if (type == XHCI_TRB_LINK)
        {
            h->cmd_deq_pa = t->param & ~0xFULL;
            if (ctrl & XHCI_TRB_TC) h->cmd_cycle ^= 1u;
            continue;
        }
        h->cmd_deq_pa += 16ULL;

        uint8_t sid = (uint8_t)(ctrl >> 24);
        const uint8_t dci = (uint8_t)((ctrl >> 16) & 0x1Fu);
        if (type == XHCI_TRB_ENABLE_SLOT)
        {
            sid = 0;
            for (uint32_t s = 1; s <= SIM_SLOTS; s++)
            {
                if (!h->slots[s].allocated) { memset(&h->slots[s], 0, sizeof(h->slots[s])); h->slots[s].allocated = 1; sid = (uint8_t)s; break; }
            }
        }
        else if (type == XHCI_TRB_ADDRESS_DEVICE)
        {
            const uint8_t *in = (const uint8_t *)test_phys_to_virt((phys_addr_t)t->param);
            const uint32_t *sc = (const uint32_t *)(in + 32u);
            const uint32_t *ep0 = (const uint32_t *)(in + 64u);
            h->slots[sid].port = (uint8_t)(sc[1] >> 16);
            h->slots[sid].eps[1].active = 1;
            h->slots[sid].eps[1].deq_pa = ((uint64_t)ep0[2] | ((uint64_t)ep0[3] << 32)) & ~0xFULL;
            h->slots[sid].eps[1].cycle = (uint8_t)(ep0[2] & 1u);
        }
        else if (type == XHCI_TRB_CONFIG_ENDPOINT)
        {
            const uint8_t *in = (const uint8_t *)test_phys_to_virt((phys_addr_t)t->param);
            const uint32_t add = ((const uint32_t *)in)[1];
            for (uint32_t d = 2u; d < 32u; d++)
            {
                if (!(add & (1u << d))) continue;
                const uint32_t *ec = (const uint32_t *)(in + (1u + d) * 32u);
                h->slots[sid].eps[d].active = 1;
                h->slots[sid].eps[d].deq_pa = ((uint64_t)ec[2] | ((uint64_t)ec[3] << 32)) & ~0xFULL;
                h->slots[sid].eps[d].cycle = (uint8_t)(ec[2] & 1u);
                h->slots[sid].eps[d].halted = 0;
            }
        }
        else if (type == XHCI_TRB_STOP_ENDPOINT)
        {
            h->stop_ep_count++;
        }
        else if (type == XHCI_TRB_RESET_ENDPOINT)
        {
            h->slots[sid].eps[dci].halted = 0;
        }
        else if (type == XHCI_TRB_SET_TR_DEQUEUE)
        {
            h->slots[sid].eps[dci].deq_pa = t->param & ~0xFULL;
            h->slots[sid].eps[dci].cycle = (uint8_t)(t->param & 1u);
        }
        push_ev(h, pa, (XHCI_COMP_SUCCESS << 24),
                (XHCI_TRB_CMD_COMPLETION << 10) | ((uint32_t)sid << 24));
    }
}

static void sim_ep_ring(sim_xhci_t *h, uint8_t sid, uint8_t dci)
{
    sim_slot_t *sl = &h->slots[sid];
    if (!sl->allocated || !sl->eps[dci].active) return;
    sim_port_dev_t *u = &h->ports[sl->port];
    sim_ep_t *r = &sl->eps[dci];

    if (dci == 1u) /* EP0 Control */
    {
        usb_setup_packet_t setup;
        int have = 0;
        uint64_t dpa = 0;
        uint32_t dlen = 0;
        for (int g = 0; g < 16; g++)
        {
            xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)r->deq_pa);
            if (!t) return;
            const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
            if ((ctrl & 1u) != r->cycle) return;
            const uint64_t pa = r->deq_pa;
            const uint32_t type = (ctrl >> 10) & 0x3Fu;
            if (type == XHCI_TRB_LINK) { r->deq_pa = t->param & ~0xFULL; if (ctrl & 2u) r->cycle ^= 1u; continue; }
            r->deq_pa += 16ULL;
            if (type == XHCI_TRB_SETUP) { usb_u64_to_setup(t->param, &setup); have = 1; dpa = 0; dlen = 0; }
            else if (type == XHCI_TRB_DATA) { dpa = t->param; dlen = t->status & 0x1FFFFu; }
            else if (type == XHCI_TRB_STATUS && have)
            {
                uint32_t comp = XHCI_COMP_SUCCESS, res = 0;
                uint8_t *dst = dpa ? (uint8_t *)test_phys_to_virt((phys_addr_t)dpa) : NULL;
                if (setup.bmRequestType == 0x80u && setup.bRequest == USB_REQ_GET_DESCRIPTOR && dst)
                {
                    const uint8_t dt = (uint8_t)(setup.wValue >> 8), di = (uint8_t)setup.wValue;
                    uint32_t avail = 0;
                    if (dt == USB_DESC_DEVICE) { avail = dlen < 18u ? dlen : 18u; memcpy(dst, &u->dev_desc, avail); }
                    else if (dt == USB_DESC_CONFIG) { avail = dlen < u->cfg_len ? dlen : u->cfg_len; memcpy(dst, u->cfg_desc, avail); }
                    else if (dt == USB_DESC_STRING)
                    {
                        const char *s = di == 1 ? u->mfg : u->prod;
                        size_t slen = strlen(s);
                        avail = (uint32_t)(2u + slen * 2u);
                        if (avail > dlen) { avail = dlen & ~1u; slen = (avail >= 2) ? (avail - 2) / 2 : 0; }
                        dst[0] = (uint8_t)avail; dst[1] = USB_DESC_STRING;
                        for (size_t i = 0; i < slen; i++) { dst[2 + i * 2] = (uint8_t)s[i]; dst[3 + i * 2] = 0; }
                    }
                    if (avail < dlen) { res = dlen - avail; comp = XHCI_COMP_SHORT_PACKET; }
                }
                else if (setup.bmRequestType == 0x21u && setup.bRequest == USB_HID_REQ_SET_PROTOCOL)
                {
                    u->hid_set_proto_cnt++;
                }
                else if (setup.bmRequestType == 0x21u && setup.bRequest == USB_HID_REQ_SET_IDLE)
                {
                    u->hid_set_idle_cnt++;
                }
                else if (setup.bmRequestType == 0xA1u && setup.bRequest == USB_MSC_REQ_GET_MAX_LUN && dst)
                {
                    dst[0] = 0;
                }
                else if (setup.bmRequestType == 0x21u && setup.bRequest == USB_MSC_REQ_RESET && u->is_msc)
                {
                    u->msc.bbb_resets++;
                    u->msc.phase = BBB_EXPECT_CBW;
                }
                push_ev(h, pa, (comp << 24) | res,
                        (XHCI_TRB_TRANSFER_EVENT << 10) | (1u << 16) | ((uint32_t)sid << 24));
                have = 0;
            }
        }
        return;
    }

    /* Non-EP0: Interrupt IN (HID) or Bulk OUT/IN (MSC BBB). */
    for (int g = 0; g < 8; g++)
    {
        xhci_trb_t *t = (xhci_trb_t *)test_phys_to_virt((phys_addr_t)r->deq_pa);
        if (!t) return;
        const uint32_t ctrl = __atomic_load_n(&t->control, __ATOMIC_ACQUIRE);
        if ((ctrl & 1u) != r->cycle) return;
        const uint64_t pa = r->deq_pa;
        const uint32_t type = (ctrl >> 10) & 0x3Fu;
        if (type == XHCI_TRB_LINK) { r->deq_pa = t->param & ~0xFULL; if (ctrl & 2u) r->cycle ^= 1u; continue; }

        const uint32_t len = t->status & 0x1FFFFu;
        uint8_t *buf = t->param ? (uint8_t *)test_phys_to_virt((phys_addr_t)t->param) : NULL;

        if (!u->is_msc) /* HID Interrupt IN */
        {
            if (u->hid_count == 0)
                return; /* Idle! Leave TRB pending -> exercises xhci_ep_xfer_poll Stop Endpoint! */
            r->deq_pa += 16ULL;
            uint32_t avail = u->hid_len[u->hid_head];
            if (avail > len) avail = len;
            if (buf) memcpy(buf, u->hid_queue[u->hid_head], avail);
            u->hid_head = (uint8_t)((u->hid_head + 1u) % 8u);
            u->hid_count--;
            uint32_t res = len - avail;
            uint32_t comp = res ? XHCI_COMP_SHORT_PACKET : XHCI_COMP_SUCCESS;
            push_ev(h, pa, (comp << 24) | res,
                    (XHCI_TRB_TRANSFER_EVENT << 10) | ((uint32_t)dci << 16) | ((uint32_t)sid << 24));
            return;
        }

        /* USB Mass Storage BBB state machine */
        r->deq_pa += 16ULL;
        sim_scsi_bbb_t *m = &u->msc;
        uint32_t comp = XHCI_COMP_SUCCESS, res = 0;

        if ((dci & 1u) == 0) /* Bulk OUT */
        {
            if (m->phase == BBB_EXPECT_CBW && len == sizeof(usb_msc_cbw_t) && buf)
            {
                usb_msc_cbw_t cbw;
                memcpy(&cbw, buf, sizeof(cbw));
                scsi_prepare_cbw(m, &cbw);
            }
            else if (m->phase == BBB_EXPECT_DATA && buf)
            {
                if (m->read_only)
                {
                    m->csw_status = USB_MSC_CSW_FAIL;
                    m->sense_key = SCSI_SK_DATA_PROTECT;
                }
                else
                {
                    const uint64_t off = (m->cur_lba % 512u) * 512u;
                    if (off + len <= SIM_MSC_BYTES)
                        memcpy(m->disk + off, buf, len);
                }
                m->phase = BBB_EXPECT_CSW;
            }
        }
        else /* Bulk IN */
        {
            if (m->phase == BBB_EXPECT_DATA)
            {
                if (m->stall_next_data_in)
                {
                    m->stall_next_data_in = 0;
                    r->halted = 1;
                    comp = XHCI_COMP_STALL;
                    res = len;
                    m->csw_status = USB_MSC_CSW_FAIL;
                    m->phase = BBB_EXPECT_CSW;
                }
                else
                {
                    const uint32_t n = len < m->cur_len ? len : m->cur_len;
                    if (buf) memcpy(buf, m->data_buf, n);
                    res = len - n;
                    if (res) comp = XHCI_COMP_SHORT_PACKET;
                    m->phase = BBB_EXPECT_CSW;
                }
            }
            else if (m->phase == BBB_EXPECT_CSW && len >= sizeof(usb_msc_csw_t) && buf)
            {
                usb_msc_csw_t csw;
                csw.signature = USB_MSC_CSW_SIG;
                csw.tag = m->cur_tag;
                csw.residue = m->csw_residue;
                csw.status = m->inject_phase_err ? USB_MSC_CSW_PHASE_ERR : m->csw_status;
                m->inject_phase_err = 0;
                memcpy(buf, &csw, sizeof(csw));
                m->phase = BBB_EXPECT_CBW;
            }
        }

        push_ev(h, pa, (comp << 24) | res,
                (XHCI_TRB_TRANSFER_EVENT << 10) | ((uint32_t)dci << 16) | ((uint32_t)sid << 24));
    }
}

static void sim_mmio_write(sim_xhci_t *h, size_t off, uint32_t val)
{
    const uint32_t ir0 = SIM_RTS_OFF + XHCI_IR0_OFF;
    if (off == SIM_CAP_LEN + XHCI_OP_USBCMD)
    {
        if (val & XHCI_CMD_HCRST) { h->usbcmd = 0; h->usbsts = XHCI_STS_HCH; memset(h->slots, 0, sizeof(h->slots)); }
        else { h->usbcmd = val; if (val & 1u) h->usbsts &= ~1u; else h->usbsts |= 1u; }
    }
    else if (off == SIM_CAP_LEN + XHCI_OP_CONFIG) h->config_reg = val & 0xFFu;
    else if (off == SIM_CAP_LEN + XHCI_OP_DCBAAP) h->dcbaap = (h->dcbaap & ~0xFFFFFFFFULL) | val;
    else if (off == SIM_CAP_LEN + XHCI_OP_DCBAAP + 4) h->dcbaap = (h->dcbaap & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
    else if (off == SIM_CAP_LEN + XHCI_OP_CRCR) { h->crcr = (h->crcr & ~0xFFFFFFFFULL) | val; h->cmd_deq_pa = h->crcr & ~0x3FULL; h->cmd_cycle = val & 1u; }
    else if (off == SIM_CAP_LEN + XHCI_OP_CRCR + 4) { h->crcr = (h->crcr & 0xFFFFFFFFULL) | ((uint64_t)val << 32); h->cmd_deq_pa = h->crcr & ~0x3FULL; }
    else if (off >= SIM_CAP_LEN + XHCI_OP_PORTSC_BASE && off < SIM_CAP_LEN + XHCI_OP_PORTSC_BASE + SIM_PORTS * 0x10u)
    {
        const uint32_t rel = (uint32_t)(off - (SIM_CAP_LEN + XHCI_OP_PORTSC_BASE));
        if ((rel & 0xFu) == 0)
        {
            const uint32_t p = (rel >> 4) + 1u;
            h->portsc[p] &= ~(val & XHCI_PORTSC_CHANGE_MASK);
            if ((val & XHCI_PORTSC_PR) && h->ports[p].attached)
                h->portsc[p] = (h->portsc[p] & ~XHCI_PORTSC_PR) | XHCI_PORTSC_PED | XHCI_PORTSC_PRC;
        }
    }
    else if (off == ir0 + XHCI_IR_ERSTSZ) h->erstsz = val & 0xFFFFu;
    else if (off == ir0 + XHCI_IR_ERSTBA) h->erstba = (h->erstba & ~0xFFFFFFFFULL) | val;
    else if (off == ir0 + XHCI_IR_ERSTBA + 4)
    {
        h->erstba = (h->erstba & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
        const xhci_erste_t *e = (const xhci_erste_t *)test_phys_to_virt((phys_addr_t)h->erstba);
        if (e) { h->ev_ring_base = e[0].ring_base; h->ev_ring_size = e[0].ring_size; h->ev_enqueue = 0; h->ev_cycle = 1u; }
    }
    else if (off == ir0 + XHCI_IR_ERDP) h->erdp = (h->erdp & ~0xFFFFFFFFULL) | (val & ~8u);
    else if (off == ir0 + XHCI_IR_ERDP + 4) h->erdp = (h->erdp & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
    else if (off >= SIM_DB_OFF && off < SIM_DB_OFF + ((SIM_SLOTS + 1u) << 2) && (h->usbcmd & 1u))
    {
        const uint8_t sid = (uint8_t)((off - SIM_DB_OFF) >> 2);
        if (sid == 0) sim_cmd_ring(h);
        else sim_ep_ring(h, sid, (uint8_t)(val & 0xFFu));
    }
    sync_regs(h);
}

/* SDK host bridge */
static int xlat(int rc) { if (rc < 0) { HOST_ERRNO = -rc; return -1; } return rc; }
int sdk_device_info(int fd, mupix_device_info_t *o) { return xlat(device_get_info(fd, o)); }
int sdk_mmio_map(int fd, void *v) { return xlat(device_mmio_map(fd, (uintptr_t)v)); }
int sdk_device_mmio_unmap(int fd, void *v) { return xlat(device_mmio_unmap(fd, (uintptr_t)v)); }
int sdk_io_in(int fd, uint32_t p, uint32_t w) { return xlat(device_io_in(fd, p, w)); }
int sdk_io_out(int fd, uint32_t p, uint32_t v, uint32_t w) { return xlat(device_io_out(fd, p, v, w)); }
int sdk_device_dma_alloc(int fd, size_t s, uint32_t f) { return xlat(device_dma_alloc(fd, s, f)); }
int sdk_device_dma_quiesce(int fd) { return xlat(device_dma_quiesce(fd)); }
uintptr_t sdk_dma_phys(int fd) { phys_addr_t pa = 0; int rc = dma_phys(fd, &pa); if (rc < 0) { HOST_ERRNO = -rc; return (uintptr_t)-1; } g_tls_last_dma_pa = pa; return pa; }
int sdk_shm_map(int fd, void *v, uint32_t f) { return xlat(shm_map(fd, (uintptr_t)v, f)); }
int sdk_shm_unmap(void *v) { return xlat(shm_unmap((uintptr_t)v)); }
int sdk_device_irq_wait(int fd, uint32_t t, uint32_t *c) { return xlat(device_irq_wait(fd, t, c)); }
int sdk_device_irq_ack(int fd) { return xlat(device_irq_ack(fd)); }
int sdk_device_release(int fd) { return xlat(device_release(fd)); }
int sdk_service_open(const char *n, unsigned a) { (void)n; (void)a; return 55; }
int sdk_ipc_call_v2(int ep, mupix_ipc_msg_t *m) { (void)ep; (void)m; return 0; }
int sdk_close(int fd) { return fd == 55 ? 0 : xlat(host_close_fd(current_proc(), fd)); }
ssize_t sdk_read(int fd, void *b, size_t c) { (void)fd; (void)b; (void)c; HOST_ERRNO = EAGAIN; return -1; }
void *sdk_mmap(void *a, size_t l, int p, int f, int fd, long o) { (void)a; (void)l; (void)p; (void)f; (void)fd; (void)o; if (g_tls_last_dma_pa) { void *v = test_phys_to_virt(g_tls_last_dma_pa); g_tls_last_dma_pa = 0; return v; } return (void *)-1; }
int sdk_munmap(void *a, size_t l) { (void)a; (void)l; return 0; }

static const mupix_drv_ctx_t *prep_ctx(const mupix_drv_ctx_t *ctx, mupix_drv_ctx_t *copy)
{
    *copy = *ctx;
    if (copy->mmio_mapped) copy->mmio_virt = g_xhci.mmio_regs;
    return copy;
}
int mupix_drv_mmio_read8(const mupix_drv_ctx_t *c, size_t o, uint8_t *v) { mupix_drv_ctx_t t; return sdk_real_mmio_read8(prep_ctx(c, &t), o, v); }
int mupix_drv_mmio_read16(const mupix_drv_ctx_t *c, size_t o, uint16_t *v) { mupix_drv_ctx_t t; return sdk_real_mmio_read16(prep_ctx(c, &t), o, v); }
int mupix_drv_mmio_read32(const mupix_drv_ctx_t *c, size_t o, uint32_t *v) { mupix_drv_ctx_t t; return sdk_real_mmio_read32(prep_ctx(c, &t), o, v); }
int mupix_drv_mmio_write8(const mupix_drv_ctx_t *c, size_t o, uint8_t v) { mupix_drv_ctx_t t; return sdk_real_mmio_write8(prep_ctx(c, &t), o, v); }
int mupix_drv_mmio_write16(const mupix_drv_ctx_t *c, size_t o, uint16_t v) { mupix_drv_ctx_t t; return sdk_real_mmio_write16(prep_ctx(c, &t), o, v); }
int mupix_drv_mmio_write32(const mupix_drv_ctx_t *c, size_t o, uint32_t v)
{
    mupix_drv_ctx_t t;
    int rc = sdk_real_mmio_write32(prep_ctx(c, &t), o, v);
    if (rc == 0) sim_mmio_write(&g_xhci, o, v);
    return rc;
}

/* Direct xHCI transport bindings for HID & MSC cores */
static int xhci_tr_ctrl(void *ctx, uint8_t slot, const usb_setup_packet_t *s, void *d, uint32_t l)
{
    return xhci_control_xfer((xhci_dev_t *)ctx, slot, s, d, l);
}
static int xhci_tr_intr(void *ctx, uint8_t slot, uint8_t ep, void *d, uint32_t l, uint16_t poll_ms)
{
    return xhci_ep_xfer_poll((xhci_dev_t *)ctx, slot, ep, d, l, poll_ms ? 64u : 0u);
}
static int xhci_tr_bulk(void *ctx, uint8_t slot, uint8_t ep, void *d, uint32_t l)
{
    return xhci_ep_xfer((xhci_dev_t *)ctx, slot, ep, d, l);
}
static int xhci_tr_reset_ep(void *ctx, uint8_t slot, uint8_t ep)
{
    return xhci_reset_endpoint((xhci_dev_t *)ctx, slot, ep);
}

/* ------------------------------------------------------------------ */
/* Test 1: USB HID Keyboard + Real US & Turkish Q (trq) Keymap Engine  */
/* ------------------------------------------------------------------ */

static void test_hid_kbd_and_keymap(void)
{
    TEST_BEGIN("USB HID Boot Keyboard -> canonical events -> real US & Turkish Q (trq) keymap");

    /* Verify input_pack_event_meta round-trip. */
    const uint64_t packed = input_pack_event_meta(MUPIX_EV_KEY, MUPIX_KEY_A,
                                                  MUPIX_MOD_LSHIFT, MUPIX_INPUT_DEV_USB);
    uint16_t ty = 0, cd = 0, mo = 0, dv = 0;
    input_unpack_event_meta(packed, &ty, &cd, &mo, &dv);
    TEST_ASSERT(ty == MUPIX_EV_KEY && cd == MUPIX_KEY_A &&
                mo == MUPIX_MOD_LSHIFT && dv == MUPIX_INPUT_DEV_USB,
                "INPUT_OP_INJECT_EVENT metadata pack/unpack exact");

    usb_hid_kbd_t kbd;
    usb_hid_kbd_init(&kbd, 1, 0, 0x81, 8);
    mupix_keymap_state_t km_us, km_tr;
    mupix_keymap_init(&km_us, "us");
    mupix_keymap_init(&km_tr, "trq");

    mupix_input_event_t evs[USB_HID_MAX_EVENTS];
    uint8_t out[MUPIX_KEYMAP_OUT_MAX];

    /* Press Left-Shift (mod 0x02) + 'M' (usage 0x10). */
    const uint8_t r_shift_m[8] = { 0x02, 0, 0x10, 0, 0, 0, 0, 0 };
    int n = usb_hid_kbd_process_report(&kbd, r_shift_m, 8, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(n, 2, "Shift + M emits 2 press events");
    TEST_ASSERT_EQ(evs[0].device_id, MUPIX_INPUT_DEV_USB, "device_id is MUPIX_INPUT_DEV_USB");
    TEST_ASSERT_EQ(evs[1].code, MUPIX_KEY_M, "usage 0x10 -> MUPIX_KEY_M");

    int produced = 0;
    for (int i = 0; i < n; i++)
        produced += mupix_keymap_translate(&km_us, &evs[i], out);
    TEST_ASSERT_EQ(produced, 1, "Shift+M translates to 1 ASCII byte");
    TEST_ASSERT_EQ(out[0], 'M', "US keymap outputs uppercase 'M'");

    /* Phantom ErrorRollOver (0x01) must be ignored without releasing held keys! */
    const uint8_t r_phantom[8] = { 0x02, 0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01 };
    TEST_ASSERT_EQ(usb_hid_kbd_process_report(&kbd, r_phantom, 8, evs, USB_HID_MAX_EVENTS),
                   0, "ErrorRollOver phantom report ignored cleanly");

    /* Release all keys. */
    const uint8_t r_empty[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    n = usb_hid_kbd_process_report(&kbd, r_empty, 8, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(n, 2, "releasing Shift+M emits 2 release events");
    for (int i = 0; i < n; i++)
        (void)mupix_keymap_translate(&km_us, &evs[i], out);

    /* Turkish Q (trq): usage 0x2F (LEFTBRACE) -> 'ğ' (UTF-8 0xC4 0x9F)! */
    const uint8_t r_gbreve[8] = { 0, 0, 0x2F, 0, 0, 0, 0, 0 };
    n = usb_hid_kbd_process_report(&kbd, r_gbreve, 8, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(n, 1, "usage 0x2F emits 1 event");
    int tr_len = mupix_keymap_translate(&km_tr, &evs[0], out);
    TEST_ASSERT_EQ(tr_len, 2, "Turkish Q ğ produces 2-byte UTF-8");
    TEST_ASSERT(out[0] == 0xC4u && out[1] == 0x9Fu, "UTF-8 bytes match 'ğ'");
    (void)usb_hid_kbd_process_report(&kbd, r_empty, 8, evs, USB_HID_MAX_EVENTS);
    (void)mupix_keymap_translate(&km_tr, &evs[0], out);

    /* Turkish Q ISO 102nd key (usage 0x64) -> '<', and AltGr (0x40) + Q (0x14) -> '@'! */
    const uint8_t r_102[8] = { 0, 0, 0x64, 0, 0, 0, 0, 0 };
    n = usb_hid_kbd_process_report(&kbd, r_102, 8, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(evs[0].code, MUPIX_KEY_102ND, "usage 0x64 -> MUPIX_KEY_102ND");
    tr_len = mupix_keymap_translate(&km_tr, &evs[0], out);
    TEST_ASSERT(tr_len == 1 && out[0] == '<', "Turkish Q 102ND outputs '<'");
    (void)usb_hid_kbd_process_report(&kbd, r_empty, 8, evs, USB_HID_MAX_EVENTS);

    const uint8_t r_altgr_q[8] = { 0x40, 0, 0x14, 0, 0, 0, 0, 0 };
    n = usb_hid_kbd_process_report(&kbd, r_altgr_q, 8, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(n, 2, "AltGr + Q emits 2 events");
    tr_len = 0;
    for (int i = 0; i < n; i++)
        tr_len += mupix_keymap_translate(&km_tr, &evs[i], out);
    TEST_ASSERT(tr_len == 1 && out[0] == '@', "Turkish Q AltGr+Q outputs '@'");

    /* Boot Mouse: Left click + negative dx/dy + wheel scroll -> EV_SYN. */
    usb_hid_mouse_t mouse;
    usb_hid_mouse_init(&mouse, 2, 0, 0x81, 4);
    const uint8_t m_rep[4] = { 0x01u, (uint8_t)(-5), 12u, (uint8_t)(-1) };
    n = usb_hid_mouse_process_report(&mouse, m_rep, 4, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(n, 5, "mouse click + dx + dy + wheel emits 4 events + EV_SYN");
    TEST_ASSERT(evs[0].type == MUPIX_EV_KEY && evs[0].code == MUPIX_BTN_LEFT && evs[0].value == 1,
                "BTN_LEFT press emitted");
    TEST_ASSERT(evs[1].type == MUPIX_EV_REL && evs[1].code == MUPIX_REL_X && evs[1].value == -5,
                "signed negative REL_X = -5");
    TEST_ASSERT(evs[2].type == MUPIX_EV_REL && evs[2].code == MUPIX_REL_Y && evs[2].value == 12,
                "REL_Y = +12");
    TEST_ASSERT(evs[3].type == MUPIX_EV_REL && evs[3].code == MUPIX_REL_WHEEL && evs[3].value == -1,
                "signed REL_WHEEL = -1");
    TEST_ASSERT(evs[4].type == MUPIX_EV_SYN, "trailing EV_SYN emitted");

    /* Idle mouse report emits 0 events. */
    const uint8_t m_idle[4] = { 0x01u, 0, 0, 0 };
    TEST_ASSERT_EQ(usb_hid_mouse_process_report(&mouse, m_idle, 4, evs, USB_HID_MAX_EVENTS),
                   0, "unchanged mouse report emits 0 events");
}

/* ------------------------------------------------------------------ */
/* Test 2: Full End-to-End USB HID + Mass Storage over REAL xHCI 1.1   */
/* ------------------------------------------------------------------ */

static int bring_up_xhci(uint8_t bus, const char *name, int msc_ro, int msc_64bit,
                         mupix_drv_ctx_t *sdk, xhci_dev_t *xdev)
{
    sim_init_bus(&g_xhci, msc_ro, msc_64bit);

    device_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.name = name;
    desc.kind = DEVICE_KIND_USB;
    desc.bus_type = DEVICE_BUS_PCI;
    desc.vendor_id = 0x8086u;
    desc.device_id = 0xA0EDu;
    desc.class_code = 0x0C0330u;
    desc.bus_addr = device_pci_addr(0, bus, 0x14, 0);
    desc.mmio_base = (phys_addr_t)g_xhci.mmio_base;
    desc.mmio_size = SIM_MMIO_SIZE;

    uint32_t dev_id = 0, dev_gen = 0, owner_gen = 0;
    if (device_register_ex(&desc, &dev_id, &dev_gen) != 0)
        return -1;
    int fd = device_claim(dev_id, dev_gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &owner_gen);
    if (fd < 0)
        return -1;
    if (mupix_drv_init_from_fd(sdk, fd, dev_id, dev_gen, owner_gen) < 0)
        return -1;
    return xhci_init(xdev, sdk);
}

static void test_end_to_end_hid_and_msc_over_xhci(void)
{
    TEST_BEGIN("End-to-end USB HID (idle Stop Endpoint + keys + mouse) & MSC (BBB/SCSI) over real xHCI");

    pmm_reset();
    object_init();
    device_init();

    process_t *p = make_proc(401, 0);
    sched_task_t *t = make_task(p);
    g_current_task = t;

    mupix_drv_ctx_t sdk;
    xhci_dev_t xdev;
    TEST_ASSERT_EQ(bring_up_xhci(1, "pci-01.14.0", 0, 0, &sdk, &xdev), 0,
                   "xHCI initialized with HID KBD + HID Mouse + USB3 MSC");
    TEST_ASSERT_EQ(xdev.attached_count, 3u, "3 USB devices enumerated");

    mupix_usb_dev_info_t devs[8];
    const int n = xhci_list_devices(&xdev, devs, 8);
    TEST_ASSERT_EQ(n, 3, "listed 3 USB devices");

    const usb_hid_transport_t hid_tr = {
        .control_xfer = xhci_tr_ctrl,
        .intr_in      = xhci_tr_intr,
        .reset_ep     = xhci_tr_reset_ep,
    };
    const usb_msc_transport_t msc_tr = {
        .control_xfer = xhci_tr_ctrl,
        .bulk_xfer    = xhci_tr_bulk,
        .reset_ep     = xhci_tr_reset_ep,
    };

    usb_hid_kbd_t kbd;
    usb_hid_mouse_t mouse;
    usb_msc_dev_t msc;
    int got_kbd = 0, got_mouse = 0, got_msc = 0;

    for (int i = 0; i < n; i++)
    {
        uint8_t ep_in = 0, ep_out = 0;
        uint16_t mps = 0;
        if (usb_hid_is_boot_kbd(&devs[i], &ep_in, &mps))
        {
            TEST_ASSERT_EQ(usb_hid_configure_boot(&hid_tr, &xdev,
                                                  (uint8_t)devs[i].slot_id,
                                                  devs[i].iface_number), 0,
                           "HID keyboard SET_PROTOCOL+SET_IDLE");
            usb_hid_kbd_init(&kbd, (uint8_t)devs[i].slot_id,
                             devs[i].iface_number, ep_in, mps);
            got_kbd = 1;
        }
        else if (usb_hid_is_boot_mouse(&devs[i], &ep_in, &mps))
        {
            TEST_ASSERT_EQ(usb_hid_configure_boot(&hid_tr, &xdev,
                                                  (uint8_t)devs[i].slot_id,
                                                  devs[i].iface_number), 0,
                           "HID mouse SET_PROTOCOL+SET_IDLE");
            usb_hid_mouse_init(&mouse, (uint8_t)devs[i].slot_id,
                               devs[i].iface_number, ep_in, mps);
            got_mouse = 1;
        }
        else if (usb_msc_is_bbb_device(&devs[i], &ep_in, &ep_out))
        {
            TEST_ASSERT_EQ(usb_msc_init(&msc, &msc_tr, &xdev,
                                        (uint8_t)devs[i].slot_id,
                                        devs[i].iface_number, ep_in, ep_out), 0,
                           "USB MSC init (INQUIRY + UNIT ATTENTION sense + READ CAP 10 + MODE SENSE)");
            got_msc = 1;
        }
    }
    TEST_ASSERT(got_kbd && got_mouse && got_msc, "all 3 class drivers bound cleanly");
    TEST_ASSERT_EQ(g_xhci.ports[1].hid_set_proto_cnt, 1u, "keyboard received SET_PROTOCOL(Boot)");
    TEST_ASSERT_EQ(g_xhci.ports[1].hid_set_idle_cnt, 1u, "keyboard received SET_IDLE(0)");

    /* --- HID Keyboard: idle poll uses Stop Endpoint + Set TR Dequeue without faulting xHCI! --- */
    mupix_input_event_t evs[USB_HID_MAX_EVENTS];
    TEST_ASSERT_EQ(usb_hid_kbd_poll(&kbd, &hid_tr, &xdev, 4u, evs, USB_HID_MAX_EVENTS),
                   0, "idle HID keyboard poll returns 0 events (-EAGAIN handled)");
    TEST_ASSERT_EQ(g_xhci.stop_ep_count, 1u, "xHCI issued Stop Endpoint for idle Interrupt IN");
    TEST_ASSERT_EQ(xdev.faulted, 0, "idle HID poll does NOT fault xHCI");

    /* Now press Shift + 'A' on virtual keyboard and poll over real xHCI! */
    const uint8_t rep_a[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };
    hid_enqueue(&g_xhci.ports[1], rep_a, 8);
    int kn = usb_hid_kbd_poll(&kbd, &hid_tr, &xdev, 4u, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(kn, 2, "live xHCI keyboard poll emits Shift + A");
    mupix_keymap_state_t km;
    mupix_keymap_init(&km, "us");
    uint8_t ch[MUPIX_KEYMAP_OUT_MAX];
    int clen = 0;
    for (int i = 0; i < kn; i++)
        clen += mupix_keymap_translate(&km, &evs[i], ch);
    TEST_ASSERT(clen == 1 && ch[0] == 'A', "live xHCI HID keystroke translated to 'A'");

    /* Live mouse event over real xHCI! */
    const uint8_t mrep[4] = { 0x02u, 15u, (uint8_t)(-7), 2u };
    hid_enqueue(&g_xhci.ports[2], mrep, 4);
    int mn = usb_hid_mouse_poll(&mouse, &hid_tr, &xdev, 4u, evs, USB_HID_MAX_EVENTS);
    TEST_ASSERT_EQ(mn, 5, "live xHCI mouse poll emits Right-click + dx + dy + wheel + SYN");
    TEST_ASSERT(evs[0].code == MUPIX_BTN_RIGHT && evs[1].value == 15 &&
                evs[2].value == -7 && evs[3].value == 2,
                "live xHCI mouse payload verified");

    /* --- USB Mass Storage (BBB / SCSI) over real xHCI --- */
    TEST_ASSERT(strcmp(msc.vendor, "MUPIX") == 0 && strcmp(msc.product, "USB3 Flash") == 0,
                "SCSI INQUIRY vendor/product decoded");
    TEST_ASSERT_EQ(msc.sector_size, 512u, "MSC sector_size == 512");
    TEST_ASSERT_EQ(msc.sector_count, 512u, "MSC sector_count == 512");
    TEST_ASSERT_EQ(msc.read_only, 0u, "MSC writable");

    /* 64 KiB (128 sectors -> 4 x 16 KiB BBB chunks!) write + readback + FLUSH. */
    uint8_t wbuf[65536], rbuf[65536];
    for (size_t i = 0; i < sizeof(wbuf); i++)
        wbuf[i] = (uint8_t)((i * 41u + 0x77u) & 0xFFu);

    TEST_ASSERT_EQ(usb_msc_write(&msc, 32, 128, wbuf), 0, "64 KiB SCSI WRITE(10) succeeds");
    memset(rbuf, 0, sizeof(rbuf));
    TEST_ASSERT_EQ(usb_msc_read(&msc, 32, 128, rbuf), 0, "64 KiB SCSI READ(10) succeeds");
    TEST_ASSERT(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0, "64 KiB USB flash data byte-identical");
    TEST_ASSERT_EQ(usb_msc_flush(&msc), 0, "SCSI SYNCHRONIZE CACHE(10) succeeds");
    TEST_ASSERT_EQ(g_xhci.ports[3].msc.flushes, 1u, "device executed SYNCHRONIZE CACHE");

    /* Range check before issuing SCSI command. */
    TEST_ASSERT_EQ(usb_msc_read(&msc, 512, 1, rbuf), -ERANGE, "OOB LBA rejected");

    /* BBB Bulk IN STALL recovery: fails current op, clears halt, next read succeeds! */
    g_xhci.ports[3].msc.stall_next_data_in = 1;
    TEST_ASSERT_EQ(usb_msc_read(&msc, 32, 1, rbuf), -EIO,
                   "stalled Bulk IN fails gracefully after clearing halt & reading CSW");
    memset(rbuf, 0, 512);
    TEST_ASSERT_EQ(usb_msc_read(&msc, 32, 1, rbuf), 0,
                   "subsequent READ(10) succeeds after BBB stall recovery");
    TEST_ASSERT(memcmp(wbuf, rbuf, 512) == 0, "sector data intact after stall recovery");

    /* BBB Phase Error (CSW status 2) triggers Bulk-Only Mass Storage Reset (0xFF)! */
    g_xhci.ports[3].msc.inject_phase_err = 1;
    TEST_ASSERT_EQ(usb_msc_read(&msc, 32, 1, rbuf), -EIO,
                   "CSW Phase Error returns -EIO and triggers BBB reset");
    TEST_ASSERT_EQ(msc.resets_done, 1u, "usb_msc performed Bulk-Only Mass Storage Reset");
    TEST_ASSERT_EQ(g_xhci.ports[3].msc.bbb_resets, 1u, "device received class reset 0xFF");
    TEST_ASSERT_EQ(usb_msc_read(&msc, 32, 1, rbuf), 0,
                   "subsequent READ(10) succeeds after BBB reset recovery");

    xhci_shutdown(&xdev);
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM pages leaked after xHCI shutdown");

    /* --- Test 2B: Write-Protected & >2 TiB (READ CAPACITY 16 + READ/WRITE 16) USB Drive --- */
    TEST_ASSERT_EQ(bring_up_xhci(2, "pci-02.14.0", 1, 1, &sdk, &xdev), 0,
                   "xHCI initialized with >2 TiB RO USB drive");
    const int n2 = xhci_list_devices(&xdev, devs, 8);
    int bound_huge = 0;
    for (int i = 0; i < n2; i++)
    {
        uint8_t ep_in = 0, ep_out = 0;
        if (usb_msc_is_bbb_device(&devs[i], &ep_in, &ep_out))
        {
            TEST_ASSERT_EQ(usb_msc_init(&msc, &msc_tr, &xdev,
                                        (uint8_t)devs[i].slot_id,
                                        devs[i].iface_number, ep_in, ep_out), 0,
                           ">2 TiB RO USB drive init (READ CAPACITY 16 + MODE SENSE WP)");
            bound_huge = 1;
            break;
        }
    }
    TEST_ASSERT(bound_huge, ">2 TiB drive bound");
    TEST_ASSERT_EQ(msc.read_only, 1u, "hardware write-protect detected via MODE SENSE");
    TEST_ASSERT_EQ(msc.use_16byte_rw, 1u, "READ CAPACITY (16) enabled 16-byte CDBs");
    TEST_ASSERT(msc.sector_count == 0x100000200ULL, "64-bit sector count decoded");
    TEST_ASSERT_EQ(usb_msc_write(&msc, 0x100000010ULL, 1, wbuf), -EROFS,
                   "write to WP USB drive rejected with -EROFS");
    TEST_ASSERT_EQ(usb_msc_read(&msc, 0x100000010ULL, 1, rbuf), 0,
                   "64-bit LBA READ(16) succeeds");
    TEST_ASSERT(g_xhci.ports[3].msc.last_rw16_lba == 0x100000010ULL,
                "controller received exact 64-bit LBA in READ(16)");

    xhci_shutdown(&xdev);
    mupix_drv_shutdown(&sdk, xdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after >2 TiB test");

    destroy_proc(p);
    free(t);
    g_current_task = NULL;
}

int main(void)
{
    printf("=== MUPIX 0.8-C USB HID & Mass Storage Integration Tests ===\n\n");

    test_hid_kbd_and_keymap();
    test_end_to_end_hid_and_msc_over_xhci();

    printf("\n=== Summary: %d passed, %d failed ===\n",
           tests_passed, tests_failed);
    return tests_failed != 0 ? 1 : 0;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
