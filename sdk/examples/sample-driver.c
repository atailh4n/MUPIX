// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * sdk/examples/sample-driver.c - Standalone MUPIX Driver SDK example (0.7-E).
 *
 * Demonstrates writing a completely standalone userspace driver using only
 * public MUPIX SDK headers (<mupix_driver.h>, <stdio.h>, <errno.h>) with zero
 * kernel source dependencies:
 *   1. Adopt the exclusive claim capability passed by PID 1 / drvmgr.
 *   2. Inspect declared MMIO/PIO/IRQ resources via device_info().
 *   3. Map the MMIO window and allocate a device-scoped DMA buffer.
 *   4. Report readiness to /services/drvmgr via DRV_OP_BIND_REPORT.
 *   5. Wait for an interrupt (bounded poll), ack, quiesce DMA, and exit cleanly.
 */
#include <errno.h>
#include <mupix_driver.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    mupix_drv_ctx_t ctx;
    mupix_drv_dma_buf_t dma = { .fd = -1, .virt = 0, .phys = 0, .size = 0 };

    if (mupix_drv_init(&ctx, argc, argv) < 0)
    {
        printf("sample-driver: init failed (errno %d)\n", errno);
        return 1;
    }

    printf("sample-driver: bound /devices/%s (id=%u gen=%u owner_gen=%u irq=%u)\n",
           ctx.info.name, (unsigned)ctx.dev_id, (unsigned)ctx.dev_gen,
           (unsigned)ctx.owner_gen, (unsigned)ctx.info.irq);

    if (ctx.info.mmio_size > 0 && mupix_drv_mmio_map(&ctx) < 0)
    {
        const int err = errno;
        printf("sample-driver: mmio map failed (errno %d)\n", err);
        (void)mupix_drv_report_failed(&ctx, err);
        mupix_drv_shutdown(&ctx, 1);
        return 1;
    }

    if (!(ctx.info.flags & DEVICE_FLAG_NO_DMA))
    {
        if (mupix_drv_dma_alloc(&ctx, 4096, &dma) < 0)
        {
            const int err = errno;
            printf("sample-driver: dma alloc failed (errno %d)\n", err);
            (void)mupix_drv_report_failed(&ctx, err);
            mupix_drv_shutdown(&ctx, 1);
            return 1;
        }
        printf("sample-driver: dma buf ready (%u bytes)\n", (unsigned)dma.size);
    }

    (void)mupix_drv_report_ready(&ctx);

    if (ctx.info.irq != 0 && !mupix_drv_should_stop(&ctx))
    {
        uint32_t count = 0;
        if (mupix_drv_irq_wait(&ctx, 100, &count) == 0)
            (void)mupix_drv_irq_ack(&ctx);
    }

    /* Always quiesce hardware DMA BEFORE freeing DMA buffers and releasing. */
    (void)mupix_drv_dma_quiesce(&ctx);
    if (dma.fd >= 0)
        (void)mupix_drv_dma_free(&ctx, &dma);

    mupix_drv_shutdown(&ctx, 1);
    return 0;
}
