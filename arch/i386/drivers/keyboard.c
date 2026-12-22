// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/idt.h>
#include <kernel/input.h>
#include <kernel/i8042.h>

/*
 * i386 PS/2 Set-1 keyboard hardware backend (MUPIX 0.7-G).
 *
 * Feeds raw scancodes into the unified kernel input pipeline (kernel/input/),
 * which produces canonical mupix_input_event_t events identical to virtio-input.
 * Keyboard layout translation happens in userspace (libc/src/keymap.c + consrv).
 */

void kbd_init(void)
{
    if (inb(0x64) != 0xFF)
        (void)i8042_claim_keyboard();
}

void kbd_putc(char c)
{
    (void)c;
}

char kbd_getchar(void)
{
    return input_console_getc();
}

void keyboard_handler(struct regs *r)
{
    (void)r;
    const uint8_t scancode = inb(0x60);
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, scancode);
}
