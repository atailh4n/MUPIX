#ifndef VGA_H
#define VGA_H

#include <stdint.h>

#define VGA_ADDRESS 0xB8000

#define BLACK 0
#define GREEN 2
#define RED 4
#define LIGHT_GRAY 7
#define DARK_GRAY 8
#define YELLOW 14
#define WHITE_COLOR 15

extern unsigned char *terminal_buffer;
extern unsigned int vga_index;

void print_string(char *str, unsigned char color);
void kprint(char *str, unsigned char color, char ntrm);
void kprint_hex(uint32_t n, uint8_t color);
void print_char(char str, unsigned char color);
void clear_screen(void);
void update_cursor(int x, int y);

#endif
