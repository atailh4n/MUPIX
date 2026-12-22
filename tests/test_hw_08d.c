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

extern int *__errno_location(void);
#define HOST_ERRNO (*__errno_location())

/*
 * Real-code end-to-end host integration test for MUPIX 0.8-D:
 *   - Standalone AHCI 1.3.1 / SATA Driver        (drivers/ahci/ahci_core.c)
 *   - Standalone Intel e1000 / e1000e Driver     (drivers/e1000/e1000_core.c)
 *   - Standalone Intel HD Audio (HDA 1.0a)       (drivers/hda/hda_core.c)
 *   - Real Driver SDK                            (libc/src/driver_sdk.c)
 *   - Real Driver Manager manifest upgrade/match (user/drvmgr/drvmgr_core.c)
 *   - Real Kernel Device Manager + SHM/DMA       (kernel/device/device.c, shmem.c, object.c, vma.c)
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
#include "drivers/ahci/ahci_core.h"
#include "drivers/e1000/e1000_core.h"
#include "drivers/hda/hda_core.h"
#include "faultinject/fi.h"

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
#define SIM_PMM_PHYS_BASE 0x100000000ULL /* Above 4 GiB to exercise 64-bit DMA! */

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
/* Minimal kernel allocator, paging, scheduler & process/FD stubs      */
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
/* Simulated Hardware 1: AHCI 1.3.1 / SATA Controller                  */
/* ------------------------------------------------------------------ */

#define SIM_AHCI_MMIO_BASE 0xFE100000ULL
#define SIM_AHCI_MMIO_SIZE 0x2000u
#define SIM_AHCI_SECTORS   512u /* 256 KiB simulated SATA disk */

typedef struct sim_ahci_hw
{
    uint64_t mmio_base;
    uint32_t mmio_size;
    uint8_t  regs[SIM_AHCI_MMIO_SIZE];
    uint8_t  disk[SIM_AHCI_SECTORS * 512u];

    uint32_t bohc_handoffs;
    uint32_t identify_cmds;
    uint32_t read_cmds;
    uint32_t write_cmds;
    uint32_t flush_cmds;
    uint32_t max_prds_seen;
    uint32_t irq;
    uint32_t irqs_fired;

    int      inject_tfes;
    int      hang_cmd;
    int      hang_port_stop;
    int      defer_next_cmd;
    int      pending_cmd;
} sim_ahci_hw_t;

static sim_ahci_hw_t g_ahci;

static void wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    memcpy(buf + off, &v, 4);
}
static uint32_t rd32_le(const uint8_t *buf, size_t off)
{
    uint32_t v = 0;
    memcpy(&v, buf + off, 4);
    return v;
}
static void wr16_le(uint8_t *buf, size_t off, uint16_t v)
{
    memcpy(buf + off, &v, 2);
}
static uint16_t rd16_le(const uint8_t *buf, size_t off)
{
    uint16_t v = 0;
    memcpy(&v, buf + off, 2);
    return v;
}

static void sim_ahci_reset_hw(int preserve_disk)
{
    uint8_t saved[sizeof(g_ahci.disk)];
    if (preserve_disk)
        memcpy(saved, g_ahci.disk, sizeof(saved));
    memset(&g_ahci, 0, sizeof(g_ahci));
    if (preserve_disk)
        memcpy(g_ahci.disk, saved, sizeof(saved));

    g_ahci.mmio_base = SIM_AHCI_MMIO_BASE;
    g_ahci.mmio_size = SIM_AHCI_MMIO_SIZE;

    /* CAP: S64A=1 (bit 31), NP=3 (4 ports), NCS=31 (32 slots) */
    wr32_le(g_ahci.regs, AHCI_REG_CAP, (1u << 31) | (31u << 8) | 3u);
    /* CAP2: BOH=1 (BIOS/OS Handoff supported) */
    wr32_le(g_ahci.regs, AHCI_REG_CAP2, AHCI_CAP2_BOH);
    /* BOHC: BIOS initially owns controller (BOS=1) */
    wr32_le(g_ahci.regs, AHCI_REG_BOHC, AHCI_BOHC_BOS);
    /* PI: Port 0 (ATAPI optical) and Port 2 (SATA SSD) implemented */
    wr32_le(g_ahci.regs, AHCI_REG_PI, (1u << 0) | (1u << 2));
    wr32_le(g_ahci.regs, AHCI_REG_VS, 0x00010301u);

    /* Port 0: ATAPI device (must be skipped by AHCI ATA driver) */
    const uint32_t p0 = AHCI_PORT_BASE(0);
    wr32_le(g_ahci.regs, p0 + AHCI_PX_SSTS, 0x113u); /* DET=3, IPM=1 */
    wr32_le(g_ahci.regs, p0 + AHCI_PX_SIG, SATA_SIG_ATAPI);

    /* Port 2: SATA ATA SSD */
    const uint32_t p2 = AHCI_PORT_BASE(2);
    wr32_le(g_ahci.regs, p2 + AHCI_PX_SSTS, 0x113u); /* DET=3, IPM=1 */
    wr32_le(g_ahci.regs, p2 + AHCI_PX_SIG, SATA_SIG_ATA);
    wr32_le(g_ahci.regs, p2 + AHCI_PX_TFD, 0x50u); /* DRDY|DSC, BSY=0, DRQ=0 */
}

static void sim_ahci_fill_identify(uint8_t out[512])
{
    memset(out, 0, 512);
    /* Word 27..46: byte-swapped ATA model string */
    static const char model[] = "MUPIX SATA SSD 0.8D";
    char padded[40];
    memset(padded, ' ', sizeof(padded));
    memcpy(padded, model, strlen(model));
    for (int i = 0; i < 40; i += 2)
    {
        out[54 + i] = (uint8_t)padded[i + 1];
        out[54 + i + 1] = (uint8_t)padded[i];
    }
    /* Word 83 bit 10 = LBA48 supported, bit 12/13 = FLUSH CACHE / EXT */
    uint16_t w83 = (uint16_t)((1u << 10) | (1u << 13));
    memcpy(out + 83 * 2, &w83, 2);
    /* Word 100..103 = 64-bit LBA48 sector count */
    uint64_t lba48 = SIM_AHCI_SECTORS;
    memcpy(out + 100 * 2, &lba48, 8);
}

static void sim_ahci_raise_irq(uint32_t pbase, uint32_t bits)
{
    const uint32_t pis = rd32_le(g_ahci.regs, pbase + AHCI_PX_IS) | bits;
    wr32_le(g_ahci.regs, pbase + AHCI_PX_IS, pis);

    const uint32_t ghc = rd32_le(g_ahci.regs, AHCI_REG_GHC);
    const uint32_t pie = rd32_le(g_ahci.regs, pbase + AHCI_PX_IE);
    if (g_ahci.irq != 0 && (ghc & AHCI_GHC_IE) && (pie & bits))
    {
        g_ahci.irqs_fired++;
        device_irq_dispatch(g_ahci.irq);
    }
}

static void sim_ahci_exec_port2_slot0(void)
{
    const uint32_t p2 = AHCI_PORT_BASE(2);
    const uint64_t clb_pa = (uint64_t)rd32_le(g_ahci.regs, p2 + AHCI_PX_CLB) |
                            ((uint64_t)rd32_le(g_ahci.regs, p2 + AHCI_PX_CLBU) << 32);
    ahci_cmd_hdr_t *hdr = (ahci_cmd_hdr_t *)test_phys_to_virt((phys_addr_t)clb_pa);
    if (!hdr)
        return;

    const uint64_t ctba_pa = (uint64_t)hdr->ctba | ((uint64_t)hdr->ctbau << 32);
    uint8_t *tbl_raw = (uint8_t *)test_phys_to_virt((phys_addr_t)ctba_pa);
    if (!tbl_raw)
        return;

    const ahci_fis_h2d_t *cfis = (const ahci_fis_h2d_t *)tbl_raw;
    const ahci_prdt_entry_t *prdt = (const ahci_prdt_entry_t *)(tbl_raw + 0x80u);

    if (g_ahci.hang_cmd)
        return; /* Leave PxCI bit 0 set so driver times out */

    if (g_ahci.inject_tfes)
    {
        wr32_le(g_ahci.regs, p2 + AHCI_PX_IS, AHCI_PXIS_TFES);
        wr32_le(g_ahci.regs, p2 + AHCI_PX_TFD, AHCI_PXTFD_ERR);
        wr32_le(g_ahci.regs, p2 + AHCI_PX_CI, 0u);
        sim_ahci_raise_irq(p2, AHCI_PXIS_TFES);
        return;
    }

    const uint8_t cmd = cfis->command;
    const uint16_t prdtl = hdr->prdtl;
    if (prdtl > g_ahci.max_prds_seen)
        g_ahci.max_prds_seen = prdtl;

    if (cmd == ATA_CMD_IDENTIFY)
    {
        g_ahci.identify_cmds++;
        uint8_t idbuf[512];
        sim_ahci_fill_identify(idbuf);
        if (prdtl >= 1)
        {
            const uint64_t dba = (uint64_t)prdt[0].dba |
                                 ((uint64_t)prdt[0].dbau << 32);
            void *dst = test_phys_to_virt((phys_addr_t)dba);
            if (dst)
                memcpy(dst, idbuf, 512);
            hdr->prdbc = 512u;
        }
    }
    else if (cmd == ATA_CMD_READ_DMA_EXT || cmd == ATA_CMD_READ_DMA ||
             cmd == ATA_CMD_WRITE_DMA_EXT || cmd == ATA_CMD_WRITE_DMA)
    {
        const int is_write = (cmd == ATA_CMD_WRITE_DMA_EXT || cmd == ATA_CMD_WRITE_DMA);
        const uint64_t lba = (uint64_t)cfis->lba0 |
                             ((uint64_t)cfis->lba1 << 8) |
                             ((uint64_t)cfis->lba2 << 16) |
                             ((uint64_t)cfis->lba3 << 24) |
                             ((uint64_t)cfis->lba4 << 32) |
                             ((uint64_t)cfis->lba5 << 40);
        const uint32_t count = (uint32_t)cfis->countl |
                               ((uint32_t)cfis->counth << 8);
        size_t disk_off = (size_t)lba * 512u;
        size_t rem = (size_t)count * 512u;
        uint32_t done = 0;

        for (uint16_t i = 0; i < prdtl && rem > 0; i++)
        {
            const uint64_t dba = (uint64_t)prdt[i].dba |
                                 ((uint64_t)prdt[i].dbau << 32);
            const size_t dbc = (size_t)((prdt[i].dbc & 0x3FFFFFu) + 1u);
            const size_t chunk = dbc < rem ? dbc : rem;
            void *buf = test_phys_to_virt((phys_addr_t)dba);
            if (!buf || disk_off + chunk > sizeof(g_ahci.disk))
                break;
            if (is_write)
                memcpy(g_ahci.disk + disk_off, buf, chunk);
            else
                memcpy(buf, g_ahci.disk + disk_off, chunk);
            disk_off += chunk;
            rem -= chunk;
            done += (uint32_t)chunk;
        }
        hdr->prdbc = done;
        if (is_write)
            g_ahci.write_cmds++;
        else
            g_ahci.read_cmds++;
    }
    else if (cmd == ATA_CMD_FLUSH_CACHE_EX || cmd == ATA_CMD_FLUSH_CACHE)
    {
        g_ahci.flush_cmds++;
    }

    wr32_le(g_ahci.regs, p2 + AHCI_PX_TFD, 0x50u);
    wr32_le(g_ahci.regs, p2 + AHCI_PX_CI, 0u);
    sim_ahci_raise_irq(p2, AHCI_PXIS_DHRS);
}

static void sim_ahci_on_write32(size_t off, uint32_t val)
{
    if (off == AHCI_REG_BOHC)
    {
        if (val & AHCI_BOHC_OOS)
        {
            /* BIOS releases ownership cleanly */
            wr32_le(g_ahci.regs, AHCI_REG_BOHC, AHCI_BOHC_OOS);
            g_ahci.bohc_handoffs++;
        }
    }
    else if (off == AHCI_REG_GHC)
    {
        if (val & AHCI_GHC_HR)
            wr32_le(g_ahci.regs, AHCI_REG_GHC, val & ~AHCI_GHC_HR);
    }
    else if (off >= AHCI_PORT_BASE(0))
    {
        const uint32_t pbase = (uint32_t)(off & ~0x7Fu);
        const uint32_t reg = (uint32_t)(off & 0x7Fu);
        if (reg == AHCI_PX_CMD)
        {
            uint32_t cur = val;
            if (cur & AHCI_PXCMD_FRE)
                cur |= AHCI_PXCMD_FR;
            else
                cur &= ~AHCI_PXCMD_FR;

            if (cur & AHCI_PXCMD_ST)
                cur |= AHCI_PXCMD_CR;
            else if (!g_ahci.hang_port_stop)
                cur &= ~AHCI_PXCMD_CR;
            else
                cur |= AHCI_PXCMD_CR; /* Simulated hung command engine! */
            wr32_le(g_ahci.regs, pbase + AHCI_PX_CMD, cur);
        }
        else if (reg == AHCI_PX_IS || reg == AHCI_PX_SERR)
        {
            /* W1C clear */
            wr32_le(g_ahci.regs, off, 0u);
        }
        else if (reg == AHCI_PX_CI && pbase == AHCI_PORT_BASE(2) && (val & 1u))
        {
            if (g_ahci.defer_next_cmd)
            {
                g_ahci.defer_next_cmd = 0;
                g_ahci.pending_cmd = 1;
            }
            else
            {
                sim_ahci_exec_port2_slot0();
            }
        }
    }
}

/* Run a command the hardware deferred until the driver actually waited. */
static int sim_ahci_complete_on_wait(void)
{
    if (!g_ahci.pending_cmd)
        return 0;
    g_ahci.pending_cmd = 0;
    sim_ahci_exec_port2_slot0();
    return 1;
}

/* ------------------------------------------------------------------ */
/* Simulated Hardware 2: Intel e1000 / e1000e Gigabit Ethernet         */
/* ------------------------------------------------------------------ */

#define SIM_E1000_MMIO_BASE 0xFE200000ULL
#define SIM_E1000_MMIO_SIZE 0x8000u

typedef struct sim_e1000_hw
{
    uint64_t mmio_base;
    uint32_t mmio_size;
    uint8_t  regs[SIM_E1000_MMIO_SIZE];
    uint16_t eeprom[16];
    int      e1000e_eerd;

    uint32_t tdh;
    uint32_t rdh;
    uint32_t tx_packets;
    uint32_t rx_packets;
    uint32_t resets;
    uint32_t ims;
    uint32_t icr;
    uint32_t irq;
    uint32_t irqs_fired;

    int      loopback;
    int      hang_tx;
    int      hang_reset;
    int      defer_next_tx;
    int      pending_tx;
    uint32_t pending_tdt;
} sim_e1000_hw_t;

static sim_e1000_hw_t g_e1000;

static void sim_e1000_reset_hw(int e1000e_eerd, const uint8_t mac[6])
{
    memset(&g_e1000, 0, sizeof(g_e1000));
    g_e1000.mmio_base = SIM_E1000_MMIO_BASE;
    g_e1000.mmio_size = SIM_E1000_MMIO_SIZE;
    g_e1000.e1000e_eerd = e1000e_eerd;
    g_e1000.loopback = 1;

    g_e1000.eeprom[0] = (uint16_t)mac[0] | ((uint16_t)mac[1] << 8);
    g_e1000.eeprom[1] = (uint16_t)mac[2] | ((uint16_t)mac[3] << 8);
    g_e1000.eeprom[2] = (uint16_t)mac[4] | ((uint16_t)mac[5] << 8);

    /* Leave RAL0/RAH0 empty so driver exercises EEPROM EERD path! */
    wr32_le(g_e1000.regs, E1000_REG_STATUS,
            E1000_STATUS_LU | E1000_STATUS_FD | E1000_STATUS_SPEED_1000);
}

static void sim_e1000_raise_irq(uint32_t bits)
{
    g_e1000.icr |= bits;
    wr32_le(g_e1000.regs, E1000_REG_ICR, g_e1000.icr);
    if (g_e1000.irq != 0 && (g_e1000.ims & bits) != 0)
    {
        g_e1000.irqs_fired++;
        device_irq_dispatch(g_e1000.irq);
    }
}

static void sim_e1000_deliver_rx(const uint8_t *frame, uint16_t len)
{
    const uint32_t rctl = rd32_le(g_e1000.regs, E1000_REG_RCTL);
    if ((rctl & E1000_RCTL_EN) == 0)
        return;

    const uint64_t rdb_pa = (uint64_t)rd32_le(g_e1000.regs, E1000_REG_RDBAL) |
                            ((uint64_t)rd32_le(g_e1000.regs, E1000_REG_RDBAH) << 32);
    const uint32_t rdlen = rd32_le(g_e1000.regs, E1000_REG_RDLEN);
    const uint32_t rdt = rd32_le(g_e1000.regs, E1000_REG_RDT);
    const uint32_t ndesc = rdlen / (uint32_t)sizeof(e1000_rx_desc_t);
    if (ndesc == 0 || g_e1000.rdh == rdt)
        return;

    e1000_rx_desc_t *rxd = (e1000_rx_desc_t *)test_phys_to_virt((phys_addr_t)rdb_pa);
    if (!rxd)
        return;

    const uint32_t idx = g_e1000.rdh;
    void *dst = test_phys_to_virt((phys_addr_t)rxd[idx].addr);
    if (!dst || len > E1000_DESC_BUF_SIZE)
        return;

    memcpy(dst, frame, len);
    rxd[idx].length = len;
    rxd[idx].errors = 0;
    rxd[idx].status = E1000_RXD_STAT_DD | E1000_RXD_STAT_EOP;

    g_e1000.rdh = (idx + 1u) % ndesc;
    wr32_le(g_e1000.regs, E1000_REG_RDH, g_e1000.rdh);
    g_e1000.rx_packets++;
    sim_e1000_raise_irq(E1000_ICR_RXT0);
}

static void sim_e1000_process_tx(uint32_t val)
{
    const uint32_t tctl = rd32_le(g_e1000.regs, E1000_REG_TCTL);
    if ((tctl & E1000_TCTL_EN) == 0 || g_e1000.hang_tx)
        return;

    const uint64_t tdb_pa = (uint64_t)rd32_le(g_e1000.regs, E1000_REG_TDBAL) |
                            ((uint64_t)rd32_le(g_e1000.regs,
                                               E1000_REG_TDBAH) << 32);
    const uint32_t tdlen = rd32_le(g_e1000.regs, E1000_REG_TDLEN);
    const uint32_t ndesc = tdlen / (uint32_t)sizeof(e1000_tx_desc_t);
    e1000_tx_desc_t *txd =
        (e1000_tx_desc_t *)test_phys_to_virt((phys_addr_t)tdb_pa);
    if (!txd || ndesc == 0)
        return;

    while (g_e1000.tdh != (val % ndesc))
    {
        const uint32_t idx = g_e1000.tdh;
        const void *src = test_phys_to_virt((phys_addr_t)txd[idx].addr);
        if (src && g_e1000.loopback)
            sim_e1000_deliver_rx((const uint8_t *)src, txd[idx].length);
        txd[idx].status |= E1000_TXD_STAT_DD;
        g_e1000.tx_packets++;
        g_e1000.tdh = (idx + 1u) % ndesc;
    }
    wr32_le(g_e1000.regs, E1000_REG_TDH, g_e1000.tdh);
    sim_e1000_raise_irq(E1000_ICR_TXDW);
}

static void sim_e1000_on_write32(size_t off, uint32_t val)
{
    if (off == E1000_REG_CTRL)
    {
        if (val & E1000_CTRL_RST)
        {
            g_e1000.resets++;
            if (!g_e1000.hang_reset)
            {
                wr32_le(g_e1000.regs, E1000_REG_CTRL, val & ~E1000_CTRL_RST);
                wr32_le(g_e1000.regs, E1000_REG_RCTL, 0u);
                wr32_le(g_e1000.regs, E1000_REG_TCTL, 0u);
                g_e1000.tdh = 0;
                g_e1000.rdh = 0;
            }
        }
    }
    else if (off == E1000_REG_EERD)
    {
        if (val & E1000_EERD_START)
        {
            const uint32_t shift = g_e1000.e1000e_eerd ? E1000_EERD_ADDR_SHIFT_E1000E
                                                       : E1000_EERD_ADDR_SHIFT_8254X;
            const uint32_t done = g_e1000.e1000e_eerd ? E1000_EERD_DONE_E1000E
                                                      : E1000_EERD_DONE_8254X;
            const uint32_t addr = (val >> shift) & 0xFFu;
            const uint16_t word = addr < 16u ? g_e1000.eeprom[addr] : 0xFFFFu;
            wr32_le(g_e1000.regs, E1000_REG_EERD,
                    ((uint32_t)word << 16) | done);
        }
    }
    else if (off == E1000_REG_TDH)
    {
        g_e1000.tdh = val;
    }
    else if (off == E1000_REG_RDH)
    {
        g_e1000.rdh = val;
    }
    else if (off == E1000_REG_TDT)
    {
        if (g_e1000.defer_next_tx)
        {
            g_e1000.defer_next_tx = 0;
            g_e1000.pending_tx = 1;
            g_e1000.pending_tdt = val;
        }
        else
        {
            sim_e1000_process_tx(val);
        }
    }
    else if (off == E1000_REG_IMS)
    {
        g_e1000.ims |= val;
        wr32_le(g_e1000.regs, E1000_REG_IMS, g_e1000.ims);
    }
    else if (off == E1000_REG_IMC)
    {
        g_e1000.ims &= ~val;
        wr32_le(g_e1000.regs, E1000_REG_IMS, g_e1000.ims);
    }
}

/* Run a TX the hardware deferred until the driver actually waited. */
static int sim_e1000_complete_on_wait(void)
{
    if (!g_e1000.pending_tx)
        return 0;
    g_e1000.pending_tx = 0;
    sim_e1000_process_tx(g_e1000.pending_tdt);
    return 1;
}

static void sim_e1000_on_read32(size_t off, uint32_t *out)
{
    if (off == E1000_REG_ICR)
    {
        *out = g_e1000.icr;
        g_e1000.icr = 0u;
        wr32_le(g_e1000.regs, E1000_REG_ICR, 0u);
    }
}

/* ------------------------------------------------------------------ */
/* Simulated Hardware 3: Intel HD Audio (HDA 1.0a) + Codec             */
/* ------------------------------------------------------------------ */

#define SIM_HDA_MMIO_BASE 0xFE300000ULL
#define SIM_HDA_MMIO_SIZE 0x4000u
#define SIM_HDA_ISS       4u
#define SIM_HDA_OSD0      (0x80u + SIM_HDA_ISS * 0x20u) /* 0x100 */

typedef struct sim_hda_hw
{
    uint64_t mmio_base;
    uint32_t mmio_size;
    uint8_t  regs[SIM_HDA_MMIO_SIZE];

    uint16_t corb_rp;
    uint16_t rirb_wp;

    /* Captured codec configuration state */
    uint32_t verbs_processed;
    uint32_t replies_acked;
    uint32_t dac_fmt;
    uint32_t dac_stream_ch;
    uint32_t pin_ctl;
    uint32_t pin_eapd;
    uint32_t pin_conn_sel;
    uint32_t dac_amp_last;
    uint32_t pin_amp_last;

    uint32_t irq;
    uint32_t irqs_fired;
    int      defer_next_verb;
    int      pending_verb;
    uint16_t pending_wp;

    int      hang_reset;
} sim_hda_hw_t;

static sim_hda_hw_t g_hda;

static void sim_hda_reset_hw(void)
{
    memset(&g_hda, 0, sizeof(g_hda));
    g_hda.mmio_base = SIM_HDA_MMIO_BASE;
    g_hda.mmio_size = SIM_HDA_MMIO_SIZE;

    /* GCAP: OSS=4, ISS=4, BSS=0, NSDO=1, 64OK=1 */
    wr16_le(g_hda.regs, HDA_REG_GCAP,
            (uint16_t)((4u << 12) | (SIM_HDA_ISS << 8) | 1u));
    g_hda.regs[HDA_REG_VMIN] = 0;
    g_hda.regs[HDA_REG_VMAJ] = 1;
    /* CORBSIZE / RIRBSIZE capability: bit 6 (256 entries) supported */
    g_hda.regs[HDA_REG_CORBSIZE] = 0x42u;
    g_hda.regs[HDA_REG_RIRBSIZE] = 0x42u;
    g_hda.pin_conn_sel = 0xFFu;
}

static uint32_t sim_hda_handle_verb(uint32_t verb)
{
    const uint8_t nid = (uint8_t)((verb >> 20) & 0xFFu);
    const uint32_t payload = verb & 0xFFFFFu;
    g_hda.verbs_processed++;

    if ((payload & 0xFFF00u) == HDA_VERB_GET_PARAM)
    {
        const uint8_t param = (uint8_t)(payload & 0xFFu);
        if (nid == 0 && param == HDA_PARAM_NODE_COUNT)
            return (1u << 16) | 1u; /* 1 function group at NID 1 */
        if (nid == 1 && param == HDA_PARAM_FN_GROUP_TYPE)
            return 0x01u; /* Audio Function Group */
        if (nid == 1 && param == HDA_PARAM_NODE_COUNT)
            return (2u << 16) | 3u; /* Widgets NID 2, 3, 4 */

        if (nid == 2) /* Audio Output DAC */
        {
            if (param == HDA_PARAM_AUDIO_WIDGET_CAP)
                return (HDA_WIDGET_AUD_OUT << 20);
            if (param == HDA_PARAM_OUT_AMP_CAP)
                return (1u << 31) | (0x3Fu << 8); /* 63 gain steps, mute cap */
        }
        if (nid == 3) /* Unconnected Pin (should lose to Speaker NID 4) */
        {
            if (param == HDA_PARAM_AUDIO_WIDGET_CAP)
                return (HDA_WIDGET_PIN_COMPLEX << 20);
            if (param == HDA_PARAM_PIN_CAP)
                return HDA_PIN_CAP_OUT;
        }
        if (nid == 4) /* Built-in Laptop Speaker Pin (EAPD + HP + conn->DAC 2) */
        {
            if (param == HDA_PARAM_AUDIO_WIDGET_CAP)
                return (HDA_WIDGET_PIN_COMPLEX << 20);
            if (param == HDA_PARAM_PIN_CAP)
                return HDA_PIN_CAP_OUT | HDA_PIN_CAP_HP | HDA_PIN_CAP_EAPD;
            if (param == HDA_PARAM_CONN_LIST_LEN)
                return 2u; /* 2 short entries: [0]=9, [1]=2 (our DAC!) */
            if (param == HDA_PARAM_OUT_AMP_CAP)
                return (1u << 31) | (0x7Fu << 8);
        }
        return 0u;
    }

    if (payload == HDA_VERB_GET_CONFIG_DEFAULT)
    {
        if (nid == 3)
            return (1u << 30); /* No physical connection */
        if (nid == 4)
            return (2u << 30) | (1u << 20); /* Fixed built-in Speaker */
        return 0u;
    }

    if ((payload & 0xFFF00u) == HDA_VERB_GET_CONN_LIST_ENTRY && nid == 4)
        return 0x00000209u; /* entry[0]=9, entry[1]=2 (DAC NID 2) */

    if ((payload & 0xF0000u) == HDA_VERB_SET_STREAM_FMT && nid == 2)
        g_hda.dac_fmt = payload & 0xFFFFu;
    else if ((payload & 0xFFF00u) == HDA_VERB_SET_CONV_CHAN_STRM && nid == 2)
        g_hda.dac_stream_ch = payload & 0xFFu;
    else if ((payload & 0xFFF00u) == HDA_VERB_SET_CONN_SELECT && nid == 4)
        g_hda.pin_conn_sel = payload & 0xFFu;
    else if ((payload & 0xFFF00u) == HDA_VERB_SET_PIN_WIDGET_CTL && nid == 4)
        g_hda.pin_ctl = payload & 0xFFu;
    else if ((payload & 0xFFF00u) == HDA_VERB_SET_EAPD_BTL && nid == 4)
        g_hda.pin_eapd = payload & 0xFFu;
    else if ((payload & 0xF0000u) == HDA_VERB_SET_AMP_GAIN)
    {
        if (nid == 2)
            g_hda.dac_amp_last = payload & 0xFFFFu;
        else if (nid == 4)
            g_hda.pin_amp_last = payload & 0xFFFFu;
    }

    return 0u;
}

static void sim_hda_raise_irq(void)
{
    const uint32_t ctl = rd32_le(g_hda.regs, HDA_REG_INTCTL);
    if ((ctl & (HDA_INTCTL_GIE | HDA_INTCTL_CIE)) !=
        (HDA_INTCTL_GIE | HDA_INTCTL_CIE))
        return;

    const uint32_t sts = rd32_le(g_hda.regs, HDA_REG_INTSTS) | HDA_INTSTS_CIS;
    wr32_le(g_hda.regs, HDA_REG_INTSTS, sts);
    if (g_hda.irq != 0)
    {
        g_hda.irqs_fired++;
        device_irq_dispatch(g_hda.irq);
    }
}

static void sim_hda_process_corb(uint16_t target_wp)
{
    /* A one-entry threshold stalls the next verb until the prior
     * response has been acknowledged. */
    if (g_hda.replies_acked != g_hda.verbs_processed)
        return;
    if ((g_hda.regs[HDA_REG_CORBCTL] & HDA_CORBCTL_RUN) == 0 ||
        (g_hda.regs[HDA_REG_RIRBCTL] & HDA_RIRBCTL_DMAEN) == 0)
        return;

    const uint64_t corb_pa = (uint64_t)rd32_le(g_hda.regs, HDA_REG_CORBLBASE) |
                             ((uint64_t)rd32_le(g_hda.regs,
                                                HDA_REG_CORBUBASE) << 32);
    const uint64_t rirb_pa = (uint64_t)rd32_le(g_hda.regs, HDA_REG_RIRBLBASE) |
                             ((uint64_t)rd32_le(g_hda.regs,
                                                HDA_REG_RIRBUBASE) << 32);
    const uint32_t *corb =
        (const uint32_t *)test_phys_to_virt((phys_addr_t)corb_pa);
    hda_rirb_entry_t *rirb =
        (hda_rirb_entry_t *)test_phys_to_virt((phys_addr_t)rirb_pa);
    if (!corb || !rirb)
        return;

    while (g_hda.corb_rp != target_wp)
    {
        g_hda.corb_rp = (uint16_t)((g_hda.corb_rp + 1u) & 0xFFu);
        const uint32_t verb = corb[g_hda.corb_rp];
        const uint32_t resp = sim_hda_handle_verb(verb);
        const uint8_t codec = (uint8_t)((verb >> 28) & 0xFu);

        g_hda.rirb_wp = (uint16_t)((g_hda.rirb_wp + 1u) & 0xFFu);
        rirb[g_hda.rirb_wp].resp = resp;
        rirb[g_hda.rirb_wp].resp_ex = codec;
    }
    wr16_le(g_hda.regs, HDA_REG_CORBRP, g_hda.corb_rp);
    wr16_le(g_hda.regs, HDA_REG_RIRBWP, g_hda.rirb_wp);
    sim_hda_raise_irq();
}

static void sim_hda_on_write(size_t off, uint32_t val, int width)
{
    (void)width;
    if (off == HDA_REG_GCTL)
    {
        if ((val & HDA_GCTL_CRST) == 0)
        {
            if (g_hda.hang_reset)
            {
                wr32_le(g_hda.regs, HDA_REG_GCTL, val | HDA_GCTL_CRST);
            }
            else
            {
                wr32_le(g_hda.regs, HDA_REG_GCTL, 0u);
                wr16_le(g_hda.regs, HDA_REG_STATESTS, 0u);
            }
        }
        else
        {
            wr32_le(g_hda.regs, HDA_REG_GCTL, val | HDA_GCTL_CRST);
            /* Codec 0 responds after controller exits reset */
            wr16_le(g_hda.regs, HDA_REG_STATESTS, 1u << 0);
        }
    }
    else if (off == HDA_REG_CORBSIZE)
    {
        /* Preserve capability bits [7:4] */
        g_hda.regs[HDA_REG_CORBSIZE] = (uint8_t)(0x40u | (val & 0x03u));
    }
    else if (off == HDA_REG_RIRBSIZE)
    {
        g_hda.regs[HDA_REG_RIRBSIZE] = (uint8_t)(0x40u | (val & 0x03u));
    }
    else if (off == HDA_REG_CORBRP)
    {
        if (val & HDA_CORBRP_RST)
        {
            g_hda.corb_rp = 0;
            wr16_le(g_hda.regs, HDA_REG_CORBRP, HDA_CORBRP_RST);
        }
        else
        {
            wr16_le(g_hda.regs, HDA_REG_CORBRP, 0u);
        }
    }
    else if (off == HDA_REG_RIRBWP)
    {
        if (val & HDA_RIRBWP_RST)
        {
            g_hda.rirb_wp = 0;
            wr16_le(g_hda.regs, HDA_REG_RIRBWP, 0u);
        }
    }
    else if (off == HDA_REG_RIRBSTS && (val & HDA_RIRBSTS_RINTFL))
    {
        g_hda.regs[off] = 0;
        g_hda.replies_acked = g_hda.verbs_processed;
    }
    else if (off == HDA_REG_INTSTS)
    {
        /* RW1C: the raw accessor already stored @val, clear written bits. */
        const uint32_t sts = rd32_le(g_hda.regs, HDA_REG_INTSTS);
        wr32_le(g_hda.regs, HDA_REG_INTSTS, sts & ~val);
    }
    else if (off == HDA_REG_CORBWP)
    {
        if (g_hda.defer_next_verb)
        {
            g_hda.defer_next_verb = 0;
            g_hda.pending_verb = 1;
            g_hda.pending_wp = (uint16_t)(val & 0xFFu);
        }
        else
        {
            sim_hda_process_corb((uint16_t)(val & 0xFFu));
        }
    }
    else if (off == SIM_HDA_OSD0 + HDA_SD_STS)
    {
        g_hda.regs[off] = 0u;
    }
}

/* Run the CORB verb the hardware deferred until the driver actually waited. */
static int sim_hda_complete_on_wait(void)
{
    if (!g_hda.pending_verb)
        return 0;
    g_hda.pending_verb = 0;
    sim_hda_process_corb(g_hda.pending_wp);
    return 1;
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

/* Optional one-shot hardware completion run from inside an IRQ wait.
 * The hook stays armed until it reports that it actually completed work. */
static int (*g_irq_wait_hook)(void) = NULL;

/* Live host-side resources held by the driver across a fault-injected run.
 * MMIO/SHM entries are added only when the real map succeeds and removed only
 * when the real unmap succeeds, so a failure path that forgets a teardown call
 * leaves a non-zero count behind. */
static struct
{
    int mmio_live;
    int shm_live;
} g_fi_live;

int sdk_device_info(int dev_fd, mupix_device_info_t *out)
{
    return xlat(device_get_info(dev_fd, out));
}
int sdk_mmio_map(int dev_fd, void *vaddr)
{
    if (fi_hit("sdk.mmio_map"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    const int rc = xlat(device_mmio_map(dev_fd, (uintptr_t)vaddr));
    if (rc == 0)
        g_fi_live.mmio_live++;
    return rc;
}
int sdk_device_mmio_unmap(int dev_fd, void *vaddr)
{
    /*
     * Teardown injection reports the error AFTER the real unmap: a one-shot
     * unmap failure that still drops the SDK's bookkeeping cannot be recovered
     * by any caller, so injecting before the effect would only manufacture a
     * leak.  The live counter must keep describing real mappings.
     */
    const int inject = fi_hit("sdk.mmio_unmap");
    const int rc = xlat(device_mmio_unmap(dev_fd, (uintptr_t)vaddr));
    if (rc == 0)
        g_fi_live.mmio_live--;
    if (inject)
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    return rc;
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
    if (fi_hit("sdk.dma_alloc"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    return xlat(device_dma_alloc(dev_fd, size, flags));
}
int sdk_device_dma_quiesce(int dev_fd)
{
    if (fi_hit("sdk.dma_quiesce"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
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
    if (fi_hit("sdk.shm_map"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    const int rc = xlat(shm_map(fd, (uintptr_t)vaddr, flags));
    if (rc == 0)
        g_fi_live.shm_live++;
    return rc;
}
int sdk_shm_unmap(void *vaddr)
{
    /* Same teardown rule as sdk_device_mmio_unmap():
     * report the error after the effect. */
    const int inject = fi_hit("sdk.shm_unmap");
    const int rc = xlat(shm_unmap((uintptr_t)vaddr));
    if (rc == 0)
        g_fi_live.shm_live--;
    if (inject)
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    return rc;
}
int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    if (fi_hit("sdk.irq_wait"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    if (g_irq_wait_hook && g_irq_wait_hook())
        g_irq_wait_hook = NULL;
    return xlat(device_irq_wait(dev_fd, timeout_ms, count_out));
}
int sdk_device_irq_ack(int dev_fd)
{
    if (fi_hit("sdk.irq_ack"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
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
                                            int *kind_out)
{
    *copy = *ctx;
    int kind = 0;
    if (copy->mmio_mapped)
    {
        if (ctx->info.mmio_base == SIM_AHCI_MMIO_BASE)
        {
            copy->mmio_virt = g_ahci.regs;
            kind = 1;
        }
        else if (ctx->info.mmio_base == SIM_E1000_MMIO_BASE)
        {
            copy->mmio_virt = g_e1000.regs;
            kind = 2;
        }
        else if (ctx->info.mmio_base == SIM_HDA_MMIO_BASE)
        {
            copy->mmio_virt = g_hda.regs;
            kind = 3;
        }
    }
    if (kind_out)
        *kind_out = kind;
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
    if (fi_hit("sdk.mmio_read32"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    mupix_drv_ctx_t tmp;
    int kind = 0;
    const int rc = sdk_real_mmio_read32(prep_mmio_ctx(ctx, &tmp, &kind),
                                        offset, out);
    if (rc == 0 && kind == 2)
        sim_e1000_on_read32(offset, out);
    return rc;
}
int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val)
{
    mupix_drv_ctx_t tmp;
    int kind = 0;
    const int rc = sdk_real_mmio_write8(prep_mmio_ctx(ctx, &tmp, &kind), offset, val);
    if (rc == 0 && kind == 3)
        sim_hda_on_write(offset, val, 1);
    return rc;
}
int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val)
{
    mupix_drv_ctx_t tmp;
    int kind = 0;
    const int rc = sdk_real_mmio_write16(prep_mmio_ctx(ctx, &tmp, &kind), offset, val);
    if (rc == 0 && kind == 3)
        sim_hda_on_write(offset, val, 2);
    return rc;
}
int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val)
{
    if (fi_hit("sdk.mmio_write32"))
    {
        HOST_ERRNO = EIO;
        return -1;
    }
    mupix_drv_ctx_t tmp;
    int kind = 0;
    const int rc = sdk_real_mmio_write32(prep_mmio_ctx(ctx, &tmp, &kind), offset, val);
    if (rc == 0)
    {
        if (kind == 1)
            sim_ahci_on_write32(offset, val);
        else if (kind == 2)
            sim_e1000_on_write32(offset, val);
        else if (kind == 3)
            sim_hda_on_write(offset, val, 4);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Helper: register and claim a PCI device in real kernel/device.c     */
/* ------------------------------------------------------------------ */

static int reg_and_claim_pci(const char *name, uint8_t bus, uint32_t kind,
                             uint16_t vid, uint16_t did, uint32_t class_code,
                             uint64_t mmio_base, uint32_t mmio_size,
                             uint32_t irq,
                             mupix_drv_ctx_t *sdk_out,
                             uint32_t *id_out, uint32_t *gen_out)
{
    device_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.name = name;
    desc.kind = kind;
    desc.bus_type = DEVICE_BUS_PCI;
    desc.vendor_id = vid;
    desc.device_id = did;
    desc.class_code = class_code;
    desc.bus_addr = device_pci_addr(0, bus, 0, 0);
    desc.mmio_base = (phys_addr_t)mmio_base;
    desc.mmio_size = mmio_size;
    desc.irq = irq;

    uint32_t id = 0, gen = 0;
    int rc = device_register_ex(&desc, &id, &gen);
    if (rc < 0)
        return rc;
    if (id_out)
        *id_out = id;
    if (gen_out)
        *gen_out = gen;

    uint32_t owner_gen = 0;
    int claim_fd = device_claim(id, gen,
                                OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                                &owner_gen);
    if (claim_fd < 0)
        return claim_fd;

    if (mupix_drv_init_from_fd(sdk_out, claim_fd, id, gen, owner_gen) < 0)
        return -EIO;
    return 0;
}

static char *read_text_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0)
    {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)sz + 1u);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    if (len_out)
        *len_out = got;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Test 1: Merged drivers.conf Upgrade & PCI Matching for 0.8-D        */
/* ------------------------------------------------------------------ */

static void test_manifest_upgrade_and_match(void)
{
    TEST_BEGIN("0.8-D manifest upgrade & PCI matching (AHCI, e1000, HDA)");

    static const char *const paths[] = {
        "profiles/drivers.conf",
        "drivers/ahci/manifest.conf",
        "drivers/e1000/manifest.conf",
        "drivers/hda/manifest.conf"
    };

    drvmgr_t mgr;
    drvmgr_init(&mgr, MUPIX_DRV_SDK_VERSION, NULL, NULL);

    for (size_t i = 0; i < 4; i++)
    {
        size_t len = 0;
        char *txt = read_text_file(paths[i], &len);
        TEST_ASSERT(txt != NULL, "read real manifest file from repo");
        if (txt)
        {
            int added = drvmgr_parse_manifests(&mgr, txt, len);
            TEST_ASSERT(added > 0, "drvmgr parsed manifest block(s)");
            free(txt);
        }
    }

    mupix_device_info_t info;
    drv_match_result_t res;

    /* 1. AHCI SATA controller (01:06:01) */
    memset(&info, 0, sizeof(info));
    info.bus_type = DEVICE_BUS_PCI;
    info.kind = DEVICE_KIND_BLOCK;
    info.vendor_id = 0x8086u;
    info.device_id = 0x2922u;
    info.class_code = 0x010601u;
    info.mmio_size = 0x2000u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.error, DRV_ERR_NONE, "AHCI match unambiguous");
    TEST_ASSERT(res.manifest_idx >= 0, "AHCI matched a driver");
    if (res.manifest_idx >= 0)
        TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].exec_path, "/drv_ahci") == 0,
                    "AHCI matched /drv_ahci");

    /* 2. Intel 82540EM e1000 (8086:100E, 02:00:00) */
    memset(&info, 0, sizeof(info));
    info.bus_type = DEVICE_BUS_PCI;
    info.kind = DEVICE_KIND_NET;
    info.vendor_id = 0x8086u;
    info.device_id = 0x100Eu;
    info.class_code = 0x020000u;
    info.mmio_size = 0x20000u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.error, DRV_ERR_NONE, "e1000 match unambiguous");
    TEST_ASSERT(res.manifest_idx >= 0, "e1000 matched a driver");
    if (res.manifest_idx >= 0)
        TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].exec_path, "/drv_e1000") == 0,
                    "Intel 82540EM matched /drv_e1000");

    /* 3. Non-Intel Ethernet (Realtek 10EC:8168) must NOT match e1000 */
    info.vendor_id = 0x10ECu;
    info.device_id = 0x8168u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.manifest_idx, -1, "non-Intel NIC does not bind to e1000");

    /* 4. Classic Intel HDA (04:03:00) */
    memset(&info, 0, sizeof(info));
    info.bus_type = DEVICE_BUS_PCI;
    info.kind = DEVICE_KIND_AUDIO;
    info.vendor_id = 0x8086u;
    info.device_id = 0x2668u;
    info.class_code = 0x040300u;
    info.mmio_size = 0x4000u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT_EQ(res.error, DRV_ERR_NONE, "HDA 04:03:00 unambiguous");
    TEST_ASSERT(res.manifest_idx >= 0, "HDA 04:03:00 matched");
    if (res.manifest_idx >= 0)
        TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].exec_path, "/drv_hda") == 0,
                    "HDA 04:03:00 matched /drv_hda");

    /* 5. Modern Intel laptop cAVS/HDA (04:03:80, e.g. ASUS VivoBook) */
    info.device_id = 0x51C8u;
    info.class_code = 0x040380u;
    drvmgr_select_driver(&mgr, &info, &res);
    TEST_ASSERT(res.manifest_idx >= 0, "HDA 04:03:80 matched");
    if (res.manifest_idx >= 0)
        TEST_ASSERT(strcmp(mgr.manifests[res.manifest_idx].exec_path, "/drv_hda") == 0,
                    "Laptop HDA 04:03:80 matched /drv_hda");
}

/* ------------------------------------------------------------------ */
/* Test 2: AHCI / SATA Full Lifecycle, 64 KiB DMA, Faults & Quarantine */
/* ------------------------------------------------------------------ */

static void test_ahci_driver(void)
{
    TEST_BEGIN("AHCI / SATA driver (BOHC, IDENTIFY, 64KiB R/W, Flush, Quarantine)");

    process_t *proc = make_proc(101, 0);
    sched_task_t *task = make_task(proc);
    g_current_task = task;

    sim_ahci_reset_hw(0);
    g_ahci.irq = 40u;

    mupix_drv_ctx_t sdk;
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-01.00.0", 1, DEVICE_KIND_BLOCK,
                                     0x8086u, 0x2922u, 0x010601u,
                                     SIM_AHCI_MMIO_BASE, SIM_AHCI_MMIO_SIZE,
                                     40u,
                                     &sdk, &id, &gen),
                   0, "register & claim AHCI PCI device");

    ahci_dev_t adev;
    TEST_ASSERT_EQ(ahci_init(&adev, &sdk), 0, "ahci_init succeeds");
    TEST_ASSERT_EQ(adev.use_irq, 1, "AHCI runs IRQ-assisted");
    TEST_ASSERT_EQ(g_ahci.bohc_handoffs, 1, "BIOS/OS handoff (BOHC) executed");
    TEST_ASSERT_EQ(adev.port, 2, "skipped ATAPI port 0 and bound SATA ATA port 2");
    TEST_ASSERT_EQ(adev.sector_count, SIM_AHCI_SECTORS, "IDENTIFY LBA48 sector count");
    TEST_ASSERT_EQ(adev.lba48, 1, "IDENTIFY LBA48 flag set");
    TEST_ASSERT(strcmp(adev.model, "MUPIX SATA SSD 0.8D") == 0,
                "IDENTIFY byte-swapped model decoded cleanly");

    /* 64 KiB (128-sector) write + readback exercising multi-PRD SG table */
    uint8_t wbuf[65536];
    uint8_t rbuf[65536];
    for (size_t i = 0; i < sizeof(wbuf); i++)
        wbuf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    memset(rbuf, 0, sizeof(rbuf));

    TEST_ASSERT_EQ(ahci_write(&adev, 16, 128, wbuf), 0, "AHCI 64 KiB DMA write");
    TEST_ASSERT(g_ahci.max_prds_seen >= 8, "AHCI split 64 KiB across multiple PRDs");
    TEST_ASSERT_EQ(ahci_flush(&adev), 0, "AHCI FLUSH CACHE EXT");
    TEST_ASSERT_EQ(g_ahci.flush_cmds, 1, "HBA observed FLUSH CACHE EXT");
    /* Hardware completes this command only from inside the IRQ wait. */
    g_ahci.defer_next_cmd = 1;
    g_irq_wait_hook = sim_ahci_complete_on_wait;
    TEST_ASSERT_EQ(ahci_read(&adev, 16, 128, rbuf), 0, "AHCI 64 KiB DMA read");
    TEST_ASSERT(adev.irq_events > 0,
                "AHCI wait consumed the deferred port IRQ");
    TEST_ASSERT(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0, "64 KiB data verified byte-for-byte");

    /* TFES error detection */
    g_ahci.inject_tfes = 1;
    TEST_ASSERT_EQ(ahci_read(&adev, 0, 1, rbuf), -EIO, "TFES returns -EIO");
    g_ahci.inject_tfes = 0;

    /* Clean shutdown + zero PMM leaks */
    ahci_shutdown(&adev);
    TEST_ASSERT_EQ(adev.dma_quiesced_ok, 1, "AHCI shutdown confirmed DMA quiesced");
    mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after clean AHCI shutdown");

    /* Rebind persistence check + timeout abort + failed port-stop quarantine */
    /* Rebind on a fresh IRQ-less registration to exercise the polling path. */
    TEST_ASSERT_EQ(device_unregister(id, gen), 0,
                   "unregister AHCI for IRQ-less rebind");
    id = 0;
    gen = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-01.00.0", 1, DEVICE_KIND_BLOCK,
                                     0x8086u, 0x2922u, 0x010601u,
                                     SIM_AHCI_MMIO_BASE, SIM_AHCI_MMIO_SIZE,
                                     0u,
                                     &sdk, &id, &gen),
                   0, "re-register AHCI without IRQ");
    TEST_ASSERT_EQ(ahci_init(&adev, &sdk), 0, "rebind ahci_init succeeds");
    TEST_ASSERT_EQ(adev.use_irq, 0, "AHCI without IRQ uses polling fallback");
    g_ahci.irq = 0u; /* hardware stops raising interrupts */

    memset(rbuf, 0, 512);
    TEST_ASSERT_EQ(ahci_read(&adev, 16, 1, rbuf), 0, "read persisted sector after rebind");
    TEST_ASSERT(memcmp(wbuf, rbuf, 512) == 0, "data persisted across AHCI rebind");

    /* Command timeout -> faults device; hung port stop -> DMA quarantine! */
    g_ahci.hang_cmd = 1;
    g_ahci.hang_port_stop = 1;
    TEST_ASSERT_EQ(ahci_read(&adev, 0, 1, rbuf), -ETIMEDOUT, "hung AHCI command returns -ETIMEDOUT");
    TEST_ASSERT_EQ(adev.faulted, 1, "timeout faults AHCI driver");

    ahci_shutdown(&adev);
    TEST_ASSERT_EQ(adev.dma_quiesced_ok, 0, "hung port-stop refuses to claim DMA quiesced");
    mupix_drv_shutdown(&sdk, adev.dma_quiesced_ok);
    TEST_ASSERT(pmm_live_count() > 0, "kernel quarantined AHCI DMA pages out of PMM");
    uint32_t owner2 = 0;
    TEST_ASSERT(device_claim(id, gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &owner2) < 0,
                "quarantined AHCI device rejects new claims");

    g_current_task = NULL;
    free(task);
    destroy_proc(proc);
    pmm_reset();
}

/* ------------------------------------------------------------------ */
/* e1000 deterministic fault-injection matrix                          */
/* ------------------------------------------------------------------ */

#define FI_MATRIX_MAX_RUNS 200u

static char g_fi_snap_name[FI_MAX_SITES][FI_NAME_MAX];
static unsigned g_fi_snap_hits[FI_MAX_SITES];
static unsigned g_fi_snap_count;

static void fi_live_check(const char *site, unsigned nth)
{
    if (g_fi_live.mmio_live != 0 || g_fi_live.shm_live != 0)
        printf("  [fi] leak after %s#%u: mmio_live=%d shm_live=%d\n",
               site, nth, g_fi_live.mmio_live, g_fi_live.shm_live);
    TEST_ASSERT(g_fi_live.mmio_live == 0,
                "injected run leaves no live MMIO mapping");
    TEST_ASSERT(g_fi_live.shm_live == 0,
                "injected run leaves no live SHM mapping");
}

/*
 * e1000_init()'s failure ladder frees every DMA buffer field of the
 * zero-initialized device, and a zeroed buffer has fd == 0.  Closing fd 0
 * would otherwise close the claim itself (the first free descriptor), so the
 * matrix keeps a disposable object in slot 0 for the duration of a run.
 */
static int fi_guard_fd0(handle_t *guard_out)
{
    process_t *p = current_proc();

    *guard_out = OBJECT_HANDLE_INVALID;
    if (!p)
        return -1;
    if (p->fd_map[0] != OBJECT_HANDLE_INVALID)
        return 0;
    const int fd = shm_create(4096u);
    if (fd != 0)
    {
        if (fd > 0)
            (void)sdk_close(fd);
        return -1;
    }
    *guard_out = p->fd_map[0];
    return 0;
}

static void fi_unguard_fd0(handle_t guard)
{
    process_t *p = current_proc();

    if (guard != OBJECT_HANDLE_INVALID && p && p->fd_map[0] == guard)
        (void)sdk_close(0);
}

/*
 * Run e1000 init/shutdown once per (site, nth-hit) pair.  Pass 1 records the
 * site/hit layout with injection disabled; pass 2 replays it with one
 * deterministic one-shot failure armed at a time and checks after every run
 * that MMIO/SHM mappings are gone and that PMM pages/quarantine agree with
 * the driver's own dma_quiesced_ok verdict.
 */
static void test_e1000_fault_matrix(void)
{
    TEST_BEGIN("e1000 fault-injection matrix (site/hit replay)");

    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };
    mupix_drv_ctx_t sdk;
    e1000_dev_t ndev;
    uint32_t id = 0, gen = 0;
    handle_t guard = OBJECT_HANDLE_INVALID;
    int runs = 0;
    int quarantines = 0;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    g_fi_live.mmio_live = 0;
    g_fi_live.shm_live = 0;

    /* ---- Pass 1: record every site reached by the init/shutdown path ---- */
    fi_reset();
    fi_record(1);
    sim_e1000_reset_hw(0, mac);
    g_e1000.irq = 41u;
    g_irq_wait_hook = NULL;

    const int pmm_pass1 = pmm_live_count();
    TEST_ASSERT_EQ(fi_guard_fd0(&guard), 0, "pass 1: fd0 guard");
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-fi.00.0", 7, DEVICE_KIND_NET,
                                     0x8086u, 0x100Eu, 0x020000u,
                                     SIM_E1000_MMIO_BASE, SIM_E1000_MMIO_SIZE,
                                     41u, &sdk, &id, &gen),
                   0, "pass 1: register & claim e1000");
    TEST_ASSERT_EQ(e1000_init(&ndev, &sdk), 0, "pass 1: e1000_init");
    e1000_shutdown(&ndev);
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    fi_unguard_fd0(guard);

    TEST_ASSERT_EQ(g_fi_live.mmio_live, 0, "pass 1: no live MMIO mapping");
    TEST_ASSERT_EQ(g_fi_live.shm_live, 0, "pass 1: no live SHM mapping");
    TEST_ASSERT_EQ(pmm_live_count(), pmm_pass1, "pass 1: no PMM pages leaked");
    TEST_ASSERT_EQ(device_unregister(id, gen), 0, "pass 1: unregister e1000");

    g_fi_snap_count = fi_site_count();
    if (g_fi_snap_count > FI_MAX_SITES)
        g_fi_snap_count = FI_MAX_SITES;
    printf("  [fi] pass 1 reached %u sites:\n", g_fi_snap_count);
    for (unsigned i = 0; i < g_fi_snap_count; i++)
    {
        snprintf(g_fi_snap_name[i], FI_NAME_MAX, "%s", fi_site_name(i));
        g_fi_snap_hits[i] = fi_site_hits(i);
        printf("  [fi]   %-20s hits=%u\n",
               g_fi_snap_name[i], g_fi_snap_hits[i]);
    }

    /* ---- Pass 2: one-shot injection at every hit (bounded by the cap) ---- */
    const int failures_before = tests_failed;
    for (unsigned s = 0;
         s < g_fi_snap_count && runs < (int)FI_MATRIX_MAX_RUNS; s++)
    {
        const unsigned hits = g_fi_snap_hits[s];
        for (unsigned nth = 1;
             nth <= hits && runs < (int)FI_MATRIX_MAX_RUNS; nth++)
        {
            const char *site = g_fi_snap_name[s];
            const int run_failures = tests_failed;

            sim_e1000_reset_hw(0, mac);
            g_e1000.irq = 41u;
            g_irq_wait_hook = NULL;

            fi_reset();
            fi_record(0);
            fi_arm(site, nth);

            const int pmm_before = pmm_live_count();
            if (fi_guard_fd0(&guard) != 0)
            {
                printf("  [fi] cannot install fd0 guard for %s#%u\n",
                       site, nth);
                fi_disarm();
                TEST_ASSERT(0, "fd0 guard for injected run");
                break;
            }

            const int reg_rc =
                reg_and_claim_pci("pci-fi.00.0", 7, DEVICE_KIND_NET,
                                  0x8086u, 0x100Eu, 0x020000u,
                                  SIM_E1000_MMIO_BASE, SIM_E1000_MMIO_SIZE,
                                  41u, &sdk, &id, &gen);
            TEST_ASSERT_EQ(reg_rc, 0, "injected run: register & claim e1000");
            if (reg_rc == 0)
            {
                const int init_rc = e1000_init(&ndev, &sdk);
                if (init_rc == 0)
                    e1000_shutdown(&ndev);
                mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
            }

            fi_disarm();
            fi_unguard_fd0(guard);
            runs++;

            fi_live_check(site, nth);

            if (reg_rc == 0)
            {
                uint32_t owner_gen = 0;
                const int claim_fd = device_claim(id, gen, OBJECT_ACCESS_READ,
                                                  &owner_gen);
                const int quarantined = claim_fd < 0;
                if (quarantined)
                    quarantines++;
                if (claim_fd >= 0)
                {
                    (void)device_release(claim_fd);
                    (void)sdk_close(claim_fd);
                }

                if (ndev.dma_quiesced_ok == 1)
                    TEST_ASSERT(!quarantined,
                                "quiesced run must not quarantine device");

                const int pmm_after = pmm_live_count();
                if (quarantined)
                    TEST_ASSERT(pmm_after > pmm_before,
                                "quarantined run keeps DMA pages out of PMM");
                else
                    TEST_ASSERT_EQ(pmm_after, pmm_before,
                                   "clean run returns every PMM page");

                TEST_ASSERT_EQ(device_unregister(id, gen), 0,
                               "injected run: unregister e1000");
            }
            else
            {
                printf("  [fi] replay stopped at %s hit #%u: register failed\n",
                       site, nth);
                break;
            }
            if (tests_failed > run_failures)
                printf("  [fi] failures attributable to %s hit #%u\n", site, nth);
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    const long ms = (t1.tv_sec - t0.tv_sec) * 1000L +
                    (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    printf("  [fi] %d runs over %u sites, %d quarantined, %ld ms,"
           " %d new failure(s)\n",
           runs, g_fi_snap_count, quarantines, ms,
           tests_failed - failures_before);
    TEST_ASSERT(runs > 0, "fault matrix executed at least one injection");
}

/* ------------------------------------------------------------------ */
/* Test 3: Intel e1000 / e1000e Ethernet (8254x + e1000e, Ring Wrap)   */
/* ------------------------------------------------------------------ */

static void test_e1000_driver(void)
{
    TEST_BEGIN("Intel e1000 & e1000e driver (EEPROM MAC, 40-frame ring wrap, Quarantine)");

    process_t *proc = make_proc(102, 0);
    sched_task_t *task = make_task(proc);
    g_current_task = task;

    /* Part A: Classic 82540EM (0x100E) with 8254x EERD shift */
    const uint8_t mac_a[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    sim_e1000_reset_hw(0, mac_a);
    g_e1000.irq = 41u;

    mupix_drv_ctx_t sdk;
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-02.00.0", 2, DEVICE_KIND_NET,
                                     0x8086u, 0x100Eu, 0x020000u,
                                     SIM_E1000_MMIO_BASE, SIM_E1000_MMIO_SIZE,
                                     41u,
                                     &sdk, &id, &gen),
                   0, "register & claim e1000 82540EM");

    e1000_dev_t ndev;
    TEST_ASSERT_EQ(e1000_init(&ndev, &sdk), 0, "e1000_init (82540EM) succeeds");
    TEST_ASSERT_EQ(ndev.use_irq, 1, "e1000 runs IRQ-assisted");
    TEST_ASSERT(memcmp(ndev.mac, mac_a, 6) == 0, "MAC read cleanly from 8254x EEPROM");
    const uint32_t flags = e1000_query_flags(&ndev);
    TEST_ASSERT((flags & NET_V2_FLAG_LINK_UP) != 0, "Link UP reported");
    TEST_ASSERT((flags & NET_V2_FLAG_1000MBPS) != 0, "1000 Mbps speed reported");

    /* Empty RX returns -EAGAIN */
    uint8_t rx[1600];
    size_t rx_len = 0;
    TEST_ASSERT_EQ(e1000_recv_frame(&ndev, rx, sizeof(rx), &rx_len), -EAGAIN,
                   "empty RX ring returns -EAGAIN");

    /* Reject undersized and oversized frames */
    uint8_t big[1600];
    memset(big, 0xAA, sizeof(big));
    TEST_ASSERT_EQ(e1000_send_frame(&ndev, big, 10), -ERANGE, "reject <14B frame");
    TEST_ASSERT_EQ(e1000_send_frame(&ndev, big, 1519), -ERANGE, "reject >1518B frame");

    /* Send & receive 40 Ethernet frames to wrap BOTH 16-entry TX and 32-entry RX rings! */
    int ring_ok = 1;
    for (uint32_t seq = 0; seq < 40u; seq++)
    {
        uint8_t tx[128];
        const size_t flen = 64u + (seq % 48u);
        memset(tx, 0, sizeof(tx));
        memcpy(tx, mac_a, 6);
        memcpy(tx + 6, mac_a, 6);
        tx[12] = 0x08;
        tx[13] = 0x00;
        for (size_t k = 14; k < flen; k++)
            tx[k] = (uint8_t)((seq * 19u + k) & 0xFFu);

        if (e1000_send_frame(&ndev, tx, flen) != 0)
        {
            ring_ok = 0;
            break;
        }
        rx_len = 0;
        if (e1000_recv_frame(&ndev, rx, sizeof(rx), &rx_len) != 0 ||
            rx_len != flen || memcmp(tx, rx, flen) != 0)
        {
            ring_ok = 0;
            break;
        }
    }
    TEST_ASSERT(ring_ok, "40 loopback Ethernet frames verified across TX+RX ring wraps");
    TEST_ASSERT_EQ(g_e1000.tx_packets, 40, "NIC transmitted 40 frames");
    TEST_ASSERT_EQ(g_e1000.rx_packets, 40, "NIC received 40 frames");

    /* Deferred TX completion: hardware finishes only in the IRQ wait. */
    uint8_t tx_defer[64];
    memset(tx_defer, 0x5A, sizeof(tx_defer));
    g_e1000.defer_next_tx = 1;
    g_irq_wait_hook = sim_e1000_complete_on_wait;
    TEST_ASSERT_EQ(e1000_send_frame(&ndev, tx_defer, sizeof(tx_defer)), 0,
                   "e1000 TX completes from the IRQ wait");
    TEST_ASSERT(ndev.irq_events > 0, "e1000 wait consumed the deferred TX IRQ");

    TEST_ASSERT_EQ(e1000_set_promisc(&ndev, 1), 0, "enable promiscuous mode");
    TEST_ASSERT((e1000_query_flags(&ndev) & NET_V2_FLAG_PROMISC) != 0,
                "promiscuous flag active");

    e1000_shutdown(&ndev);
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 1, "clean e1000 shutdown confirmed quiesced");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after clean e1000 shutdown");

    /* Part B: Intel 82574L e1000e (0x10D3) EERD shift + TX timeout + failed reset quarantine */
    const uint8_t mac_b[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    sim_e1000_reset_hw(1, mac_b);
    g_e1000.irq = 0u;

    uint32_t id2 = 0, gen2 = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-03.00.0", 3, DEVICE_KIND_NET,
                                     0x8086u, 0x10D3u, 0x020000u,
                                     SIM_E1000_MMIO_BASE, SIM_E1000_MMIO_SIZE,
                                     0u,
                                     &sdk, &id2, &gen2),
                   0, "register & claim e1000e 82574L");
    TEST_ASSERT_EQ(e1000_init(&ndev, &sdk), 0, "e1000_init (82574L e1000e) succeeds");
    TEST_ASSERT_EQ(ndev.use_irq, 0, "IRQ-less e1000e uses polling fallback");
    TEST_ASSERT(memcmp(ndev.mac, mac_b, 6) == 0, "MAC read cleanly from e1000e EEPROM");

    g_e1000.hang_tx = 1;
    g_e1000.hang_reset = 1;
    TEST_ASSERT_EQ(e1000_send_frame(&ndev, big, 64), -ETIMEDOUT,
                   "hung TX returns -ETIMEDOUT");
    TEST_ASSERT_EQ(ndev.faulted, 1, "TX timeout faults e1000 driver");
    TEST_ASSERT_EQ(e1000_send_frame(&ndev, big, 64), -EIO,
                   "faulted e1000 refuses to reuse in-flight TX descriptor");

    e1000_shutdown(&ndev);
    TEST_ASSERT_EQ(ndev.dma_quiesced_ok, 0, "hung CTRL.RST blocks DMA quiesce");
    mupix_drv_shutdown(&sdk, ndev.dma_quiesced_ok);
    TEST_ASSERT(pmm_live_count() > 0, "kernel quarantined e1000e DMA pages out of PMM");
    uint32_t dummy_og = 0;
    TEST_ASSERT(device_claim(id2, gen2, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &dummy_og) < 0,
                "quarantined e1000e rejects new claims");

    /* Deterministic one-shot fault matrix over the whole init/shutdown path. */
    test_e1000_fault_matrix();

    g_current_task = NULL;
    free(task);
    destroy_proc(proc);
    pmm_reset();
}

/* ------------------------------------------------------------------ */
/* Test 4: Intel HD Audio (HDA 1.0a) Codec Walk, PCM BDL & Quarantine  */
/* ------------------------------------------------------------------ */

static void test_hda_driver(void)
{
    TEST_BEGIN("Intel HDA 1.0a audio driver (CORB/RIRB, Codec Walk, BDL PCM, Quarantine)");

    process_t *proc = make_proc(103, 0);
    sched_task_t *task = make_task(proc);
    g_current_task = task;

    sim_hda_reset_hw();
    g_hda.irq = 42u;

    mupix_drv_ctx_t sdk;
    uint32_t id = 0, gen = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-04.1f.3", 4, DEVICE_KIND_AUDIO,
                                     0x8086u, 0x51C8u, 0x040380u,
                                     SIM_HDA_MMIO_BASE, SIM_HDA_MMIO_SIZE,
                                     42u,
                                     &sdk, &id, &gen),
                   0, "register & claim Intel HDA PCI device");

    hda_dev_t hdev;
    TEST_ASSERT_EQ(hda_init(&hdev, &sdk), 0, "hda_init succeeds");
    TEST_ASSERT_EQ(hdev.use_irq, 1, "HDA runs IRQ-assisted");
    TEST_ASSERT_EQ(hdev.osd_base, SIM_HDA_OSD0, "computed OSD0 = 0x80 + ISS*0x20");
    TEST_ASSERT_EQ(g_hda.replies_acked, g_hda.verbs_processed, "all codec responses acknowledged");
    TEST_ASSERT_EQ(hdev.codec_addr, 0, "probed codec 0 via STATESTS");
    TEST_ASSERT_EQ(hdev.afg_nid, 1, "discovered Audio Function Group NID 1");
    TEST_ASSERT_EQ(hdev.dac_nid, 2, "discovered DAC NID 2");
    TEST_ASSERT_EQ(hdev.pin_nid, 4, "selected connected Speaker Pin NID 4 over NID 3");
    TEST_ASSERT_EQ(g_hda.dac_fmt, HDA_FMT_48K_16B_2CH, "DAC set to 48kHz 16-bit stereo");
    TEST_ASSERT_EQ(g_hda.dac_stream_ch, (HDA_STREAM_TAG << 4), "DAC bound to stream tag 1");
    TEST_ASSERT_EQ(g_hda.pin_conn_sel, 1, "Pin mux routed to connection index 1 (DAC NID 2)");
    TEST_ASSERT_EQ(g_hda.pin_ctl, 0xC0u, "Pin OUT_EN + HP_EN enabled");
    TEST_ASSERT_EQ(g_hda.pin_eapd, 0x02u, "Pin EAPD speaker amp powered on");

    /* Volume control (mute -> 0, full -> 100); the mute verb completes only
     * from inside the IRQ wait. */
    g_hda.defer_next_verb = 1;
    g_irq_wait_hook = sim_hda_complete_on_wait;
    TEST_ASSERT_EQ(hda_set_volume(&hdev, 0), 0, "mute volume");
    TEST_ASSERT(hdev.irq_events > 0, "HDA wait consumed the deferred RIRB IRQ");
    TEST_ASSERT((g_hda.dac_amp_last & (1u << 7)) != 0, "DAC amp mute bit set");
    TEST_ASSERT_EQ(hda_set_volume(&hdev, 100), 0, "max volume");
    TEST_ASSERT((g_hda.dac_amp_last & (1u << 7)) == 0, "DAC amp unmuted");
    TEST_ASSERT_EQ(g_hda.dac_amp_last & 0x7Fu, 0x3Fu, "DAC amp scaled to 63 max steps");
    TEST_ASSERT_EQ(g_hda.pin_amp_last & 0x7Fu, 0x7Fu, "Pin amp scaled to 127 max steps");

    /* Write stereo PCM frames wrapping across the 16 KiB cyclic BDL buffer */
    int16_t pcm[1024]; /* 2048 bytes = 512 stereo frames */
    for (int i = 0; i < 1024; i++)
        pcm[i] = (int16_t)((i * 123) - 32000);

    /* Reject unaligned (non-4-byte) PCM write */
    TEST_ASSERT_EQ(hda_write_pcm(&hdev, pcm, 3), -EINVAL, "reject unaligned PCM byte count");

    for (int blk = 0; blk < 10; blk++)
        TEST_ASSERT_EQ(hda_write_pcm(&hdev, pcm, sizeof(pcm)), 0, "write 2 KiB PCM chunk");
    TEST_ASSERT_EQ(hdev.running, 1, "output stream running after PCM write");
    TEST_ASSERT((rd16_le(g_hda.regs, SIM_HDA_OSD0 + HDA_SD_CTL_LO) & HDA_SD_CTL_RUN) != 0,
                "HDA hardware SD_CTL.RUN bit active");

    /* Verify hardware BDL points at the exact PCM DMA frames containing our samples */
    const uint64_t bdl_pa = (uint64_t)rd32_le(g_hda.regs, SIM_HDA_OSD0 + HDA_SD_BDLPL) |
                            ((uint64_t)rd32_le(g_hda.regs, SIM_HDA_OSD0 + HDA_SD_BDLPU) << 32);
    const hda_bdl_entry_t *bdl = (const hda_bdl_entry_t *)test_phys_to_virt((phys_addr_t)bdl_pa);
    TEST_ASSERT(bdl != NULL, "BDL physical address resolves in 64-bit DMA memory");
    if (bdl)
    {
        const void *chunk0 = test_phys_to_virt((phys_addr_t)bdl[0].addr);
        TEST_ASSERT(chunk0 != NULL && memcmp(chunk0, pcm, sizeof(pcm)) == 0,
                    "BDL entry 0 DMA page contains exact wrapped PCM samples");
    }

    TEST_ASSERT_EQ(hda_stop_stream(&hdev), 0, "hda_stop_stream halts playback");
    TEST_ASSERT_EQ(hdev.running, 0, "running flag cleared");

    /* Clean shutdown + zero PMM leaks */
    hda_shutdown(&hdev);
    TEST_ASSERT_EQ(hdev.dma_quiesced_ok, 1, "clean HDA shutdown confirmed quiesced");
    mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
    TEST_ASSERT_EQ(pmm_live_count(), 0, "zero PMM leaks after clean HDA shutdown");

    /* Failed GCTL.CRST reset -> DMA quarantine on an IRQ-less rebind */
    sim_hda_reset_hw();
    g_hda.irq = 0u;
    TEST_ASSERT_EQ(device_unregister(id, gen), 0,
                   "unregister HDA for IRQ-less rebind");
    id = 0;
    gen = 0;
    TEST_ASSERT_EQ(reg_and_claim_pci("pci-04.1f.3", 4, DEVICE_KIND_AUDIO,
                                     0x8086u, 0x51C8u, 0x040380u,
                                     SIM_HDA_MMIO_BASE, SIM_HDA_MMIO_SIZE,
                                     0u,
                                     &sdk, &id, &gen),
                   0, "re-register HDA without IRQ");
    TEST_ASSERT_EQ(hda_init(&hdev, &sdk), 0, "rebind hda_init succeeds");
    TEST_ASSERT_EQ(hdev.use_irq, 0, "HDA without IRQ uses polling fallback");

    g_hda.hang_reset = 1;
    hda_shutdown(&hdev);
    TEST_ASSERT_EQ(hdev.dma_quiesced_ok, 0, "hung GCTL.CRST refuses DMA quiesce");
    mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
    TEST_ASSERT(pmm_live_count() > 0, "kernel quarantined HDA CORB/RIRB/BDL/PCM pages");
    uint32_t owner2 = 0;
    TEST_ASSERT(device_claim(id, gen, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &owner2) < 0,
                "quarantined HDA device rejects new claims");

    g_current_task = NULL;
    free(task);
    destroy_proc(proc);
    pmm_reset();
}

int main(void)
{
    printf("=== MUPIX 0.8-D Hardware Drivers Integration Test Suite ===\n");
    pmm_reset();
    object_init();
    device_init();

    test_manifest_upgrade_and_match();
    test_ahci_driver();
    test_e1000_driver();
    test_hda_driver();

    printf("\nResults: %d passed, %d failed (live kmallocs=%d)\n",
           tests_passed, tests_failed, g_live_kmallocs);
    return tests_failed == 0 ? 0 : 1;
}

/* cred.c's counter hook: this test does not check kstat. */
void kstat_add(int id, long long delta) { (void)id; (void)delta; }
