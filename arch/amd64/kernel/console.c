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

static int serial_detected;

void serial_init(void)
{
    /* Quick floating-bus check before touching UART registers. */
    if (inb(COM1 + 5) == 0xFF && inb(COM1 + 6) == 0xFF)
    {
        serial_detected = 0;
        return;
    }

    outb(COM1 + 1, 0x00); /* disable interrupts */
    outb(COM1 + 3, 0x80); /* DLAB on */
    outb(COM1 + 0, 0x03); /* 38400 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); /* 8N1 */
    outb(COM1 + 2, 0xC7); /* enable/clear FIFO */

    /* 16550 loopback self-test: detects missing UART on real PCs. */
    outb(COM1 + 4, 0x1E);
    outb(COM1 + 0, 0xAE);
    int ok = 0;
    for (int i = 0; i < 10000; i++)
    {
        if (inb(COM1 + 5) & 0x01)
        {
            if (inb(COM1 + 0) == 0xAE)
                ok = 1;
            break;
        }
    }

    if (!ok)
    {
        serial_detected = 0;
        return;
    }

    outb(COM1 + 4, 0x0F); /* normal mode: RTS/DSR/OUT1/OUT2 */
    serial_detected = 1;
}

int serial_present(void)
{
    return serial_detected;
}

void serial_write_char(char c)
{
    if (!serial_detected)
        return;
    for (int i = 0; i < 100000; i++)
    {
        if (inb(COM1 + 5) & 0x20)
        {
            outb(COM1, (uint8_t)c);
            return;
        }
    }
}

int serial_has_data(void)
{
    if (!serial_detected)
        return 0;
    return (inb(COM1 + 5) & 0x01) != 0;
}

char serial_read_char(void)
{
    if (!serial_detected)
        return 0;
    while (!(inb(COM1 + 5) & 0x01))
        ;
    return (char)inb(COM1);
}

void arch_console_init(void)
{
    if (!serial_detected)
        serial_init();

    if (fb_console_active())
        return;
    if (fb_console_init())
        return;

    if (vga_is_enabled())
        vga_clear_screen();
}

void arch_console_putc(char c)
{
    serial_write_char(c);

    if (fb_console_active())
        fb_console_putc(c);
    else if (!fb_active() && vga_is_enabled())
        print_char(c, VGA_WHITE);
}

void arch_console_clear(void)
{
    if (fb_console_active())
        fb_console_clear();
    else if (!fb_active() && vga_is_enabled())
        vga_clear_screen();
}

char arch_console_getc(void)
{
    if (serial_has_data())
        return serial_read_char();
    return kbd_getchar();
}
