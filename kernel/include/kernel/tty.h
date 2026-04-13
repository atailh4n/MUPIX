#ifndef TTY_H
#define TTY_H

#include <stdint.h>

void tty_init();
void tty_putc(char c);
void tty_puts(char *s);
char tty_getc();

#endif
