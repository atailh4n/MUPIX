#include <kernel/tty.h>
#include <arch/vga.h>
#include <arch/keyboard.h>

void tty_init() {
    clear_screen();
    kprint("TTY Initialized", WHITE_COLOR, 1);
}

void tty_putc(char c) {
    print_char(c, WHITE_COLOR);
}

void tty_puts(char *s) {
    for (int i = 0; s[i] != '\0'; i++) {
        tty_putc(s[i]);
    }
}

char tty_getc() {
    return kbd_getchar();
}
