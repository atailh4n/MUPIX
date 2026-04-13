#include <kernel/memorymgr.h>
#include <stdlib.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <stdio.h>

static MemoryBlock *free_list = NULL;

void memory_init(void* arch_data) {
    multiboot_info_t* mbi = (multiboot_info_t*)arch_data;
    
    if (!(mbi->flags & 0x40)) {
        kprint("ERROR: Multiboot MMap not provided!", RED, 1);
        return;
    }

    mmap_entry_t* mmap = (mmap_entry_t*)mbi->mmap_addr;
    uint32_t mmap_end = mbi->mmap_addr + mbi->mmap_length;

    while ((uint32_t)mmap < mmap_end) {
        // Type 1 is usable RAM
        // We initialize the heap in the first usable block above 2MB
        if (mmap->type == 1 && mmap->base_addr_low >= 0x200000) {
            uint32_t base = (mmap->base_addr_low + 3) & ~3;
            uint32_t end = mmap->base_addr_low + mmap->length_low;
            
            if (base + sizeof(MemoryBlock) < end) {
                free_list = (MemoryBlock *)base;
                uint32_t total_size = (end - base) & ~3;
                free_list->size = total_size - sizeof(MemoryBlock);
                free_list->is_free = 1;
                free_list->next = NULL;
                
                kprint("Heap initialized at 0x200000", GREEN, 1);
                break; 
            }
        }
        mmap = (mmap_entry_t*)((uint32_t)mmap + mmap->size + 4);
    }
}

void *kmalloc(size_t size) {
    // Align requested size to 4 bytes
    size = (size + 3) & ~3;

    MemoryBlock *curr = free_list;
    while (curr) {
        if (curr->is_free && curr->size >= size) {
            // Split block if there's enough space for another block header + some data
            // We need at least sizeof(MemoryBlock) + 4 bytes for the next block
            if (curr->size >= size + sizeof(MemoryBlock) + 4) {
                MemoryBlock *new_block = (MemoryBlock *)((uint8_t*)curr + sizeof(MemoryBlock) + size);
                new_block->size = curr->size - size - sizeof(MemoryBlock);
                new_block->is_free = 1;
                new_block->next = curr->next;
                
                curr->size = size;
                curr->next = new_block;
            }
            curr->is_free = 0;
            return (void*)((uint8_t*)curr + sizeof(MemoryBlock));
        }
        curr = curr->next;
    }
    
    kprint("kmalloc: Out of memory!", RED, 1);
    return NULL;
}

void kfree(void *ptr) {
    if (!ptr) return;

    MemoryBlock *block = (MemoryBlock *)((uint8_t*)ptr - sizeof(MemoryBlock));
    block->is_free = 1;

    // Simple Coalescing: merge adjacent free blocks
    MemoryBlock *curr = free_list;
    while (curr) {
        if (curr->is_free && curr->next && curr->next->is_free) {
            curr->size += sizeof(MemoryBlock) + curr->next->size;
            curr->next = curr->next->next;
            // Don't advance curr, try merging with the new next
        } else {
            curr = curr->next;
        }
    }
}

void print_memory_map() {
    MemoryBlock *curr = free_list;
    char buf[32];
    kprint("--- Memory Map ---", YELLOW, 1);
    while (curr) {
        kprint("Block at ", WHITE_COLOR, 0);
        itoa((uint32_t)curr, buf);
        kprint(buf, WHITE_COLOR, 0);
        kprint(", Size: ", WHITE_COLOR, 0);
        itoa(curr->size, buf);
        kprint(buf, WHITE_COLOR, 0);
        if (curr->is_free) {
            kprint(" [FREE]", GREEN, 1);
        } else {
            kprint(" [USED]", RED, 1);
        }
        curr = curr->next;
    }
    kprint("------------------", YELLOW, 1);
}
