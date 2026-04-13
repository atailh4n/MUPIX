#include <arch/vga.h>
#include <arch/io.h>

unsigned char* terminal_buffer = (unsigned char*)VGA_ADDRESS;
unsigned int vga_index = 0;
int cursor_x = 0;
int cursor_y = 0;

/*
    Clears all of the screen
*/
void clear_screen(void) {
    for (int i = 0; i < 80 * 25; i++) {
        // Karakterin yerini bul (2 byte'lık bloklar halinde)
        terminal_buffer[i * 2] = ' ';           // Karakter byte'ı
        terminal_buffer[i * 2 + 1] = BLACK;     // Renk byte'ı (Siyah arka plan)
    }
    cursor_x = 0;
    cursor_y = 0;
    vga_index = 0;
    update_cursor(0, 0);
}

void scroll() {
    // Eğer imleç ekranın altına inmediyse bir şey yapma
    if (cursor_y >= 25) {
        // 1. Tüm satırları bir yukarı kopyala
        // Satır 1 -> Satır 0, Satır 2 -> Satır 1...
        for (int i = 0; i < 24 * 80; i++) {
            terminal_buffer[i * 2] = terminal_buffer[(i + 80) * 2];
            terminal_buffer[i * 2 + 1] = terminal_buffer[(i + 80) * 2 + 1];
        }

        // 2. En alt satırı (24. satır) boşlukla temizle
        for (int i = 24 * 80; i < 25 * 80; i++) {
            terminal_buffer[i * 2] = ' ';
            terminal_buffer[i * 2 + 1] = WHITE_COLOR;
        }

        // 3. İmleci son satırda tut
        cursor_y = 24;
    }
}

/*
    For printing next indx a char
    char c - a char to print
    unsigned char color - a color for printing char
*/
void print_char(char c, unsigned char color) {
    // 1. Backspace kontrolü
    if (c == '\b') {
        if (cursor_x > 0) {
            cursor_x--;
        } else if (cursor_y > 0) {
            cursor_y--;
            cursor_x = 79;
        }
        
        // Elmas basmak yerine oradaki karakteri 'boşluk' ile temizle
        int offset = (cursor_y * 80 + cursor_x) * 2;
        terminal_buffer[offset] = ' ';      // Boşluk karakteri
        terminal_buffer[offset + 1] = color; 
    }
    // 2. Yeni satır kontrolü
    else if (c == '\n') {
        cursor_x = 0;
        cursor_y++;
    }
    // 3. Normal karakterler (Sembol basma, harf bas!)
    else {
        int offset = (cursor_y * 80 + cursor_x) * 2;
        terminal_buffer[offset] = c;
        terminal_buffer[offset + 1] = color;
        cursor_x++;
    }

    // Ekranın sonuna geldiyse aşağı kaydır (Scrolling şimdilik basit tutalım)
    if (cursor_x >= 80) {
        cursor_x = 0;
        cursor_y++;
    }

    scroll();

    // EN KRİTİK NOKTA: Fiziksel imleci güncelle
    update_cursor(cursor_x, cursor_y);
}

/*
    For printing full text, actually print_char but recursively.
    char* str - chars to print
    unsigned char color - a color for printing char
*/
void print_string(char* str, unsigned char color) {
    for (int i = 0; str[i] != '\0'; i++) {
        print_char(str[i], color);
    }
}

/*
    Kernel print.
    Very basic printing.
    @param str = Char array.
    @param color = VGA buffer color.
    @param ntrm = null terminator included or not, 1 and 0
*/
void kprint(char* str, unsigned char color, char ntrm)
{
    print_string(str, color);
    if (ntrm == 1) print_char('\n', BLACK);
}

/*
    Kernel print.
    Very basic printing.
    @param str = Char array.
    @param color = VGA buffer color.
    @param ntrm = null terminator included or not, 1 and 0
*/
void kprint_char(char chr, unsigned char color)
{
    print_char(chr, color);
}

void update_cursor(int x, int y) {
    unsigned short pos = y * 80 + x;

    // VGA portlarına "İmleç konumunu değiştiriyorum" komutu gönderiyoruz
    outb(0x3D4, 0x0F);
    outb(0x3D5, (unsigned char)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (unsigned char)((pos >> 8) & 0xFF));
}