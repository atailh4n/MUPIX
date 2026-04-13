#ifndef _STDLIB_H
#define _STDLIB_H

#include <stddef.h>

void itoa(int n, char* s);

// Standard memory allocation functions
// In MUPIX, these currently call kmalloc/kfree
void *malloc(size_t size);
void free(void *ptr);

#endif
