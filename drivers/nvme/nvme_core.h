// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_NVME_CORE_H
#define MUPIX_DRV_NVME_CORE_H

/*
 * drivers/nvme/nvme_core.h - Portable, per-instance NVMe 1.4/2.0 storage
 * driver built strictly on the public MUPIX Driver SDK (<mupix_driver.h>).
 *
 * Zero kernel headers, zero global mutable state: multiple NVMe controllers
 * run concurrently with isolated Admin/I/O queues, DMA buffers, and lifecycles.
 */

#include <mupix_driver.h>
#include <stddef.h>
#include <stdint.h>

/* NVMe Controller BAR0 Register Offsets (NVMe Base Spec 3.1). */
#define NVME_REG_CAP   0x0000u /* 64-bit Controller Capabilities */
#define NVME_REG_VS    0x0008u /* 32-bit Version */
#define NVME_REG_INTMS 0x000Cu /* 32-bit Interrupt Mask Set */
#define NVME_REG_INTMC 0x0010u /* 32-bit Interrupt Mask Clear */
#define NVME_REG_CC    0x0014u /* 32-bit Controller Configuration */
#define NVME_REG_CSTS  0x001Cu /* 32-bit Controller Status */
#define NVME_REG_AQA   0x0024u /* 32-bit Admin Queue Attributes */
#define NVME_REG_ASQ   0x0028u /* 64-bit Admin SQ Base Address */
#define NVME_REG_ACQ   0x0030u /* 64-bit Admin CQ Base Address */
#define NVME_REG_DBS   0x1000u /* Doorbell Base (SQ0 Tail at 0x1000) */

/* CC (Controller Configuration) fields. */
#define NVME_CC_EN         (1u << 0)
#define NVME_CC_CSS_NVM    (0u << 4)
#define NVME_CC_MPS_4K     (0u << 7)
#define NVME_CC_AMS_RR     (0u << 11)
#define NVME_CC_SHN_NONE   (0u << 14)
#define NVME_CC_SHN_NORMAL (1u << 14)
#define NVME_CC_SHN_ABRUPT (2u << 14)
#define NVME_CC_SHN_MASK   (3u << 14)
#define NVME_CC_IOSQES_64  (6u << 16) /* 2^6 = 64 bytes */
#define NVME_CC_IOCQES_16  (4u << 20) /* 2^4 = 16 bytes */

/* CSTS (Controller Status) fields. */
#define NVME_CSTS_RDY          (1u << 0)
#define NVME_CSTS_CFS          (1u << 1)
#define NVME_CSTS_SHST_MASK    (3u << 2)
#define NVME_CSTS_SHST_NORMAL  (0u << 2)
#define NVME_CSTS_SHST_OCCUR   (1u << 2)
#define NVME_CSTS_SHST_DONE    (2u << 2)

/* Admin Command Opcodes. */
#define NVME_ADM_DELETE_IOSQ   0x00u
#define NVME_ADM_CREATE_IOSQ   0x01u
#define NVME_ADM_DELETE_IOCQ   0x04u
#define NVME_ADM_CREATE_IOCQ   0x05u
#define NVME_ADM_IDENTIFY      0x06u

/* Identify CNS values. */
#define NVME_CNS_NAMESPACE     0x00u
#define NVME_CNS_CONTROLLER    0x01u
#define NVME_CNS_ACTIVE_NSLIST 0x02u

/* NVM I/O Command Opcodes. */
#define NVME_IO_FLUSH          0x00u
#define NVME_IO_WRITE          0x01u
#define NVME_IO_READ           0x02u

/* Queue & transfer geometry. */
#define NVME_PAGE_SIZE         4096u
#define NVME_ADMIN_QDEPTH_MAX  32u
#define NVME_IO_QDEPTH_MAX     64u
#define NVME_BOUNCE_BYTES      (64u * 1024u) /* 16 pages, matches BLOCK_IPC_MAX_BYTES */
#define NVME_PRP_LIST_MAX      512u          /* 4096 / 8 entries = 2 MiB max PRP list */

/* 64-byte NVMe Submission Queue Entry (SQE). */
typedef struct nvme_sqe
{
    uint8_t  opc;
    uint8_t  flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe_t;

_Static_assert(sizeof(nvme_sqe_t) == 64, "nvme_sqe_t must be 64 bytes");

/* 16-byte NVMe Completion Queue Entry (CQE). */
typedef struct nvme_cqe
{
    uint32_t dw0;
    uint32_t dw1;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status; /* bit 0 = Phase (P), bits 15:1 = Status Field (SF) */
} nvme_cqe_t;

_Static_assert(sizeof(nvme_cqe_t) == 16, "nvme_cqe_t must be 16 bytes");

typedef struct nvme_queue
{
    uint16_t            qid;
    uint16_t            depth;
    uint16_t            sq_tail;
    uint16_t            cq_head;
    uint16_t            next_cid;
    uint8_t             cq_phase;
    uint8_t             use_irq;
    uint32_t            sq_db_off;
    uint32_t            cq_db_off;
    nvme_sqe_t         *sq;
    volatile nvme_cqe_t *cq;
    mupix_drv_dma_buf_t sq_dma;
    mupix_drv_dma_buf_t cq_dma;
} nvme_queue_t;

typedef struct nvme_dev
{
    mupix_drv_ctx_t    *sdk;
    uint64_t            cap;
    uint32_t            vs;
    uint32_t            db_stride;
    uint32_t            ready_timeout_ms;

    nvme_queue_t        adminq;
    nvme_queue_t        ioq;

    /* 8 KiB aux DMA: page 0 = Identify buffer (4 KiB), page 1 = PRP list (4 KiB). */
    mupix_drv_dma_buf_t aux_dma;
    /* 64 KiB contiguous bounce buffer for non-DMA SHM clients. */
    mupix_drv_dma_buf_t bounce_dma;

    uint32_t            nsid;
    uint64_t            sector_count;
    uint32_t            sector_size;
    uint8_t             lba_shift;
    uint32_t            max_xfer_bytes;
    uint8_t             has_flush;
    uint8_t             read_only;

    char                model[41];
    char                serial[21];

    uint8_t             initialized;
    uint8_t             dma_programmed;  /* 1 once ASQ/ACQ or CC.EN programmed */
    uint8_t             dma_quiesced_ok; /* 1 only if disable+quiesce verified */
    uint8_t             faulted;         /* 1 after timeout / CFS / CID desync */

    uint64_t            reads_ok;
    uint64_t            writes_ok;
    uint64_t            flushes_ok;
    uint64_t            io_errors;
} nvme_dev_t;

/*
 * Probe BAR0 MMIO registers, reset/enable controller, identify controller and
 * active namespace, allocate Admin & I/O queue pairs, and bring the NVMe
 * namespace online.  Returns 0 on success or a negative errno.
 */
int nvme_init(nvme_dev_t *dev, mupix_drv_ctx_t *sdk);

/* Zero-copy physical DMA sector transfers (for client DMA capabilities). */
int nvme_read_phys(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
                   uint64_t data_pa);
int nvme_write_phys(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
                    uint64_t data_pa);

/* Bounce-buffered transfers (for plain SHM or arbitrary user memory). */
int nvme_read(nvme_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst);
int nvme_write(nvme_dev_t *dev, uint64_t lba, uint32_t sectors,
               const void *src);

/* Flush volatile write cache (NVM FLUSH opcode 0x00). */
int nvme_flush(nvme_dev_t *dev);

/*
 * Safe teardown: perform NVMe normal shutdown notification (CC.SHN=1) when
 * healthy, disable controller (CC.EN=0, wait CSTS.RDY=0), quiesce DMA ONLY
 * when hardware stop is confirmed (otherwise release unquiesced to quarantine),
 * free DMA buffers, and unmap MMIO.  Idempotent.
 */
void nvme_shutdown(nvme_dev_t *dev);

#endif /* MUPIX_DRV_NVME_CORE_H */
