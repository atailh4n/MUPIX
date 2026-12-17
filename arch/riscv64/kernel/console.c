// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/console.h>
#include <arch/sbi.h>
#include <arch/virtio_input.h>
#include <kernel/fb_console.h>

/*
 * riscv64 console backend.  Newline is translated to CRLF because the
 * SBI console is a raw byte sink.
 *
 * The SBI console stays the authoritative log.  Once the virtio-gpu driver
 * brings up a framebuffer (arch/virtio_gpu.h), every character is also
 * drawn on the framebuffer text console - the same dual-output arrangement
 * i386 uses for serial + screen.  Nothing changes before that point.
 */

void arch_console_init(void)
{
    sbi_console_init();
}

void arch_console_putc(char c)
{
    if (c == '\n')
        sbi_console_putc('\r');
    sbi_console_putc(c);

    if (fb_console_active())
        fb_console_putc(c);
}

void arch_console_clear(void)
{
    /* The SBI console is a raw byte sink: only the screen can be cleared. */
    if (fb_console_active())
        fb_console_clear();
}

char arch_console_getc(void)
{
    /*
     * Keyboard input first: a virtio-input device (when one was found)
     * has real key events.  The SBI legacy console is the fallback: on
     * QEMU it is the UART, non-blocking (-1 when nothing is pending).
     * '\0' means "nothing yet" to the generic read loop, which yields.
     */
    int c = virtio_input_getc();

    if (c >= 0)
        return (char)c;
    c = sbi_console_getchar();
    return c < 0 ? '\0' : (char)c;
}

void console_puthex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buf[16];
    int i = 0;

    console_puts("0x");
    if (value == 0)
    {
        console_putc('0');
        return;
    }
    while (value && i < (int)sizeof(buf))
    {
        buf[i++] = digits[value & 0xF];
        value >>= 4;
    }
    while (i > 0)
        console_putc(buf[--i]);
}

void console_putdec64(uint64_t value)
{
    char buf[20];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }
    while (value && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + (value % 10));
        value /= 10;
    }
    while (i > 0)
        console_putc(buf[--i]);
}
