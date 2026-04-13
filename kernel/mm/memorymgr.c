#include "kernel/memorymgr.h"
#include "stdlib.h"
#include "arch/vga.h"
#include "arch/multiboot.h"
#include "stdio.h"

static MemoryBlock *free_list = NULL;
static uint32_t heap_initialized = 0;

extern uint32_t kernel_end_final;

// ---------------- DEBUG HELPERS ----------------

static void debug_print_u32(const char *label, uint32_t val)
{
    char buf[32];
    kprint(label, WHITE_COLOR, 0);
    kprint(": 0x", WHITE_COLOR, 0);
    itoa(val, buf);
    kprint(buf, WHITE_COLOR, 1);
}

static void panic(const char *msg)
{
    kprint("[KERNEL PANIC] ", RED, 0);
    kprint(msg, RED, 1);
    while (1)
    {
    }
}

// ---------------- INIT ----------------

void memory_init(void *arch_data)
{
    multiboot_info_t *mbi = (multiboot_info_t *)arch_data;

    kprint("Initializing memory manager...", YELLOW, 1);

    // DEBUG: multiboot info
    debug_print_u32("MBI flags", mbi->flags);
    debug_print_u32("MMap addr", mbi->mmap_addr);
    debug_print_u32("MMap length", mbi->mmap_length);

    if (!(mbi->flags & (1 << 6)))
    {
        panic("Multiboot mmap not provided!");
    }

    mmap_entry_t *mmap = (mmap_entry_t *)(uint32_t)mbi->mmap_addr;
    uint32_t mmap_end = mbi->mmap_addr + mbi->mmap_length;

    MemoryBlock *last = NULL;

    uint32_t heap_start_threshold = (kernel_end_final + 0xFFF) & ~0xFFF;

    while ((uint32_t)mmap < mmap_end)
    {
        debug_print_u32("Region base", mmap->base_addr_low);
        debug_print_u32("Region len", mmap->length_low);
        debug_print_u32("Region type", mmap->type);

        // usable RAM
        if (mmap->type == 1)
        {
            uint32_t region_start = mmap->base_addr_low;
            uint32_t region_end = region_start + mmap->length_low;

            // If the region ends before the kernel heap starts, skip it
            if (region_end <= heap_start_threshold)
            {
                // Go to next mmap entry
            }
            else
            {
                // If the region starts before our kernel but ends after it,
                // we shrink the region to start at the threshold.
                if (region_start < heap_start_threshold)
                {
                    region_start = heap_start_threshold;
                }

                // Force 4-byte alignment
                region_start = (region_start + 3) & ~3;

                // If there is still space left in the region after shrinking
                if (region_end > region_start + sizeof(MemoryBlock) + 1024)
                {
                    MemoryBlock *block = (MemoryBlock *)region_start;
                    block->size = (region_end - region_start - sizeof(MemoryBlock)) & ~3;
                    block->is_free = 1;
                    block->next = NULL;

                    if (!free_list)
                    {
                        free_list = block;
                    }
                    else
                    {
                        last->next = block;
                    }
                    last = block;
                    heap_initialized = 1;
                }
            }
        }

        // SAFE STEP (fix corrupted mmap crash risk)
        if (mmap->size == 0)
            break;

        mmap = (mmap_entry_t *)((uint32_t)mmap + mmap->size + 4);
    }

    if (!free_list)
    {
        panic("No usable heap region found!");
    }

    kprint("Memory manager initialized", GREEN, 1);
}

// ---------------- KMALLOC ----------------

void *kmalloc(size_t size)
{
    if (!heap_initialized || !free_list)
    {
        panic("kmalloc called before heap init!");
    }

    size = (size + 3) & ~3;

    MemoryBlock *curr = free_list;

    while (curr)
    {

        if (curr->is_free && curr->size >= size)
        {

            // split block
            if (curr->size > size + sizeof(MemoryBlock) + 8)
            {

                MemoryBlock *new_block =
                    (MemoryBlock *)((uint8_t *)curr + sizeof(MemoryBlock) + size);

                new_block->size = curr->size - size - sizeof(MemoryBlock);
                new_block->is_free = 1;
                new_block->next = curr->next;

                curr->size = size;
                curr->next = new_block;
            }

            curr->is_free = 0;

            void *ptr = (uint8_t *)curr + sizeof(MemoryBlock);

            // DEBUG
            kprint("[kmalloc] alloc @ ", WHITE_COLOR, 0);
            debug_print_u32("", (uint32_t)ptr);

            return ptr;
        }

        curr = curr->next;
    }

    panic("Out of memory in kmalloc!");
    return NULL;
}

// ---------------- KFREE ----------------

void kfree(void *ptr)
{
    if (!ptr)
        return;

    MemoryBlock *block = (MemoryBlock *)((uint8_t *)ptr - sizeof(MemoryBlock));
    block->is_free = 1;

    // One-pass Coalescing
    MemoryBlock *curr = free_list;
    while (curr && curr->next)
    {
        // Calculate where THIS block ends
        uint32_t end_of_curr = (uint32_t)curr + sizeof(MemoryBlock) + curr->size;

        // If the next block in the list is physically adjacent AND both are free
        if (curr->is_free && curr->next->is_free && (uint32_t)curr->next == end_of_curr)
        {
            curr->size += sizeof(MemoryBlock) + curr->next->size;
            curr->next = curr->next->next;
            // Don't move curr forward; check the new curr->next!
        }
        else
        {
            curr = curr->next;
        }
    }
}

// ---------------- DEBUG DUMP ----------------

void print_memory_map()
{
    MemoryBlock *curr = free_list;

    kprint("---- HEAP MAP ----", YELLOW, 1);

    while (curr)
    {
        char buf[32];

        kprint("Block @ 0x", WHITE_COLOR, 0);
        itoa((uint32_t)curr, buf);
        kprint(buf, WHITE_COLOR, 0);

        kprint(" size=", WHITE_COLOR, 0);
        itoa(curr->size, buf);
        kprint(buf, WHITE_COLOR, 0);

        if (curr->is_free)
            kprint(" [FREE]", GREEN, 1);
        else
            kprint(" [USED]", RED, 1);

        curr = curr->next;
    }

    kprint("------------------", YELLOW, 1);
}