#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>
#include <stdint.h>

// Simple Memory Block Header
typedef struct MemoryBlock
{
    size_t size;
    int is_free;
    struct MemoryBlock *next;
} MemoryBlock;

// Initialization
void memory_init(void* arch_data);

// Kernel Heap Allocator (First-Fit)
void *kmalloc(size_t size);
void kfree(void *ptr);

// Debugging
void print_memory_map();

#endif /* MEMORY_H */
