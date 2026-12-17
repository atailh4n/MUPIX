// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/console.h>
#include <arch/keyboard.h>
#include <arch/serial.h>
#include <arch/vga.h>
#include <kernel/fb.h>
#include <kernel/fb_console.h>

/*
 * i386 console backend.  Output order is serial then the screen, exactly
 * as the old monolithic console did, so existing transcripts are
 * unchanged.
 *
 * The screen is the framebuffer text console when arch_fb_init() mapped a
 * linear framebuffer, and VGA text mode otherwise.  VGA text is kept as
 * the fallback (never both: a graphics mode has already reprogrammed the
 * VGA hardware, so writing the text buffer would be invisible at best).
 */

void arch_console_init(void)
{
    serial_init();

    /*
     * virtio-gpu may already have brought the framebuffer console up:
     * arch_fb_init() runs before console_init() on i386 and the shared
     * GPU core initializes the console itself (it runs after the console
     * on riscv64).  Don't clear the screen a second time then.
     */
    if (fb_console_active())
        return;
    if (fb_console_init())
        return;

    vga_clear_screen();
}

void arch_console_putc(char c)
{
    serial_write_char(c);

    if (fb_console_active())
        fb_console_putc(c);
    else if (!fb_active())
        print_char(c, VGA_WHITE);
    /*
     * A framebuffer that the display server owns stays untouched: the VGA
     * text buffer is not displayed in a graphics mode anyway.
     */
}

void arch_console_clear(void)
{
    if (fb_console_active())
        fb_console_clear();
    else if (!fb_active())
        vga_clear_screen();
}

char arch_console_getc(void)
{
    if (serial_has_data())
        return serial_read_char();
    return kbd_getchar();
}
