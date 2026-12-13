#include <arch/console.h>
#include <arch/keyboard.h>
#include <arch/serial.h>
#include <arch/vga.h>

/*
 * i386 console backend.  Output order is serial then VGA, exactly as the
 * old monolithic console did, so existing transcripts are unchanged.
 */

void arch_console_init(void)
{
    serial_init();
    vga_clear_screen();
}

void arch_console_putc(char c)
{
    serial_write_char(c);
    print_char(c, VGA_WHITE);
}

void arch_console_clear(void)
{
    vga_clear_screen();
}

char arch_console_getc(void)
{
    if (serial_has_data())
        return serial_read_char();
    return kbd_getchar();
}
