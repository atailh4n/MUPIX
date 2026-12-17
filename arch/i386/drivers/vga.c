// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/vga.h>
#include <arch/memlayout.h>
#include <arch/serial.h>
#include <arch/io.h>

/*
 * The text buffer is physical 0xB8000, reached through the direct map.
 * The direct map marks the VGA/ROM window uncached (PCD).
 */
static unsigned char *terminal_buffer = (unsigned char *)phys_to_virt(VGA_PHYS);
static int cursor_x = 0;
static int cursor_y = 0;

static void update_cursor(int x, int y);

bool vga_mapping_ok(void)
{
    volatile unsigned char *cell = terminal_buffer + (80 * 25 - 1) * 2;
    const unsigned char saved = *cell;

    *cell = 0xA5;
    const bool ok = (*cell == 0xA5);
    *cell = saved;

    return ok;
}

/*
    Clears all of the screen
*/
void vga_clear_screen(void)
{
    for (int i = 0; i < 80 * 25; i++)
    {
        // Find the character's position (2-byte blocks)
        terminal_buffer[i * 2] = ' ';       // Character byte
        terminal_buffer[i * 2 + 1] = VGA_BLACK; // Color byte (Black background)
    }
    cursor_x = 0;
    cursor_y = 0;
    update_cursor(0, 0);
}

void scroll()
{
    // If cursor hasn't reached the bottom of the screen, do nothing
    if (cursor_y >= 25)
    {
        // 1. Copy all lines one up
        // Line 1 -> Line 0, Line 2 -> Line 1...
        for (int i = 0; i < 24 * 80; i++)
        {
            terminal_buffer[i * 2] = terminal_buffer[(i + 80) * 2];
            terminal_buffer[i * 2 + 1] = terminal_buffer[(i + 80) * 2 + 1];
        }

        // 2. Clear the last line (Line 24) with spaces
        for (int i = 24 * 80; i < 25 * 80; i++)
        {
            terminal_buffer[i * 2] = ' ';
            terminal_buffer[i * 2 + 1] = VGA_WHITE;
        }

        // 3. Keep cursor on the last line
        cursor_y = 24;
    }
}

/*
    For printing next index a char
    char c - a char to print
    unsigned char color - a color for printing char
*/
void print_char(const char c, unsigned char color)
{
    // 1. Backspace check
    if (c == '\b')
    {
        if (cursor_x > 0)
        {
            cursor_x--;
        }
        else if (cursor_y > 0)
        {
            cursor_y--;
            cursor_x = 79;
        }

        // Clear the character at the new cursor position with a space
        int offset = (cursor_y * 80 + cursor_x) * 2;
        terminal_buffer[offset] = ' '; // Space character
        terminal_buffer[offset + 1] = color;
    }
    // 2. Carriage return: back to column 0 of the same row.  The line
    //    editor redraws its line with "\r" + prompt + text, so without
    //    this every redraw would append instead of overwrite.
    else if (c == '\r')
    {
        cursor_x = 0;
    }
    // 3. Tab: advance to the next 8-column stop
    else if (c == '\t')
    {
        cursor_x = (cursor_x + 8) & ~7;
    }
    // 4. Newline check
    else if (c == '\n')
    {
        cursor_x = 0;
        cursor_y++;
    }
    // 5. Normal characters
    else
    {
        int offset = (cursor_y * 80 + cursor_x) * 2;
        terminal_buffer[offset] = c;
        terminal_buffer[offset + 1] = color;
        cursor_x++;
    }

    // Scroll if we reached the end of the screen
    if (cursor_x >= 80)
    {
        cursor_x = 0;
        cursor_y++;
    }

    scroll();

    // Update the physical cursor
    update_cursor(cursor_x, cursor_y);
}

/*
    For printing full text.
    char* str - chars to print
    unsigned char color - a color for printing char
*/
/*
    Kernel print.
    Very basic printing.
    @param str = Char array.
    @param color = VGA buffer color.
    @param ntrm = newline included or not, 1 and 0
*/
/*
    Kernel print character.
    @param chr = Char to print.
    @param color = VGA buffer color.
*/
static void update_cursor(int x, int y)
{
    unsigned short pos = y * 80 + x;

    // Send "Changing cursor position" command to VGA ports
    outb(0x3D4, 0x0F);
    outb(0x3D5, (unsigned char)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (unsigned char)((pos >> 8) & 0xFF));
}
