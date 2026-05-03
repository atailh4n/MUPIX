#ifndef _STDIO_H
#define _STDIO_H

#include <stddef.h>
#include <stdint.h>

// MUPIX uses kprint for now, but we can provide a wrapper or just the declaration
void kprint(char *str, uint8_t color, char newline);
void kprint_char(char c, uint8_t color);
int printf(const char *format, ...);

#endif
