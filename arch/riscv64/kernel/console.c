#include <arch/console.h>
#include <arch/sbi.h>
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
    /* No input driver in the bring-up kernel; SBI has no legacy getchar
     * under the modern DBCN extension either. */
    return '\0';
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
