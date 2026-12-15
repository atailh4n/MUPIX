#ifndef VGA_H
#define VGA_H

#include <stdint.h>

#define VGA_ADDRESS 0xB8000


#define VGA_BLACK       0
#define VGA_GREEN       2
#define VGA_RED         4
#define VGA_LIGHT_GRAY  7
#define VGA_DARK_GRAY   8
#define VGA_YELLOW      14
#define VGA_WHITE       15


extern unsigned char *terminal_buffer;
extern unsigned int vga_index;


void print_char(char str, unsigned char color);
void vga_clear_screen(void);
void update_cursor(int x, int y);

#endif
