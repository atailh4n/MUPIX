// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/nvme/nvme_core.c - Portable, per-instance NVMe 1.4/2.0 driver core.
 *
 * Compiled strictly against public Driver SDK headers (<mupix_driver.h>,
 * <errno.h>, <string.h>, <unistd.h>) — never includes kernel headers.
 * Uses only shifts and 32-bit arithmetic (no 64-bit integer division) so
 * i386, amd64, and riscv64 all link cleanly without compiler-rt helpers.
 */

#include "nvme_core.h"

#include <errno.h>
#include <string.h>

/* Poll bounds: generous for real PCIe NVMe hardware, overrideable in tests. */
#ifndef NVME_RESET_POLL_ITERS
#define NVME_RESET_POLL_ITERS  5000000u
#endif
#ifndef NVME_CMD_FAST_SPINS
#define NVME_CMD_FAST_SPINS    64u
#endif
#ifndef NVME_CMD_POLL_ITERS
#define NVME_CMD_POLL_ITERS    5000000u
#endif
#ifndef NVME_IRQ_SLICE_MS
#define NVME_IRQ_SLICE_MS      2u
#endif
#ifndef NVME_MAX_IRQ_WAITS
#define NVME_MAX_IRQ_WAITS     2500u /* ~5 seconds worst-case with IRQ waits */
#endif

/* NVMe Status Code Type (SCT) & Status Code (SC) decoding from (status >> 1). */
#define NVME_SF_SC(sf)         ((sf) & 0xFFu)
#define NVME_SF_SCT(sf)        (((sf) >> 8) & 0x7u)
#define NVME_SCT_GENERIC       0x0u
#define NVME_SCT_CMD_SPECIFIC  0x1u
#define NVME_SC_LBA_OUT_OF_RANGE 0x80u
#define NVME_SC_READ_ONLY        0x82u

static inline void nvme_mb_release(void)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void nvme_mb_acquire(void)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static inline void nvme_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile("" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static int mmio_r32(const nvme_dev_t *dev, uint32_t off, uint32_t *out)
{
    if (!dev || !dev->sdk)
        return -EINVAL;
    return mupix_drv_mmio_read32(dev->sdk, off, out);
}

static int mmio_w32(const nvme_dev_t *dev, uint32_t off, uint32_t val)
{
    if (!dev || !dev->sdk)
        return -EINVAL;
    return mupix_drv_mmio_write32(dev->sdk, off, val);
}

static int mmio_r64(const nvme_dev_t *dev, uint32_t off, uint64_t *out)
{
    uint32_t lo = 0, hi = 0;

    if (!out)
        return -EINVAL;
    if (mmio_r32(dev, off, &lo) < 0 || mmio_r32(dev, off + 4u, &hi) < 0)
        return -EIO;
    *out = (uint64_t)lo | ((uint64_t)hi << 32);
    return 0;
}

static int mmio_w64(const nvme_dev_t *dev, uint32_t off, uint64_t val)
{
    if (mmio_w32(dev, off, (uint32_t)(val & 0xFFFFFFFFu)) < 0)
        return -EIO;
    if (mmio_w32(dev, off + 4u, (uint32_t)(val >> 32)) < 0)
        return -EIO;
    return 0;
}

static uint32_t le32_at(const uint8_t *buf, size_t off)
{
    return (uint32_t)buf[off] | ((uint32_t)buf[off + 1] << 8) |
           ((uint32_t)buf[off + 2] << 16) | ((uint32_t)buf[off + 3] << 24);
}

static uint64_t le64_at(const uint8_t *buf, size_t off)
{
    return (uint64_t)le32_at(buf, off) |
           ((uint64_t)le32_at(buf, off + 4) << 32);
}

static void copy_trimmed_ascii(char *dst, size_t dst_cap, const uint8_t *src,
                               size_t src_len)
{
    if (!dst || dst_cap == 0)
        return;

    size_t len = src_len;
    if (len >= dst_cap)
        len = dst_cap - 1u;

    while (len > 0 && (src[len - 1u] == ' ' || src[len - 1u] == '\0'))
        len--;

    for (size_t i = 0; i < len; i++)
    {
        const uint8_t c = src[i];
        dst[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
    }
    dst[len] = '\0';
}

static int nvme_wait_ready(const nvme_dev_t *dev, uint32_t want_rdy)
{
    for (uint32_t i = 0; i < NVME_RESET_POLL_ITERS; i++)
    {
        uint32_t csts = 0;
        if (mmio_r32(dev, NVME_REG_CSTS, &csts) < 0)
            return -EIO;
        if (want_rdy && (csts & NVME_CSTS_CFS))
            return -EIO;
        if (((csts & NVME_CSTS_RDY) != 0) == (want_rdy != 0))
            return 0;
        nvme_relax();
    }
    return -ETIMEDOUT;
}

/* Disable the NVMe controller (CC.EN = 0) and confirm CSTS.RDY == 0. */
static int nvme_disable_controller(const nvme_dev_t *dev)
{
    uint32_t cc = 0;

    if (mmio_r32(dev, NVME_REG_CC, &cc) < 0)
        return -EIO;

    if (cc & NVME_CC_EN)
    {
        cc &= ~NVME_CC_EN;
        if (mmio_w32(dev, NVME_REG_CC, cc) < 0)
            return -EIO;
    }

    return nvme_wait_ready(dev, 0);
}

/* Request normal NVMe shutdown (CC.SHN = 1) so FTL flushes safely. */
static void nvme_notify_normal_shutdown(const nvme_dev_t *dev)
{
    uint32_t cc = 0;

    if (mmio_r32(dev, NVME_REG_CC, &cc) < 0)
        return;
    if (!(cc & NVME_CC_EN))
        return;

    cc = (cc & ~NVME_CC_SHN_MASK) | NVME_CC_SHN_NORMAL;
    if (mmio_w32(dev, NVME_REG_CC, cc) < 0)
        return;

    for (uint32_t i = 0; i < NVME_RESET_POLL_ITERS; i++)
    {
        uint32_t csts = 0;
        if (mmio_r32(dev, NVME_REG_CSTS, &csts) < 0)
            return;
        if ((csts & NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_DONE)
            return;
        if (csts & NVME_CSTS_CFS)
            return;
        nvme_relax();
    }
}

/*
 * Latch a fatal controller/command fault (timeout, CSTS.CFS, or CID desync)
 * and disable hardware immediately so an in-flight command can never be
 * overwritten by a subsequent request.
 */
static void nvme_abort_faulted(nvme_dev_t *dev)
{
    if (!dev)
        return;
    dev->faulted = 1;
    dev->initialized = 0;
    if (dev->sdk && dev->sdk->mmio_mapped)
        (void)nvme_disable_controller(dev);
}

static int nvme_status_to_errno(uint16_t sf)
{
    if (sf == 0)
        return 0;
    const uint32_t sct = NVME_SF_SCT(sf);
    const uint32_t sc = NVME_SF_SC(sf);
    if (sct == NVME_SCT_GENERIC && sc == NVME_SC_LBA_OUT_OF_RANGE)
        return -ERANGE;
    if (sct == NVME_SCT_CMD_SPECIFIC && sc == NVME_SC_READ_ONLY)
        return -EROFS;
    return -EIO;
}

static int nvme_alloc_queue(nvme_dev_t *dev, nvme_queue_t *q, uint16_t qid,
                            uint16_t depth, uint8_t use_irq)
{
    memset(q, 0, sizeof(*q));
    q->sq_dma.fd = -1;
    q->cq_dma.fd = -1;

    const uint32_t sq_db = NVME_REG_DBS + ((uint32_t)qid * 2u) * dev->db_stride;
    const uint32_t cq_db = NVME_REG_DBS + ((uint32_t)qid * 2u + 1u) * dev->db_stride;
    if (cq_db + 4u > dev->sdk->info.mmio_size)
        return -EINVAL;

    if (mupix_drv_dma_alloc(dev->sdk, NVME_PAGE_SIZE, &q->sq_dma) < 0)
        return -ENOMEM;
    if (mupix_drv_dma_alloc(dev->sdk, NVME_PAGE_SIZE, &q->cq_dma) < 0)
    {
        (void)mupix_drv_dma_free(dev->sdk, &q->sq_dma);
        return -ENOMEM;
    }

    memset(q->sq_dma.virt, 0, NVME_PAGE_SIZE);
    memset(q->cq_dma.virt, 0, NVME_PAGE_SIZE);

    q->qid = qid;
    q->depth = depth;
    q->sq_tail = 0;
    q->cq_head = 0;
    q->next_cid = 1u;
    q->cq_phase = 1u;
    q->use_irq = use_irq;
    q->sq_db_off = sq_db;
    q->cq_db_off = cq_db;
    q->sq = (nvme_sqe_t *)q->sq_dma.virt;
    q->cq = (volatile nvme_cqe_t *)q->cq_dma.virt;
    return 0;
}

static void nvme_free_queue(nvme_dev_t *dev, nvme_queue_t *q)
{
    if (!dev || !dev->sdk || !q)
        return;
    if (q->sq_dma.fd >= 0)
        (void)mupix_drv_dma_free(dev->sdk, &q->sq_dma);
    if (q->cq_dma.fd >= 0)
        (void)mupix_drv_dma_free(dev->sdk, &q->cq_dma);
    q->sq = NULL;
    q->cq = NULL;
}

/*
 * Submit one synchronous command to @q, wait for completion via CQE phase bit
 * (optionally assisted by MSI/INTx IRQ wait), ring CQ head doorbell, and
 * decode status.
 */
static int nvme_submit_sync(nvme_dev_t *dev, nvme_queue_t *q,
                            const nvme_sqe_t *cmd, uint32_t *dw0_out)
{
    if (!dev || !q || !q->sq || !q->cq || !cmd || q->depth < 2u)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;

    const uint16_t cid = q->next_cid++;
    if (q->next_cid == 0)
        q->next_cid = 1u;

    nvme_sqe_t sqe = *cmd;
    sqe.cid = cid;

    const uint16_t slot = q->sq_tail;
    q->sq[slot] = sqe;

    uint16_t next_tail = (uint16_t)(slot + 1u);
    if (next_tail >= q->depth)
        next_tail = 0;
    q->sq_tail = next_tail;

    /* Unmask device IRQ before ringing doorbell so edge MSI is never missed. */
    if (q->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);

    nvme_mb_release();
    if (mmio_w32(dev, q->sq_db_off, next_tail) < 0)
    {
        dev->io_errors++;
        nvme_abort_faulted(dev);
        return -EIO;
    }

    volatile nvme_cqe_t *cqe = &q->cq[q->cq_head];
    int completed = 0;
    uint16_t status = 0;
    uint16_t got_cid = 0;
    uint32_t dw0 = 0;

    /* Fast spin first: NVMe completions normally land in microseconds. */
    for (uint32_t s = 0; s < NVME_CMD_FAST_SPINS; s++)
    {
        status = __atomic_load_n(&cqe->status, __ATOMIC_ACQUIRE);
        if ((status & 1u) == q->cq_phase)
        {
            completed = 1;
            break;
        }
        nvme_relax();
    }

    if (!completed && q->use_irq && dev->sdk->info.irq != 0)
    {
        for (uint32_t w = 0; w < NVME_MAX_IRQ_WAITS; w++)
        {
            status = __atomic_load_n(&cqe->status, __ATOMIC_ACQUIRE);
            if ((status & 1u) == q->cq_phase)
            {
                completed = 1;
                break;
            }

            uint32_t csts = 0;
            if (mmio_r32(dev, NVME_REG_CSTS, &csts) < 0 || (csts & NVME_CSTS_CFS))
            {
                dev->io_errors++;
                nvme_abort_faulted(dev);
                return -EIO;
            }

            uint32_t irq_cnt = 0;
            const int wrc = mupix_drv_irq_wait(dev->sdk, NVME_IRQ_SLICE_MS,
                                               &irq_cnt);
            if (wrc == 0)
            {
                (void)mupix_drv_irq_ack(dev->sdk);
            }
            else if (wrc < 0 && errno == ENODEV)
            {
                /* Device revoked or IRQ unavailable -> fall back to polling check. */
                q->use_irq = 0;
                break;
            }
        }
    }

    if (!completed)
    {
        for (uint32_t i = 0; i < NVME_CMD_POLL_ITERS; i++)
        {
            status = __atomic_load_n(&cqe->status, __ATOMIC_ACQUIRE);
            if ((status & 1u) == q->cq_phase)
            {
                completed = 1;
                break;
            }
            if ((i & 0xFFu) == 0xFFu)
            {
                uint32_t csts = 0;
                if (mmio_r32(dev, NVME_REG_CSTS, &csts) < 0 ||
                    (csts & NVME_CSTS_CFS))
                {
                    dev->io_errors++;
                    nvme_abort_faulted(dev);
                    return -EIO;
                }
            }
            nvme_relax();
        }
    }

    if (!completed)
    {
        dev->io_errors++;
        nvme_abort_faulted(dev);
        return -ETIMEDOUT;
    }

    nvme_mb_acquire();
    got_cid = cqe->cid;
    dw0 = cqe->dw0;

    uint16_t next_head = (uint16_t)(q->cq_head + 1u);
    if (next_head >= q->depth)
    {
        next_head = 0;
        q->cq_phase ^= 1u;
    }
    q->cq_head = next_head;

    if (mmio_w32(dev, q->cq_db_off, next_head) < 0)
    {
        dev->io_errors++;
        nvme_abort_faulted(dev);
        return -EIO;
    }

    if (got_cid != cid)
    {
        dev->io_errors++;
        nvme_abort_faulted(dev);
        return -EIO;
    }

    if (dw0_out)
        *dw0_out = dw0;

    const uint16_t sf = (uint16_t)(status >> 1);
    if (sf != 0)
    {
        dev->io_errors++;
        return nvme_status_to_errno(sf);
    }
    return 0;
}

/*
 * Build PRP1 + PRP2 (and PRP list in aux_dma page 1 when > 2 pages) for a
 * physically contiguous transfer of @bytes starting at @data_pa.
 */
static int nvme_build_prps(nvme_dev_t *dev, uint64_t data_pa, uint32_t bytes,
                           uint64_t *prp1_out, uint64_t *prp2_out)
{
    if (!dev || !dev->aux_dma.virt || data_pa == 0 || bytes == 0 ||
        !prp1_out || !prp2_out)
        return -EINVAL;

    if ((uint64_t)bytes > ~0ULL - data_pa)
        return -EINVAL;

    const uint32_t page_off = (uint32_t)(data_pa & (NVME_PAGE_SIZE - 1u));
    const uint32_t first_len = NVME_PAGE_SIZE - page_off;

    *prp1_out = data_pa;
    if (bytes <= first_len)
    {
        *prp2_out = 0;
        return 0;
    }

    const uint32_t rem = bytes - first_len;
    const uint32_t extra_pages = (rem + (NVME_PAGE_SIZE - 1u)) >> 12;
    const uint64_t next_pa = (data_pa & ~(uint64_t)(NVME_PAGE_SIZE - 1u)) +
                             NVME_PAGE_SIZE;

    if (extra_pages == 1u)
    {
        *prp2_out = next_pa;
        return 0;
    }

    if (extra_pages > NVME_PRP_LIST_MAX)
        return -ERANGE;

    uint64_t *prp_list = (uint64_t *)((uint8_t *)dev->aux_dma.virt +
                                      NVME_PAGE_SIZE);
    for (uint32_t i = 0; i < extra_pages; i++)
        prp_list[i] = next_pa + ((uint64_t)i << 12);

    nvme_mb_release();
    *prp2_out = dev->aux_dma.phys + NVME_PAGE_SIZE;
    return 0;
}

static int nvme_identify(nvme_dev_t *dev, uint32_t nsid, uint32_t cns)
{
    memset(dev->aux_dma.virt, 0, NVME_PAGE_SIZE);

    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc = NVME_ADM_IDENTIFY;
    cmd.nsid = nsid;
    cmd.prp1 = dev->aux_dma.phys;
    cmd.cdw10 = cns;

    return nvme_submit_sync(dev, &dev->adminq, &cmd, NULL);
}

static int nvme_create_io_queues(nvme_dev_t *dev)
{
    nvme_sqe_t cmd;

    /* Create I/O Completion Queue (QID = 1, PC = 1, optional IEN = 1 / IV = 0). */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc = NVME_ADM_CREATE_IOCQ;
    cmd.prp1 = dev->ioq.cq_dma.phys;
    cmd.cdw10 = ((uint32_t)(dev->ioq.depth - 1u) << 16) | (uint32_t)dev->ioq.qid;
    cmd.cdw11 = 1u | (dev->ioq.use_irq ? (1u << 1) : 0u);

    int rc = nvme_submit_sync(dev, &dev->adminq, &cmd, NULL);
    if (rc < 0)
        return rc;

    /* Create I/O Submission Queue (QID = 1, CQID = 1, PC = 1). */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc = NVME_ADM_CREATE_IOSQ;
    cmd.prp1 = dev->ioq.sq_dma.phys;
    cmd.cdw10 = ((uint32_t)(dev->ioq.depth - 1u) << 16) | (uint32_t)dev->ioq.qid;
    cmd.cdw11 = ((uint32_t)dev->ioq.qid << 16) | 1u;

    return nvme_submit_sync(dev, &dev->adminq, &cmd, NULL);
}

int nvme_init(nvme_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    if (!dev || !sdk)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->adminq.sq_dma.fd = -1;
    dev->adminq.cq_dma.fd = -1;
    dev->ioq.sq_dma.fd = -1;
    dev->ioq.cq_dma.fd = -1;
    dev->aux_dma.fd = -1;
    dev->bounce_dma.fd = -1;

    if (sdk->info.mmio_size < NVME_REG_DBS + 8u)
    {
        dev->dma_quiesced_ok = 1;
        return -ENODEV;
    }

    if (mupix_drv_mmio_map(sdk) < 0)
    {
        dev->dma_quiesced_ok = 1;
        return errno ? -errno : -EIO;
    }

    uint64_t cap = 0;
    uint32_t vs = 0;
    if (mmio_r64(dev, NVME_REG_CAP, &cap) < 0 ||
        mmio_r32(dev, NVME_REG_VS, &vs) < 0)
    {
        nvme_shutdown(dev);
        return -EIO;
    }

    if (cap == 0 || cap == ~0ULL || vs == 0 || vs == 0xFFFFFFFFu)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }

    const uint32_t mqes = (uint32_t)(cap & 0xFFFFu);
    const uint32_t to_units = (uint32_t)((cap >> 24) & 0xFFu);
    const uint32_t dstrd = (uint32_t)((cap >> 32) & 0xFu);
    const uint32_t css = (uint32_t)((cap >> 37) & 0xFFu);
    const uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xFu);
    const uint32_t mpsmax = (uint32_t)((cap >> 52) & 0xFu);

    /* Require NVM Command Set (or I/O Command Sets), >=2 queue entries, 4 KiB page. */
    if (mqes < 1u || (css & 0x41u) == 0 || mpsmin > 0u || mpsmin > mpsmax ||
        dstrd > 10u)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }

    dev->cap = cap;
    dev->vs = vs;
    dev->db_stride = 4u << dstrd;
    dev->ready_timeout_ms = (to_units == 0 ? 1u : to_units) * 500u;

    /* Reset / disable controller before allocating or programming queues. */
    int rc = nvme_disable_controller(dev);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    const uint32_t max_entries = mqes + 1u;
    const uint16_t admin_depth = (uint16_t)(max_entries < NVME_ADMIN_QDEPTH_MAX
                                                ? max_entries
                                                : NVME_ADMIN_QDEPTH_MAX);
    const uint16_t io_depth = (uint16_t)(max_entries < NVME_IO_QDEPTH_MAX
                                             ? max_entries
                                             : NVME_IO_QDEPTH_MAX);
    const uint8_t io_use_irq = (sdk->info.irq != 0) ? 1u : 0u;

    rc = nvme_alloc_queue(dev, &dev->adminq, 0, admin_depth, 0);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }
    rc = nvme_alloc_queue(dev, &dev->ioq, 1, io_depth, io_use_irq);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    if (mupix_drv_dma_alloc(sdk, 2u * NVME_PAGE_SIZE, &dev->aux_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, NVME_BOUNCE_BYTES, &dev->bounce_dma) < 0)
    {
        nvme_shutdown(dev);
        return -ENOMEM;
    }
    memset(dev->aux_dma.virt, 0, 2u * NVME_PAGE_SIZE);
    memset(dev->bounce_dma.virt, 0, NVME_BOUNCE_BYTES);

    /*
     * Mark DMA programmed BEFORE handing queue physical addresses to the
     * controller so any subsequent failure disables the controller and
     * quarantines DMA pages if disable ever fails.
     */
    dev->dma_programmed = 1;

    const uint32_t aqa = ((uint32_t)(dev->adminq.depth - 1u) << 16) |
                         (uint32_t)(dev->adminq.depth - 1u);
    if (mmio_w32(dev, NVME_REG_AQA, aqa) < 0 ||
        mmio_w64(dev, NVME_REG_ASQ, dev->adminq.sq_dma.phys) < 0 ||
        mmio_w64(dev, NVME_REG_ACQ, dev->adminq.cq_dma.phys) < 0)
    {
        nvme_shutdown(dev);
        return -EIO;
    }

    const uint32_t cc = NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_MPS_4K |
                        NVME_CC_AMS_RR | NVME_CC_SHN_NONE |
                        NVME_CC_IOSQES_64 | NVME_CC_IOCQES_16;
    if (mmio_w32(dev, NVME_REG_CC, cc) < 0)
    {
        nvme_shutdown(dev);
        return -EIO;
    }

    rc = nvme_wait_ready(dev, 1);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    /* Identify Controller (CNS = 1). */
    rc = nvme_identify(dev, 0, NVME_CNS_CONTROLLER);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    const uint8_t *id_ctrl = (const uint8_t *)dev->aux_dma.virt;
    copy_trimmed_ascii(dev->serial, sizeof(dev->serial), id_ctrl + 4, 20);
    copy_trimmed_ascii(dev->model, sizeof(dev->model), id_ctrl + 24, 40);

    const uint8_t mdts = id_ctrl[77];
    const uint32_t nn = le32_at(id_ctrl, 516);
    /* NVM Command Set FLUSH (opcode 0x00) is mandatory per NVMe Base Spec. */
    dev->has_flush = 1u;

    /* Max transfer size per command, capped by PRP list (2 MiB). */
    uint32_t max_xfer = NVME_PRP_LIST_MAX * NVME_PAGE_SIZE;
    if (mdts != 0 && mdts < 10u)
    {
        const uint32_t ctrl_max = NVME_PAGE_SIZE << mdts;
        if (ctrl_max < max_xfer)
            max_xfer = ctrl_max;
    }
    dev->max_xfer_bytes = max_xfer;

    /* Locate first active namespace (CNS = 2), falling back to NSID 1. */
    uint32_t active_nsid = 0;
    if (nvme_identify(dev, 0, NVME_CNS_ACTIVE_NSLIST) == 0)
    {
        const uint8_t *nslist = (const uint8_t *)dev->aux_dma.virt;
        for (uint32_t i = 0; i < 1024u; i++)
        {
            const uint32_t candidate = le32_at(nslist, i * 4u);
            if (candidate != 0)
            {
                active_nsid = candidate;
                break;
            }
        }
    }
    if (active_nsid == 0 && nn >= 1u)
        active_nsid = 1u;
    if (active_nsid == 0)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }
    dev->nsid = active_nsid;

    /* Identify Namespace (CNS = 0). */
    rc = nvme_identify(dev, dev->nsid, NVME_CNS_NAMESPACE);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    const uint8_t *id_ns = (const uint8_t *)dev->aux_dma.virt;
    const uint64_t nsze = le64_at(id_ns, 0);
    const uint8_t nlbaf = id_ns[25];
    const uint8_t flbas = id_ns[26];
    const uint32_t lbaf_idx = (uint32_t)(flbas & 0x0Fu) |
                              (nlbaf > 15u ? (uint32_t)((flbas & 0x60u) >> 1) : 0u);
    if (nsze == 0 || lbaf_idx > nlbaf || lbaf_idx >= 64u)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }

    const uint32_t lbaf = le32_at(id_ns, 128u + lbaf_idx * 4u);
    const uint16_t ms = (uint16_t)(lbaf & 0xFFFFu);
    const uint8_t lbads = (uint8_t)((lbaf >> 16) & 0xFFu);
    /* Support standard 512B..4096B sector formats without separate metadata. */
    if (ms != 0 || lbads < 9u || lbads > 12u)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }

    dev->lba_shift = lbads;
    dev->sector_size = 1u << lbads;
    dev->sector_count = nsze;

    /* Ensure max_xfer_bytes covers at least one sector. */
    if (dev->max_xfer_bytes < dev->sector_size)
    {
        nvme_shutdown(dev);
        return -ENODEV;
    }

    /* Create I/O CQ + I/O SQ (QID = 1). */
    rc = nvme_create_io_queues(dev);
    if (rc < 0)
    {
        nvme_shutdown(dev);
        return rc;
    }

    dev->initialized = 1;
    return 0;
}

static int nvme_rw_phys(nvme_dev_t *dev, uint8_t opc, uint64_t lba,
                        uint32_t sectors, uint64_t data_pa)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (data_pa == 0)
        return -EINVAL;
    if (opc == NVME_IO_WRITE && dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    /* Max sectors per NVMe command: min(65536, max_xfer_bytes >> lba_shift). */
    uint32_t max_sectors = dev->max_xfer_bytes >> dev->lba_shift;
    if (max_sectors == 0)
        return -EIO;
    if (max_sectors > 65536u)
        max_sectors = 65536u;

    uint32_t done = 0;
    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > max_sectors)
            chunk = max_sectors;

        /* Account for non-page-aligned start address: max bytes in PRP list. */
        const uint64_t cur_pa = data_pa + ((uint64_t)done << dev->lba_shift);
        const uint32_t page_off = (uint32_t)(cur_pa & (NVME_PAGE_SIZE - 1u));
        const uint32_t prp_cap = (NVME_PRP_LIST_MAX * NVME_PAGE_SIZE) +
                                 (NVME_PAGE_SIZE - page_off);
        const uint32_t prp_max_sec = prp_cap >> dev->lba_shift;
        if (chunk > prp_max_sec)
            chunk = prp_max_sec;

        const uint32_t bytes = chunk << dev->lba_shift;
        uint64_t prp1 = 0, prp2 = 0;
        int rc = nvme_build_prps(dev, cur_pa, bytes, &prp1, &prp2);
        if (rc < 0)
            return rc;

        const uint64_t cur_lba = lba + done;
        nvme_sqe_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.opc = opc;
        cmd.nsid = dev->nsid;
        cmd.prp1 = prp1;
        cmd.prp2 = prp2;
        cmd.cdw10 = (uint32_t)(cur_lba & 0xFFFFFFFFu);
        cmd.cdw11 = (uint32_t)(cur_lba >> 32);
        cmd.cdw12 = chunk - 1u; /* NLB is 0-based */

        rc = nvme_submit_sync(dev, &dev->ioq, &cmd, NULL);
        if (rc < 0)
            return rc;

        done += chunk;
    }

    if (opc == NVME_IO_READ)
        dev->reads_ok++;
    else
        dev->writes_ok++;
    return 0;
}

int nvme_read_phys(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
                   uint64_t data_pa)
{
    return nvme_rw_phys(dev, NVME_IO_READ, lba, sectors, data_pa);
}

int nvme_write_phys(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
                    uint64_t data_pa)
{
    return nvme_rw_phys(dev, NVME_IO_WRITE, lba, sectors, data_pa);
}

int nvme_read(nvme_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (!dst || !dev->bounce_dma.virt)
        return -EINVAL;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t bounce_sectors = NVME_BOUNCE_BYTES >> dev->lba_shift;
    uint8_t *out = (uint8_t *)dst;
    uint32_t done = 0;

    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > bounce_sectors)
            chunk = bounce_sectors;

        const int rc = nvme_read_phys(dev, lba + done, chunk,
                                      dev->bounce_dma.phys);
        if (rc < 0)
            return rc;

        nvme_mb_acquire();
        const size_t bytes = (size_t)chunk << dev->lba_shift;
        memcpy(out + ((size_t)done << dev->lba_shift), dev->bounce_dma.virt,
               bytes);
        done += chunk;
    }
    return 0;
}

int nvme_write(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
               const void *src)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (!src || !dev->bounce_dma.virt)
        return -EINVAL;
    if (dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t bounce_sectors = NVME_BOUNCE_BYTES >> dev->lba_shift;
    const uint8_t *in = (const uint8_t *)src;
    uint32_t done = 0;

    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > bounce_sectors)
            chunk = bounce_sectors;

        const size_t bytes = (size_t)chunk << dev->lba_shift;
        memcpy(dev->bounce_dma.virt, in + ((size_t)done << dev->lba_shift),
               bytes);
        nvme_mb_release();

        const int rc = nvme_write_phys(dev, lba + done, chunk,
                                       dev->bounce_dma.phys);
        if (rc < 0)
            return rc;

        done += chunk;
    }
    return 0;
}

int nvme_flush(nvme_dev_t *dev)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;

    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opc = NVME_IO_FLUSH;
    cmd.nsid = dev->nsid;

    const int rc = nvme_submit_sync(dev, &dev->ioq, &cmd, NULL);
    if (rc == 0)
        dev->flushes_ok++;
    return rc;
}

void nvme_shutdown(nvme_dev_t *dev)
{
    if (!dev)
        return;

    const int was_initialized = dev->initialized;
    dev->initialized = 0;

    if (dev->sdk)
    {
        const int alive = mupix_drv_is_alive(dev->sdk);
        int quiesce_safe = 0;

        if (!dev->dma_programmed)
        {
            quiesce_safe = 1;
        }
        else if (alive && dev->sdk->mmio_mapped)
        {
            if (was_initialized && !dev->faulted)
                nvme_notify_normal_shutdown(dev);

            if (nvme_disable_controller(dev) == 0)
                quiesce_safe = 1;
        }

        if (quiesce_safe && alive)
        {
            dev->dma_quiesced_ok =
                (mupix_drv_dma_quiesce(dev->sdk) == 0) ? 1u : 0u;
        }
        else if (!dev->dma_programmed)
        {
            dev->dma_quiesced_ok = 1u;
        }
        else
        {
            /*
             * Hardware disable failed or device was revoked while queues were
             * live: release the device claim WITHOUT quiescing DMA first so
             * the kernel quarantines the device and keeps all DMA frames out
             * of the PMM free list when buffers are freed below.
             */
            dev->dma_quiesced_ok = 0u;
            mupix_drv_release_unquiesced(dev->sdk);
        }

        nvme_free_queue(dev, &dev->ioq);
        nvme_free_queue(dev, &dev->adminq);
        if (dev->aux_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->aux_dma);
        if (dev->bounce_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->bounce_dma);
        (void)mupix_drv_mmio_unmap(dev->sdk);
    }

    dev->dma_programmed = 0;
}
