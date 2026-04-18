#include <kernel/tty.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/serial.h>

void tty_init()
{
    serial_init();
    tty_puts("TTY Initialized\n");
}

void tty_putc(const char c)
{
    serial_write_char(c);
}

void tty_puts(const char *s)
{
    for (int i = 0; s[i] != '\0'; i++)
    {
        tty_putc(s[i]);
    }
}

char tty_getc()
{
    return kbd_getchar();
}
