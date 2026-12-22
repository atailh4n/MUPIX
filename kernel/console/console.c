// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <kernel/klog.h>
#include <arch/console.h>
#include <arch/spinlock.h>

void console_init(void)
{
    arch_console_init();
    console_object_init();
    klog_init();
}

/*
 * The backend is shared by every CPU.  irqsave also makes this safe
 * against an interrupt handler that prints on the same CPU.  Lock order:
 * console_lock -> klog_lock (kmsg_emit_char below).
 */
static spinlock_t console_lock;

/* Caller holds console_lock. */
static void console_putc_unlocked(char c)
{
    kmsg_emit_char(c, 0x0F);
    arch_console_putc(c);
}

void console_putc(char c)
{
    uint32_t flags;
    spin_lock_irqsave(&console_lock, &flags);
    console_putc_unlocked(c);
    spin_unlock_irqrestore(&console_lock, flags);
}

/* One lock for the whole string: a line from one CPU is not interleaved
 * character by character with another CPU's line. */
void console_puts(const char *s)
{
    uint32_t flags;
    spin_lock_irqsave(&console_lock, &flags);
    for (size_t i = 0; s[i] != '\0'; i++)
        console_putc_unlocked(s[i]);
    spin_unlock_irqrestore(&console_lock, flags);
}

/*
 * Userspace-origin output: hardware only, never the kernel ring.
 *
 * This is the write(2) path of the console object.  Feeding it to kmsg would
 * make every log reader re-log what it prints (dmesg -> console -> ring ->
 * dmesg ...).  Userspace records belong to logd's protocol, not the kernel
 * ring; the kernel ring carries kernel-origin lines only.
 */
void console_write(const char *buf, size_t len)
{
    uint32_t flags;

    if (!buf)
        return;
    spin_lock_irqsave(&console_lock, &flags);
    for (size_t i = 0; i < len; i++)
        arch_console_putc(buf[i]);
    spin_unlock_irqrestore(&console_lock, flags);
}

void console_clear(void)
{
    uint32_t flags;
    spin_lock_irqsave(&console_lock, &flags);
    arch_console_clear();
    spin_unlock_irqrestore(&console_lock, flags);
}

void console_put_hex(uintptr_t value)
{
    static const char hex[] = "0123456789ABCDEF";

    uint32_t flags;
    spin_lock_irqsave(&console_lock, &flags);
    for (int i = (int)(sizeof(uintptr_t) * 8) - 4; i >= 0; i -= 4)
        console_putc_unlocked(hex[(value >> i) & 0xF]);
    spin_unlock_irqrestore(&console_lock, flags);
}

/* Unsigned decimal; 32-bit because i386 has no 64-bit division helper. */
void console_putdec(uint32_t value)
{
    char buf[10];
    int i = 0;
    uint32_t flags;

    spin_lock_irqsave(&console_lock, &flags);
    if (value == 0)
    {
        console_putc_unlocked('0');
    }
    else
    {
        while (value > 0)
        {
            buf[i++] = (char)('0' + value % 10);
            value /= 10;
        }
        while (i > 0)
            console_putc_unlocked(buf[--i]);
    }
    spin_unlock_irqrestore(&console_lock, flags);
}

char console_getc(void)
{
    return arch_console_getc();
}
