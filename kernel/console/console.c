#include <kernel/console.h>
#include <kernel/config.h>
#include <arch/vga.h>
#include <arch/serial.h>
#include <arch/io.h>
#include <arch/keyboard.h>
#include <arch/spinlock.h>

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

/*
 * VGA and serial are shared by every CPU.  irqsave also makes this safe
 * against an interrupt handler that prints on the same CPU.  Lock order:
 * console_lock -> kmsg_lock (kmsg_emit_char below).
 */
static spinlock_t console_lock;

/* Caller holds console_lock. */
static void console_putc_unlocked(char c)
{
#if CONFIG_KMSG
    kmsg_emit_char(c, VGA_WHITE);
#endif
    serial_write_char(c);
    print_char(c, VGA_WHITE);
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

void console_put_hex(uint32_t value)
{
    static const char hex[] = "0123456789ABCDEF";

    uint32_t flags;
    spin_lock_irqsave(&console_lock, &flags);
    for (int i = 28; i >= 0; i -= 4)
        console_putc_unlocked(hex[(value >> i) & 0xF]);
    spin_unlock_irqrestore(&console_lock, flags);
}

char console_getc(void)
{
    if (serial_has_data())
        return serial_read_char();
    return kbd_getchar();
}