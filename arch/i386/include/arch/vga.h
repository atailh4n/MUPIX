#ifndef VGA_H
#define VGA_H

#include <stdint.h>

#define VGA_ADDRESS 0xB8000   

#define BLACK 0
#define GREEN 2
#define RED 4
#define YELLOW 14
#define WHITE_COLOR 15

extern unsigned char* terminal_buffer; 
extern unsigned int vga_index; 

void print_string(char* str, unsigned char color);
void kprint(char* str, uint8_t color, char newline);
void kprint_char(char c, uint8_t color);
void clear_screen(void);
void update_cursor(int x, int y);

#endif
