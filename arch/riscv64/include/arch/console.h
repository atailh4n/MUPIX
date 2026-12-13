#ifndef __ARCH_RISCV64_CONSOLE_H
#define __ARCH_RISCV64_CONSOLE_H

#include <stdint.h>

/*
 * Arch-local console for riscv64.  It talks to the SBI debug console and
 * deliberately does not use kernel/console/console.c, which is i386-coupled
 * to VGA and the 8250 serial port.
 */

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
void console_puthex(uint64_t value);
void console_putdec(uint64_t value);

#endif /* __ARCH_RISCV64_CONSOLE_H */
