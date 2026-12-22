// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/stdio.c
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

/*
 * Output goes through fd 1 (write), not the print syscall: that is what
 * makes classic redirection (dup2(file, 1)) capture printf() output.  The
 * console object installed at fd 1 prints it to the console when it is
 * not redirected.
 */

static char print_buffer[256];
static int print_buffer_idx = 0;

static void flush_buffer(void)
{
    if (print_buffer_idx > 0)
    {
        write(1, print_buffer, print_buffer_idx);
        print_buffer_idx = 0;
    }
}

/*
 * Flush a partial line.  exit() calls this before the exit syscall, so a
 * program that ends without a final newline still delivers its output.
 * (The buffer is line-buffered: a whole line leaves in ONE write call.)
 */
void stdio_flush(void)
{
    flush_buffer();
}

static void putchar_int(char c)
{
    if (print_buffer_idx >= (int)sizeof(print_buffer) - 1)
        flush_buffer();
    print_buffer[print_buffer_idx++] = c;
    /*
     * The newline belongs to the line it ends: flushing before storing it
     * split every line into a payload write and a separate "\n" write,
     * which let another process's output land between them.
     */
    if (c == '\n')
        flush_buffer();
}

static void print_string(const char *str)
{
    while (*str)
        putchar_int(*str++);
}

/* Emit @n bytes padded to @width: @pad on the left, or spaces on the right
 * when @left is set (the printf '-' flag). */
static void print_field(const char *s, unsigned n, unsigned width,
                        char pad, int left)
{
    if (!left)
    {
        while (width > n)
        {
            putchar_int(pad);
            width--;
        }
    }
    for (unsigned i = 0; i < n; i++)
        putchar_int(s[i]);
    if (left)
    {
        while (width > n)
        {
            putchar_int(' ');
            width--;
        }
    }
}

static void print_string_field(const char *str, unsigned width, int left)
{
    unsigned n = 0;

    if (!str)
        str = "(null)";
    while (str[n])
        n++;
    print_field(str, n, width, ' ', left);
}

/*
 * 64-bit conversions without 64-bit division: an i386 userspace link does
 * not provide the compiler-rt __udivdi3/__umoddi3 builtins, so decimal
 * output subtracts precomputed powers of ten and hexadecimal output shifts.
 */
static void print_dec64(uint64_t value, unsigned width, char pad, int left)
{
    static const uint64_t powers[] = {
        10000000000000000000ull, 1000000000000000000ull,
        100000000000000000ull,   10000000000000000ull,
        1000000000000000ull,     100000000000000ull,
        10000000000000ull,       1000000000000ull,
        100000000000ull,         10000000000ull,
        1000000000ull,           100000000ull,
        10000000ull,             1000000ull,
        100000ull,               10000ull,
        1000ull,                 100ull,
        10ull,                   1ull,
    };
    const unsigned count = (unsigned)(sizeof(powers) / sizeof(powers[0]));
    char buf[20];
    unsigned n = 0;
    int started = 0;

    for (unsigned i = 0; i < count; i++)
    {
        unsigned digit = 0;
        while (value >= powers[i])
        {
            value -= powers[i];
            digit++;
        }
        if (digit || started || i + 1u == count)
        {
            buf[n++] = (char)('0' + (int)digit);
            started = 1;
        }
    }
    print_field(buf, n, width, pad, left);
}

static void print_hex64(uint64_t value, unsigned width, char pad, int left)
{
    static const char digits[] = "0123456789ABCDEF";
    char buf[16];
    unsigned n = 0;
    do
    {
        buf[n++] = digits[value & 0xFu];
        value >>= 4;
    } while (value);
    for (unsigned i = 0; i < n / 2; i++)
    {
        const char t = buf[i];
        buf[i] = buf[n - 1u - i];
        buf[n - 1u - i] = t;
    }
    print_field(buf, n, width, pad, left);
}

static void print_signed64(int64_t value, unsigned width, char pad, int left)
{
    if (value < 0)
    {
        putchar_int('-');
        if (width)
            width--;
        print_dec64((uint64_t)(-(value + 1)) + 1u, width, pad, left);
    }
    else
    {
        print_dec64((uint64_t)value, width, pad, left);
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
            const char *start = p++;
            int left = 0;
            int zero = 0;
            unsigned width = 0;

            if (*p == '-')
            {
                left = 1;
                p++;
            }
            if (*p == '0')
                zero = 1;
            while (*p >= '0' && *p <= '9')
            {
                if (width < 32)
                    width = width * 10 + (unsigned)(*p - '0');
                p++;
            }
            if (width > 32)
                width = 32;
            /* '-' wins over '0': left-justified fields use spaces. */
            const char pad = (zero && !left) ? '0' : ' ';
            unsigned lcount = 0;
            int zflag = 0;
            while (*p == 'l')
            {
                lcount++;
                p++;
            }
            if (*p == 'z')
            {
                zflag = 1;
                p++;
            }
            switch (*p)
            {
            case 's':
                print_string_field(va_arg(args, const char *), width, left);
                break;
            case 'd':
            {
                int64_t v;
                if (zflag)
                    v = (int64_t)va_arg(args, ptrdiff_t);
                else if (lcount >= 2)
                    v = (int64_t)va_arg(args, long long);
                else if (lcount == 1)
                    v = (int64_t)va_arg(args, long);
                else
                    v = (int64_t)va_arg(args, int);
                print_signed64(v, width, pad, left);
                break;
            }
            case 'u':
            {
                uint64_t v;
                if (zflag)
                    v = (uint64_t)va_arg(args, size_t);
                else if (lcount >= 2)
                    v = (uint64_t)va_arg(args, unsigned long long);
                else if (lcount == 1)
                    v = (uint64_t)va_arg(args, unsigned long);
                else
                    v = (uint64_t)va_arg(args, unsigned int);
                print_dec64(v, width, pad, left);
                break;
            }
            case 'x':
            {
                uint64_t v;
                unsigned type_size;
                if (zflag)
                {
                    v = (uint64_t)va_arg(args, size_t);
                    type_size = (unsigned)sizeof(size_t);
                }
                else if (lcount >= 2)
                {
                    v = (uint64_t)va_arg(args, unsigned long long);
                    type_size = (unsigned)sizeof(unsigned long long);
                }
                else if (lcount == 1)
                {
                    v = (uint64_t)va_arg(args, unsigned long);
                    type_size = (unsigned)sizeof(unsigned long);
                }
                else
                {
                    v = (uint64_t)va_arg(args, unsigned int);
                    type_size = (unsigned)sizeof(unsigned int);
                }
                /* Keep the original eight-digit PCI/address format for %x. */
                unsigned w = width;
                char xpad = pad;
                if (w == 0)
                {
                    w = type_size * 2u;
                    xpad = '0';
                }
                print_hex64(v, w, xpad, left);
                break;
            }
            case 'c':
                putchar_int((char)va_arg(args, int));
                break;
            case '%':
                putchar_int('%');
                break;
            default:
                /* Unknown argument types cannot be skipped safely. */
                print_string(start);
                va_end(args);
                return -1;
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
