#ifndef KERNEL_CONSOLE_H
#define KERNEL_CONSOLE_H

#include <stdint.h>
#include <stddef.h>

/**
 * Console subsystem.
 *
 * Single, backend-agnostic output path for the kernel. Backends (VGA text
 * mode, serial, future framebuffer) register through this interface so
 * higher-level code never touches a specific device.
 */

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
void console_put_hex(uint32_t value);
char console_getc(void);

#endif /* KERNEL_CONSOLE_H */