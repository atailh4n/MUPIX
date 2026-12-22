// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_DRIVER_H
#define _MUPIX_DRIVER_H

#include <stddef.h>
#include <stdint.h>

#include <device.h>
#include <drv_ipc.h>

/*
 * MUPIX Userspace Driver SDK (MUPIX 0.7-E).
 *
 * Allows standalone userspace drivers to be written and compiled without
 * touching kernel headers or arch_init.c.  A driver launched by drvmgr via
 * PID 1 (SVC_OP_SPAWN_DRV) receives:
 *   argv[1] = restricted exclusive claim capability fd (READ | WRITE)
 *   argv[2] = dev_id
 *   argv[3] = dev_gen
 *   argv[4] = owner_gen
 *   argv[5] = optional non-blocking graceful-stop pipe fd (MUPIX 0.7-H)
 *
 * Typical driver lifecycle:
 *   mupix_drv_ctx_t ctx;
 *   if (mupix_drv_init(&ctx, argc, argv) < 0) return 1;
 *   if (mupix_drv_mmio_map(&ctx) < 0) {
 *       mupix_drv_report_failed(&ctx, errno);
 *       mupix_drv_shutdown(&ctx, 1);
 *       return 1;
 *   }
 *   mupix_drv_report_ready(&ctx);
 *   ... serve device using mupix_drv_mmio_* / pio_* / dma_* / irq_* ...
 *   mupix_drv_shutdown(&ctx, 1);
 */

#define MUPIX_DRIVER_SDK_VERSION MUPIX_DRV_SDK_VERSION

typedef struct mupix_drv_dma_buf
{
    int      fd;
    void    *virt;
    uint64_t phys;
    size_t   size;
} mupix_drv_dma_buf_t;

typedef struct mupix_drv_ctx
{
    int                 dev_fd;
    uint32_t            dev_id;
    uint32_t            dev_gen;
    uint32_t            owner_gen;
    mupix_device_info_t info;

    volatile uint8_t   *mmio_virt;
    void               *mmio_map_base;
    size_t              mmio_map_len;
    int                 drvmgr_ep;
    int                 stop_fd;
    uint8_t             mmio_mapped;
    uint8_t             dma_quiesced;
    uint8_t             stop_requested;
} mupix_drv_ctx_t;

/* Initialize driver context directly from an exclusive claim capability fd. */
int mupix_drv_init_from_fd(mupix_drv_ctx_t *ctx, int claim_fd,
                           uint32_t expected_id, uint32_t expected_gen,
                           uint32_t expected_owner_gen);

/* Initialize driver context from PID 1 / drvmgr startup arguments (argv[1..4]). */
int mupix_drv_init(mupix_drv_ctx_t *ctx, int argc, char **argv);

/* Notify /services/drvmgr that device initialization succeeded or failed. */
int mupix_drv_report_ready(mupix_drv_ctx_t *ctx);
int mupix_drv_report_failed(mupix_drv_ctx_t *ctx, int err);

/* Map / unmap the device's declared MMIO window (auto-placed in MUPIX_DEVICE_AREA). */
int mupix_drv_mmio_map(mupix_drv_ctx_t *ctx);
int mupix_drv_mmio_unmap(mupix_drv_ctx_t *ctx);

/* Bounds-checked, barrier-ordered MMIO register reads and writes. */
int mupix_drv_mmio_read8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t *out);
int mupix_drv_mmio_read16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t *out);
int mupix_drv_mmio_read32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t *out);
int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset, uint8_t val);
int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset, uint16_t val);
int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset, uint32_t val);

/* Bounds-checked Port I/O accessors (offset relative to info.io_base). */
int mupix_drv_pio_in8(const mupix_drv_ctx_t *ctx, uint32_t offset, uint8_t *out);
int mupix_drv_pio_in16(const mupix_drv_ctx_t *ctx, uint32_t offset, uint16_t *out);
int mupix_drv_pio_in32(const mupix_drv_ctx_t *ctx, uint32_t offset, uint32_t *out);
int mupix_drv_pio_out8(const mupix_drv_ctx_t *ctx, uint32_t offset, uint8_t val);
int mupix_drv_pio_out16(const mupix_drv_ctx_t *ctx, uint32_t offset, uint16_t val);
int mupix_drv_pio_out32(const mupix_drv_ctx_t *ctx, uint32_t offset, uint32_t val);

/* Scoped read-only PCI configuration space accessors ([0..255], device BDF only). */
int mupix_drv_pci_read8(const mupix_drv_ctx_t *ctx, uint32_t offset, uint8_t *out);
int mupix_drv_pci_read16(const mupix_drv_ctx_t *ctx, uint32_t offset, uint16_t *out);
int mupix_drv_pci_read32(const mupix_drv_ctx_t *ctx, uint32_t offset, uint32_t *out);

/* Device-scoped, quota-checked DMA buffer allocation, free, and quiesce. */
int mupix_drv_dma_alloc(mupix_drv_ctx_t *ctx, size_t size,
                        mupix_drv_dma_buf_t *out);
int mupix_drv_dma_free(mupix_drv_ctx_t *ctx, mupix_drv_dma_buf_t *buf);
int mupix_drv_dma_quiesce(mupix_drv_ctx_t *ctx);

/* Hardware interrupt wait (timeout_ms: 0=poll, DEVICE_IRQ_WAIT_INFINITE=block) & ack. */
int mupix_drv_irq_wait(mupix_drv_ctx_t *ctx, uint32_t timeout_ms,
                       uint32_t *count_out);
int mupix_drv_irq_ack(mupix_drv_ctx_t *ctx);

/* Check (non-blocking) whether PID 1 / drvmgr requested a graceful stop. */
int mupix_drv_should_stop(mupix_drv_ctx_t *ctx);

/*
 * Verify that the claimed device capability is still owned and active.
 * Returns 1 if alive, or 0 if revoked / hot-unplugged (clearing mmio_mapped
 * so shutdown code does not dereference kernel-unmapped MMIO pages).
 */
int mupix_drv_is_alive(mupix_drv_ctx_t *ctx);

/*
 * Release/close the claim capability WITHOUT quiescing DMA (used when hardware
 * reset fails or DMA cannot be confirmed stopped).  Triggers kernel quarantine
 * immediately so subsequent mupix_drv_dma_free() calls keep frames out of PMM.
 */
void mupix_drv_release_unquiesced(mupix_drv_ctx_t *ctx);

/* Unmap MMIO, optionally confirm DMA quiesced, release claim & close handles. */
void mupix_drv_shutdown(mupix_drv_ctx_t *ctx, int quiesce_dma);

#endif /* _MUPIX_DRIVER_H */
