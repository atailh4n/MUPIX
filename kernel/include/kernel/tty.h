#ifndef TTY_H
#define TTY_H

#include <stdint.h>

void tty_init();
void tty_putc(const char c);
void tty_puts(const char *s);
char tty_getc();

#endif
