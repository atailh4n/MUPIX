// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/spinlock.h>
#include <stdint.h>

#define KBD_BUFFER_SIZE 256

static char kbd_buffer[KBD_BUFFER_SIZE];
static int kbd_head;
static int kbd_tail;
static spinlock_t kbd_lock = SPINLOCK_INIT;

static int shift_pressed;
static int ctrl_pressed;
static int alt_pressed;
static int caps_lock;
static int e0_prefix;

static void kbd_putc(char c)
{
    uint32_t flags;
    spin_lock_irqsave(&kbd_lock, &flags);
    const int next = (kbd_head + 1) % KBD_BUFFER_SIZE;
    if (next != kbd_tail)
    {
        kbd_buffer[kbd_head] = c;
        kbd_head = next;
    }
    spin_unlock_irqrestore(&kbd_lock, flags);
}

char kbd_getchar(void)
{
    uint32_t flags;
    spin_lock_irqsave(&kbd_lock, &flags);
    char c = 0;
    if (kbd_head != kbd_tail)
    {
        c = kbd_buffer[kbd_tail];
        kbd_tail = (kbd_tail + 1) % KBD_BUFFER_SIZE;
    }
    spin_unlock_irqrestore(&kbd_lock, flags);
    return c;
}

void kbd_init(void)
{
    /* Drain any stale scancodes left by BIOS/UEFI (bounded for real PCs). */
    for (int i = 0; i < 64; i++)
    {
        uint8_t status = inb(0x64);
        if (status == 0xFF || !(status & 0x01))
            break;
        (void)inb(0x60);
    }
}

static const char kbd_us_map[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ',
    0,0,0,0,0,0,0,0,0,0,0,0,0, '0',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

static const char kbd_us_map_shift[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ',
    0,0,0,0,0,0,0,0,0,0,0,0,0, '0',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

void kbd_handle_irq(void)
{
    const uint8_t sc = inb(0x60);

    if (sc == 0xE0)
    {
        e0_prefix = 1;
        return;
    }

    if (e0_prefix)
    {
        e0_prefix = 0;
        if (sc & 0x80)
        {
            const uint8_t code = sc & 0x7F;
            if (code == 0x1D) ctrl_pressed = 0;
            else if (code == 0x38) alt_pressed = 0;
            return;
        }
        if (sc == 0x1D) { ctrl_pressed = 1; return; }
        if (sc == 0x38) { alt_pressed = 1; return; }
        if (sc == 0x1C) { kbd_putc('\n'); return; } /* keypad Enter */
        if (sc == 0x35) { kbd_putc('/'); return; }  /* keypad / */
        /* ANSI arrow/home/end/delete sequences for line editor. */
        if (sc == 0x48) { kbd_putc(27); kbd_putc('['); kbd_putc('A'); return; }
        if (sc == 0x50) { kbd_putc(27); kbd_putc('['); kbd_putc('B'); return; }
        if (sc == 0x4D) { kbd_putc(27); kbd_putc('['); kbd_putc('C'); return; }
        if (sc == 0x4B) { kbd_putc(27); kbd_putc('['); kbd_putc('D'); return; }
        return;
    }

    if (sc & 0x80)
    {
        const uint8_t code = sc & 0x7F;
        if (code == 0x2A || code == 0x36) shift_pressed = 0;
        else if (code == 0x1D) ctrl_pressed = 0;
        else if (code == 0x38) alt_pressed = 0;
        return;
    }

    if (sc == 0x2A || sc == 0x36) { shift_pressed = 1; return; }
    if (sc == 0x1D) { ctrl_pressed = 1; return; }
    if (sc == 0x38) { alt_pressed = 1; return; }
    if (sc == 0x3A) { caps_lock = !caps_lock; return; }

    char ascii = shift_pressed ? kbd_us_map_shift[sc] : kbd_us_map[sc];
    if (ascii == 0)
        return;

    if (caps_lock && ascii >= 'a' && ascii <= 'z')
        ascii = (char)(ascii - 32);
    else if (caps_lock && ascii >= 'A' && ascii <= 'Z')
        ascii = (char)(ascii + 32);

    if (ctrl_pressed && ((ascii >= 'a' && ascii <= 'z') ||
                         (ascii >= 'A' && ascii <= 'Z')))
    {
        char lower = (ascii >= 'A' && ascii <= 'Z') ? (char)(ascii + 32) : ascii;
        ascii = (char)(lower - 'a' + 1);
    }

    (void)alt_pressed;
    kbd_putc(ascii);
}
