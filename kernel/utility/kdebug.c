// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * kernel/utility/kdebug.c - Minimal formatted output for debug builds.
 *
 * Linked only when CONFIG_DEBUG is on.  Supports the subset the kernel
 * diagnostics use: %s %c %d %i %u %x %X %p %%, with the l/ll/z length
 * modifiers.  Width/precision are deliberately not supported: a debug line
 * is a diagnostic, not an ABI.
 */
#include <kernel/debug.h>
#include <kernel/console.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef enum
{
    KDEBUG_LEN_NONE,
    KDEBUG_LEN_L,
    KDEBUG_LEN_LL,
    KDEBUG_LEN_Z,
} kdebug_len_t;

static void kdebug_put_uint64(uint64_t value, unsigned base, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[32];
    int n = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }
    while (value != 0)
    {
        tmp[n++] = digits[value % base];
        value /= base;
    }
    while (n > 0)
        console_putc(tmp[--n]);
}

static void kdebug_put_int64(int64_t value)
{
    if (value < 0)
    {
        console_putc('-');
        /* Negate without overflowing on INT64_MIN. */
        kdebug_put_uint64((uint64_t)(-(value + 1)) + 1u, 10, 0);
    }
    else
    {
        kdebug_put_uint64((uint64_t)value, 10, 0);
    }
}

void kdebug_printf(const char *fmt, ...)
{
    va_list ap;

    if (!fmt)
        return;
    va_start(ap, fmt);

    for (const char *p = fmt; *p; p++)
    {
        if (*p != '%')
        {
            console_putc(*p);
            continue;
        }

        p++;
        kdebug_len_t len = KDEBUG_LEN_NONE;
        for (;;)
        {
            if (*p == 'l')
            {
                len = (len == KDEBUG_LEN_L) ? KDEBUG_LEN_LL : KDEBUG_LEN_L;
                p++;
            }
            else if (*p == 'z')
            {
                len = KDEBUG_LEN_Z;
                p++;
            }
            else
            {
                break;
            }
        }

        switch (*p)
        {
        case 's':
        {
            const char *s = va_arg(ap, const char *);
            console_puts(s ? s : "(null)");
            break;
        }
        case 'c':
            console_putc((char)va_arg(ap, int));
            break;
        case 'd':
        case 'i':
            if (len == KDEBUG_LEN_LL)
                kdebug_put_int64((int64_t)va_arg(ap, long long));
            else if (len == KDEBUG_LEN_L)
                kdebug_put_int64((int64_t)va_arg(ap, long));
            else if (len == KDEBUG_LEN_Z)
                kdebug_put_int64((int64_t)va_arg(ap, ptrdiff_t));
            else
                kdebug_put_int64((int64_t)va_arg(ap, int));
            break;
        case 'u':
            if (len == KDEBUG_LEN_LL)
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned long long), 10, 0);
            else if (len == KDEBUG_LEN_L)
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned long), 10, 0);
            else if (len == KDEBUG_LEN_Z)
                kdebug_put_uint64((uint64_t)va_arg(ap, size_t), 10, 0);
            else
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned int), 10, 0);
            break;
        case 'x':
        case 'X':
            if (len == KDEBUG_LEN_LL)
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned long long), 16,
                                  *p == 'X');
            else if (len == KDEBUG_LEN_L)
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned long), 16,
                                  *p == 'X');
            else if (len == KDEBUG_LEN_Z)
                kdebug_put_uint64((uint64_t)va_arg(ap, size_t), 16, *p == 'X');
            else
                kdebug_put_uint64((uint64_t)va_arg(ap, unsigned int), 16,
                                  *p == 'X');
            break;
        case 'p':
            console_puts("0x");
            kdebug_put_uint64((uint64_t)(uintptr_t)va_arg(ap, void *), 16, 0);
            break;
        case '%':
            console_putc('%');
            break;
        case '\0':
            p--;
            break;
        default:
            console_putc('%');
            console_putc(*p);
            break;
        }
    }

    va_end(ap);
}
