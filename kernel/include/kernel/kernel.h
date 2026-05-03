#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>
#include <stddef.h>

// Color definitions (standardized for now)
#define BLACK 0
#define GREEN 2
#define RED 4
#define YELLOW 14
#define WHITE_COLOR 15

extern uint32_t *kernel_page_dir;

// Generic kernel print functions
void kprint(char *str, uint8_t color, char newline);
void kprint_char(char c, uint8_t color);
void clear_screen(void);

// Shell initialization
void shell_init(void);
void shell_putc(char c);

// Arch-specific functions
void arch_idle(void);
void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

#endif
