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

typedef struct
{
    uint32_t start;
    uint32_t end;
} region_t;

#define MAX_REGIONS 32
static region_t regions[MAX_REGIONS];
static int region_count = 0;

// Initialization
void memory_init(void *arch_data);

// Kernel Heap Allocator (First-Fit)
void *kmalloc(size_t size);
void kfree(void *ptr);

// Debugging
void print_memory_map();

#endif /* MEMORY_H */
