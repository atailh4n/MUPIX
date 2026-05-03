#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/vga.h>
#include <arch/idt.h>

#define KBD_BUFFER_SIZE 128

char kbd_buffer[KBD_BUFFER_SIZE];
int kbd_buffer_head = 0;
int kbd_buffer_tail = 0;

void kbd_putc(char c)
{
    int next = (kbd_buffer_head + 1) % KBD_BUFFER_SIZE;
    if (next != kbd_buffer_tail)
    {
        kbd_buffer[kbd_buffer_head] = c;
        kbd_buffer_head = next;
    }
}

char kbd_getchar()
{
    if (kbd_buffer_head == kbd_buffer_tail)
    {
        return 0;
    }
    char c = kbd_buffer[kbd_buffer_tail];
    kbd_buffer_tail = (kbd_buffer_tail + 1) % KBD_BUFFER_SIZE;
    return c;
}

// Scancode Set 1 - ASCII Equivalents
const char kbd_us_map[128] = {
    0,
    27,
    '1',
    '2',
    '3',
    '4',
    '5',
    '6',
    '7',
    '8', /* 9 */
    '9',
    '0',
    '-',
    '=',
    '\b', /* Backspace */
    '\t', /* Tab */
    'q',
    'w',
    'e',
    'r', /* 19 */
    't',
    'y',
    'u',
    'i',
    'o',
    'p',
    '[',
    ']',
    '\n', /* Enter key */
    0,    /* 29   - Control */
    'a',
    's',
    'd',
    'f',
    'g',
    'h',
    'j',
    'k',
    'l',
    ';', /* 39 */
    '\'',
    '`',
    0, /* Left shift */
    '\\',
    'z',
    'x',
    'c',
    'v',
    'b',
    'n', /* 49 */
    'm',
    ',',
    '.',
    '/',
    0, /* Right shift */
    '*',
    0,   /* Alt */
    ' ', /* Space bar */
    0,   /* Caps lock */
    0,   /* 59 - F1 key ... > */
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0, /* < ... F10 */
    0, /* 69 - Num lock*/
    0, /* Scroll Lock */
    0, /* Home key */
    0, /* Up Arrow */
    0, /* Page Up */
    '-',
    0, /* Left Arrow */
    0,
    0, /* Right Arrow */
    '+',
    0, /* 79 - End key*/
    0, /* Down Arrow */
    0, /* Page Down */
    0, /* Insert Key */
    0, /* Delete Key */
    0,
    0,
    0,
    0, /* F11 Key */
    0, /* F12 Key */
    0, /* All other keys are undefined */
};

static int shift_pressed = 0;

void keyboard_handler(struct regs *r)
{
    (void)r;
    unsigned char scancode = inb(0x60);

    // If the highest bit is 1 (0x80), the key is released (Break Code)
    if (scancode & 0x80)
    {
        unsigned char released_code = scancode & 0x7F; // Get key number
        if (released_code == 0x2A || released_code == 0x36)
        {
            shift_pressed = 0;
        }
    }
    // Key pressed (Make Code)
    else
    {
        // Shift keys (Left: 0x2A, Right: 0x36)
        if (scancode == 0x2A || scancode == 0x36)
        {
            shift_pressed = 1;
            return;
        }

        char ascii = kbd_us_map[scancode];

        if (ascii != 0)
        {
            // Simple Shift logic (for letters)
            if (shift_pressed && ascii >= 'a' && ascii <= 'z')
            {
                ascii -= 32; // Convert to uppercase
            }

            kbd_putc(ascii);
        }
    }
}

// Add at the bottom of keyboard.c
int keyboard_has_data(void)
{
    return kbd_buffer_head != kbd_buffer_tail;
}

char keyboard_read_char(void)
{
    if (kbd_buffer_head == kbd_buffer_tail)
    {
        return 0;
    }
    char c = kbd_buffer[kbd_buffer_tail];
    kbd_buffer_tail = (kbd_buffer_tail + 1) % KBD_BUFFER_SIZE;
    return c;
}