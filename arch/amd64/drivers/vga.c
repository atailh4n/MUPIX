// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/vga.h>
#include <arch/io.h>
#include <arch/memlayout.h>

#define VGA_PHYS  0xB8000ULL
#define VGA_BLACK 0x00u

static int vga_enabled = 0;
static int cursor_x = 0;
static int cursor_y = 0;

static volatile uint8_t *vga_buf(void)
{
    return (volatile uint8_t *)phys_to_virt(VGA_PHYS);
}

void vga_enable(int enabled)
{
    vga_enabled = enabled ? 1 : 0;
}

int vga_is_enabled(void)
{
    return vga_enabled;
}

static void update_cursor(int x, int y)
{
    const uint16_t pos = (uint16_t)(y * 80 + x);
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t)(pos & 0xFFu));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t)((pos >> 8) & 0xFFu));
}

void vga_clear_screen(void)
{
    if (!vga_enabled)
        return;

    volatile uint8_t *buf = vga_buf();
    for (int i = 0; i < 80 * 25; i++)
    {
        buf[i * 2] = ' ';
        buf[i * 2 + 1] = VGA_BLACK;
    }
    cursor_x = 0;
    cursor_y = 0;
    update_cursor(0, 0);
}

static void vga_scroll(void)
{
    if (cursor_y < 25)
        return;

    volatile uint8_t *buf = vga_buf();
    for (int i = 0; i < 24 * 80; i++)
    {
        buf[i * 2] = buf[(i + 80) * 2];
        buf[i * 2 + 1] = buf[(i + 80) * 2 + 1];
    }
    for (int i = 24 * 80; i < 25 * 80; i++)
    {
        buf[i * 2] = ' ';
        buf[i * 2 + 1] = VGA_WHITE;
    }
    cursor_y = 24;
}

void print_char(char c, uint8_t color)
{
    if (!vga_enabled)
        return;

    volatile uint8_t *buf = vga_buf();
    if (c == '\b')
    {
        if (cursor_x > 0)
            cursor_x--;
        else if (cursor_y > 0)
        {
            cursor_y--;
            cursor_x = 79;
        }
        int off = (cursor_y * 80 + cursor_x) * 2;
        buf[off] = ' ';
        buf[off + 1] = color;
    }
    else if (c == '\r')
    {
        cursor_x = 0;
    }
    else if (c == '\t')
    {
        cursor_x = (cursor_x + 8) & ~7;
    }
    else if (c == '\n')
    {
        cursor_x = 0;
        cursor_y++;
    }
    else
    {
        int off = (cursor_y * 80 + cursor_x) * 2;
        buf[off] = (uint8_t)c;
        buf[off + 1] = color;
        cursor_x++;
    }

    if (cursor_x >= 80)
    {
        cursor_x = 0;
        cursor_y++;
    }
    vga_scroll();
    update_cursor(cursor_x, cursor_y);
}
