#ifndef KERNEL_KMALLOC_H
#define KERNEL_KMALLOC_H

#include <stddef.h>
#include <stdint.h>

/**
 * Kernel heap default size used when the caller does not know how much
 * memory is safe to consume (e.g. early boot before policy tuning).
 */
#define KMALLOC_DEFAULT_SIZE (4 * 1024 * 1024)

typedef struct kmalloc_block {
    size_t size;
    int is_free;
    struct kmalloc_block *next;
} kmalloc_block_t;

void kmalloc_init(size_t heap_size);
void *kmalloc(size_t size);
void kfree(void *ptr);

#endif
