// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/null/main.c - Reference plug-in Driver SDK package (MUPIX 0.7-F).
 *
 * Built automatically by mk/drivers.mk strictly against public MUPIX SDK
 * headers (<mupix_driver.h>, <errno.h>, <stdio.h>, <unistd.h>) with zero
 * kernel header dependencies.
 */
#include <errno.h>
#include <mupix_driver.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    mupix_drv_ctx_t ctx;

    if (mupix_drv_init(&ctx, argc, argv) < 0)
    {
        printf("drv_null: init failed (errno %d)\n", errno);
        return 1;
    }

    if (mupix_drv_report_ready(&ctx) < 0)
    {
        mupix_drv_shutdown(&ctx, 1);
        return 1;
    }

    /* Stay resident until stopped by drvmgr/PID 1 or device revocation. */
    for (;;)
    {
        if (mupix_drv_should_stop(&ctx))
            break;
        mupix_device_info_t probe;
        if (device_info(ctx.dev_fd, &probe) < 0)
            break;
        sleep(25);
    }

    mupix_drv_shutdown(&ctx, 1);
    return 0;
}
