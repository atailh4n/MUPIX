#ifndef KERNEL_CONSOLE_H
#define KERNEL_CONSOLE_H

#include <stdint.h>
#include <stddef.h>

/**
 * Console subsystem.
 *
 * Single, backend-agnostic output path for the kernel.  The generic
 * console owns locking, the kernel log ring and formatting; each arch
 * provides a tiny backend:
 *
 *   arch_console_init()      bring up the hardware (VGA+serial, SBI, ...)
 *   arch_console_putc(c)     write one character (no newline translation)
 *   arch_console_getc()      read one character, or block
 *
 * Nothing above the backend knows whether the output is VGA, an 8250
 * UART or an SBI debug console.
 */

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
/* Clear the console output device. */
void console_clear(void);
/* Prints sizeof(uintptr_t)*2 hex digits: 8 on i386, 16 on riscv64. */
void console_put_hex(uintptr_t value);
/* Prints an unsigned 32-bit value in decimal. */
void console_putdec(uint32_t value);
char console_getc(void);

/* ---- arch backend (implemented per architecture) ---- */
void arch_console_init(void);
void arch_console_putc(char c);
void arch_console_clear(void);
char arch_console_getc(void);

#endif /* KERNEL_CONSOLE_H */
