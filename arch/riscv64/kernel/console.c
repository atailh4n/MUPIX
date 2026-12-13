#include <arch/console.h>
#include <arch/sbi.h>

void console_init(void)
{
    sbi_console_init();
}

void console_putc(char c)
{
    if (c == '\n')
        sbi_console_putc('\r');
    sbi_console_putc(c);
}

void console_puts(const char *s)
{
    while (*s)
        console_putc(*s++);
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

void console_putdec(uint64_t value)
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
