#include <arch/console.h>
#include <arch/sbi.h>

/*
 * riscv64 console backend.  Newline is translated to CRLF because the
 * SBI console is a raw byte sink.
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
}

void arch_console_clear(void)
{
    /* The SBI console is a raw byte sink: there is nothing to clear. */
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
