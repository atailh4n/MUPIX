// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/stdio.c
#include <stdarg.h>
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
