// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/keyboard.h>
#include <arch/io.h>
#include <kernel/input.h>
#include <kernel/i8042.h>
#include <stdint.h>

/*
 * amd64 PS/2 i8042 keyboard hardware backend (MUPIX 0.7-G).
 *
 * Initializes the i8042 controller cleanly (including UEFI firmware where
 * IRQ1 / Set-1 translation may be masked) and feeds raw Set-1 scancodes into
 * the unified kernel input pipeline.  Keyboard layout translation happens in
 * userspace (libc/src/keymap.c + consrv).
 */

char kbd_getchar(void)
{
    return input_console_getc();
}

static int i8042_wait_input(void)
{
    for (int i = 0; i < 10000; i++)
    {
        const uint8_t st = inb(0x64);
        if (st == 0xFF)
            return -1;
        if (!(st & 0x02))
            return 0;
    }
    return -1;
}

static int i8042_wait_output(void)
{
    for (int i = 0; i < 10000; i++)
    {
        const uint8_t st = inb(0x64);
        if (st == 0xFF)
            return -1;
        if (st & 0x01)
            return 0;
    }
    return -1;
}

static void i8042_drain(void)
{
    for (int i = 0; i < 64; i++)
    {
        const uint8_t status = inb(0x64);
        if (status == 0xFF || !(status & 0x01))
            break;
        (void)inb(0x60);
    }
}

void kbd_init(void)
{
    /* Bail out cleanly on modern USB-only laptops with no i8042 controller. */
    if (inb(0x64) == 0xFF || i8042_claim_keyboard() < 0)
        return;

    i8042_drain();

    /*
     * UEFI firmware frequently polls the i8042 with IRQ1 masked.  Explicitly
     * enable port 1, its clock, IRQ1 (bit 0) and set-1 translation (bit 6).
     */
    if (i8042_wait_input() == 0)
        outb(0x64, 0xAD); /* disable port 1 */
    if (i8042_wait_input() == 0)
        outb(0x64, 0xA7); /* disable port 2 (if present) */

    i8042_drain();

    if (i8042_wait_input() == 0)
    {
        outb(0x64, 0x20); /* read controller configuration byte */
        if (i8042_wait_output() == 0)
        {
            uint8_t cfg = inb(0x60);
            cfg |= 0x41u;           /* bit 0 = IRQ1 enable, bit 6 = set-1 translation */
            cfg &= (uint8_t)~0x10u; /* bit 4 = 0: enable port 1 clock */
            if (i8042_wait_input() == 0)
            {
                outb(0x64, 0x60); /* write controller configuration byte */
                if (i8042_wait_input() == 0)
                    outb(0x60, cfg);
            }
        }
    }

    if (i8042_wait_input() == 0)
        outb(0x64, 0xAE); /* enable port 1 */

    i8042_drain();
}

void kbd_handle_irq(void)
{
    const uint8_t sc = inb(0x60);
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, sc);
}
