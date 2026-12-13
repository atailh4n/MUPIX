// libc/src/stdio.c
#include <stdarg.h>
#include <stdint.h>

// Syscall number 1: print (ebx=string, ecx=color, edx=newline)
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);

static char print_buffer[256];
static int print_buffer_idx = 0;

static void flush_buffer(void)
{
    if (print_buffer_idx > 0)
    {
        print_buffer[print_buffer_idx] = '\0';
        syscall(1, (uintptr_t)print_buffer, 15, 0);
        print_buffer_idx = 0;
    }
}

static void putchar_int(char c)
{
    if (c == '\n' || print_buffer_idx >= 255)
    {
        flush_buffer();
        if (c == '\n')
        {
            // Send newline separately or add to buffer
            syscall(1, (uintptr_t)"\n", 15, 0);
        }
    }
    else
    {
        print_buffer[print_buffer_idx++] = c;
    }
}

static void print_string(const char *str)
{
    while (*str)
        putchar_int(*str++);
    syscall(1, (uintptr_t)str, 15, 0);
}

static void print_hex(uint32_t num)
{
    char buf[9];
    const char hex[] = "0123456789ABCDEF";
    buf[8] = '\0';
    for (int i = 7; i >= 0; i--)
    {
        buf[i] = hex[num & 0xF];
        num >>= 4;
    }
    print_string(buf);
}

static void print_dec(int num)
{
    char buf[12];
    int i = 0;
    int is_negative = 0;

    if (num < 0)
    {
        is_negative = 1;
        num = -num;
    }

    do
    {
        buf[i++] = '0' + (num % 10);
        num /= 10;
    } while (num > 0);

    if (is_negative)
    {
        buf[i++] = '-';
    }

    for (int j = i - 1; j >= 0; j--)
    {
        putchar_int(buf[j]);
    }
}

int printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);

    for (const char *p = format; *p; p++)
    {
        if (*p == '%')
        {
            p++;
            switch (*p)
            {
            case 's':
                print_string(va_arg(args, const char *));
                break;
            case 'd':
                print_dec(va_arg(args, int));
                break;
            case 'x':
                print_hex(va_arg(args, uint32_t));
                break;
            case 'c':
                putchar_int((char)va_arg(args, int));
                break;
            case '%':
                putchar_int('%');
                break;
            default:
                putchar_int('%');
                putchar_int(*p);
                break;
            }
        }
        else if (*p == '\n')
        {
            putchar_int('\n');
        }
        else
        {
            putchar_int(*p);
        }
    }

    va_end(args);
    flush_buffer();
    return 0;
}

int putchar(int c)
{
    putchar_int(c);
    return c;
}

int puts(const char *str)
{
    print_string(str);
    putchar_int('\n');
    return 0;
}