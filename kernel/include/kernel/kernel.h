#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <arch/vga.h>

/**
 * Generic Kernel Declarations
 * 
 * This file contains generic kernel functions and structures that
 * are platform-independent.
 */

/* Generic kernel print functions (mapped to arch-specific TTY/VGA) */
void kprint(char *str, uint8_t color, char newline);
void kprint_char(char c, uint8_t color);
void kprint_hex(uint32_t n, uint8_t color);
void clear_screen(void);

/* TTY initialization */
void tty_init(void);

/* Shell initialization */
void shell_init(void);
void shell_putc(char c);

/* Architecture-specific idle */
void arch_idle(void);

#endif
