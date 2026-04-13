#include <arch/vga.h>
#include <arch/io.h>

unsigned char *terminal_buffer = (unsigned char *)VGA_ADDRESS;
unsigned int vga_index = 0;
int cursor_x = 0;
int cursor_y = 0;

/*
    Clears all of the screen
*/
void clear_screen(void)
{
    for (int i = 0; i < 80 * 25; i++)
    {
        // Find the character's position (2-byte blocks)
        terminal_buffer[i * 2] = ' ';       // Character byte
        terminal_buffer[i * 2 + 1] = BLACK; // Color byte (Black background)
    }
    cursor_x = 0;
    cursor_y = 0;
    vga_index = 0;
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
            terminal_buffer[i * 2 + 1] = WHITE_COLOR;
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
void print_char(char c, unsigned char color)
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
    // 2. Newline check
    else if (c == '\n')
    {
        cursor_x = 0;
        cursor_y++;
    }
    // 3. Normal characters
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
void print_string(char *str, unsigned char color)
{
    for (int i = 0; str[i] != '\0'; i++)
    {
        print_char(str[i], color);
    }
}

/*
    Kernel print.
    Very basic printing.
    @param str = Char array.
    @param color = VGA buffer color.
    @param ntrm = newline included or not, 1 and 0
*/
void kprint(char *str, unsigned char color, char ntrm)
{
    print_string(str, color);
    if (ntrm == 1)
        print_char('\n', BLACK);
}

void kprint_hex(uint32_t n, uint8_t color)
{
    char hex_chars[] = "0123456789ABCDEF";
    char buffer[11]; // "0x" + 8 chars + null

    buffer[0] = '0';
    buffer[1] = 'x';

    for (int i = 7; i >= 0; i--)
    {
        buffer[i + 2] = hex_chars[n & 0xF];
        n >>= 4;
    }
    buffer[10] = '\0';

    kprint(buffer, color, 0); // 0 so we don't force a newline every time
}

/*
    Kernel print character.
    @param chr = Char to print.
    @param color = VGA buffer color.
*/
void kprint_char(char chr, unsigned char color)
{
    print_char(chr, color);
}

void update_cursor(int x, int y)
{
    unsigned short pos = y * 80 + x;

    // Send "Changing cursor position" command to VGA ports
    outb(0x3D4, 0x0F);
    outb(0x3D5, (unsigned char)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (unsigned char)((pos >> 8) & 0xFF));
}
