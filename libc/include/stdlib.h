#ifndef _STDLIB_H
#define _STDLIB_H

#include "stdint.h"
#include <stddef.h>

void itoa(int n, char *s);

// Standard memory allocation functions
// In MUPIX, these currently call kmalloc/kfree
void *malloc(size_t size);
void free(void *ptr);

void syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c);

#endif
