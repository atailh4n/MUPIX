// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_I8042_H
#define KERNEL_I8042_H

#include <kernel/device.h>

/* Both x86 backends own the PS/2 data port and IRQ1. Port 0x64 is the
 * controller command register, outside the keyboard data window. */
static inline int i8042_claim_keyboard(void)
{
    const device_desc_t kbd = {
        .name = "ps2-kbd",
        .kind = DEVICE_KIND_INPUT,
        .bus_type = DEVICE_BUS_ISA,
        .bus_addr = 0x60,
        .io_base = 0x60,
        .io_size = 1,
        .irq = 1,
        .flags = DEVICE_FLAG_NO_DMA,
    };
    return device_register_kernel(&kbd);
}

#endif
