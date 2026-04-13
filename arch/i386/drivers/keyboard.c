#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/vga.h>

// Scancode Set 1 - ASCII Karşılıkları
const char kbd_us_map[128] = {
    0,  27, '1', '2', '3', '4', '5', '6', '7', '8',    /* 9 */
  '9', '0', '-', '=', '\b',    /* Backspace */
  '\t',            /* Tab */
  'q', 'w', 'e', 'r',    /* 19 */
  't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',    /* Enter key */
    0,            /* 29   - Control */
  'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';',    /* 39 */
 '\'', '`',   0,        /* Left shift */
 '\\', 'z', 'x', 'c', 'v', 'b', 'n',            /* 49 */
  'm', ',', '.', '/',   0,                /* Right shift */
  '*',
    0,    /* Alt */
  ' ',    /* Space bar */
    0,    /* Caps lock */
    0,    /* 59 - F1 key ... > */
    0,   0,   0,   0,   0,   0,   0,   0,
    0,    /* < ... F10 */
    0,    /* 69 - Num lock*/
    0,    /* Scroll Lock */
    0,    /* Home key */
    0,    /* Up Arrow */
    0,    /* Page Up */
  '-',
    0,    /* Left Arrow */
    0,
    0,    /* Right Arrow */
  '+',
    0,    /* 79 - End key*/
    0,    /* Down Arrow */
    0,    /* Page Down */
    0,    /* Insert Key */
    0,    /* Delete Key */
    0,   0,   0,
    0,    /* F11 Key */
    0,    /* F12 Key */
    0,    /* All other keys are undefined */
};

static int shift_pressed = 0;

void keyboard_handler() {
    unsigned char scancode = inb(0x60);

    // Eğer en yüksek bit 1 ise (0x80), tuş bırakılmıştır (Break Code)
    if (scancode & 0x80) {
        unsigned char released_code = scancode & 0x7F; // Tuş numarasını al
        if (released_code == 0x2A || released_code == 0x36) {
            shift_pressed = 0;
        }
    } 
    // Tuşa basıldı (Make Code)
    else {
        // Shift tuşları (Left: 0x2A, Right: 0x36)
        if (scancode == 0x2A || scancode == 0x36) {
            shift_pressed = 1;
            return;
        }

        char ascii = kbd_us_map[scancode];
        
        if (ascii != 0) {
            // Basit Shift mantığı (Harfler için)
            if (shift_pressed && ascii >= 'a' && ascii <= 'z') {
                ascii -= 32; // Büyük harfe çevir
            }
            
            // Senin kprint_char veya print_char fonksiyonun
            extern void shell_putc(char c);
            shell_putc(ascii); 
        }
    }
}