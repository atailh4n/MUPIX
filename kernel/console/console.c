#include <kernel/console.h>
#include <kernel/config.h>
#include <arch/vga.h>
#include <arch/serial.h>
#include <arch/io.h>
#include <arch/keyboard.h>

#if CONFIG_KMSG
#include <kernel/kmsg.h>
#endif

void console_init(void)
{
    serial_init();
    vga_clear_screen();
#if CONFIG_KMSG
    kmsg_init();
#endif
}

void console_putc(char c)
{
#if CONFIG_KMSG
    kmsg_emit_char(c, VGA_WHITE);
#endif
    serial_write_char(c);
    print_char(c, VGA_WHITE);
}

void console_puts(const char *s)
{
    for (size_t i = 0; s[i] != '\0'; i++)
        console_putc(s[i]);
}

void console_put_hex(uint32_t value)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 28; i >= 0; i -= 4)
        console_putc(hex[(value >> i) & 0xF]);
}

char console_getc(void)
{
    if (serial_has_data())
        return serial_read_char();
    return kbd_getchar();
}