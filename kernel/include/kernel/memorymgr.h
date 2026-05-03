#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>
#include <stdint.h>

#define PAGE_PRESENT 0x1
#define PAGE_RW 0x2
#define PAGE_USER 0x4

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

// Initialization
void memory_init(void *arch_data);

// Kernel Heap Allocator (First-Fit)
void *kmalloc(size_t size);
void kfree(void *ptr);

// Debugging
void print_memory_map();

void pmm_init(void);
uint32_t pmm_alloc_frame(void);

#endif /* MEMORY_H */
