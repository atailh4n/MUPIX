#include "kernel/malloc.h"
#include "stdlib.h"
#include "string.h"
#include "kernel/tty.h"
#include "arch/vga.h"
#include "arch/multiboot.h"
#include "stdio.h"
#include <arch/io.h>

static MemoryBlock *heap_free_list = NULL;
static uint32_t heap_initialized = 0;

static phys_region_t phys_regions[MAX_REGIONS];
static int phys_region_count = 0;

extern uint32_t placement_end;

// Pre-reserved frame pool to prevent PMM panic
#define FRAME_RESERVED_COUNT 64
static uint32_t frame_reserved_pool[FRAME_RESERVED_COUNT];
static int frame_reserved_index = 0;

// ---------------- PANIC ----------------

static void panic(const char *msg)
{
    clear_screen();
    uint8_t attr = (RED << 4) | WHITE_COLOR;
    attr &= ~(1 << 7);
    uint16_t *vga = (uint16_t *)VGA_ADDRESS;

    for (int i = 0; i < 80 * 25; i++)
    {
        vga[i] = (attr << 8) | ' ';
    }

    kprint("Oh, MUPIX encountered a problem!", attr, 1);
    kprint("System has encountered a fatal error and cannot continue.", attr, 1);
    kprint("\nReason:", attr, 1);
    kprint((char *)msg, attr, 1);
    kprint("\nThe system has been halted to prevent further damage.", attr, 1);
    kprint("Please report this issue to the developers.", attr, 1);
    kprint("-MUPIX", attr, 1);

    tty_puts("[KERNEL PANIC] ");
    tty_puts(msg);
    asm volatile("cli");
    asm volatile("hlt");
    outb(0x64, 0xFE);
    while (1)
        ;
}

// ---------------- INIT ----------------

static void add_region(uint32_t start, uint32_t end)
{
    if (phys_region_count >= MAX_REGIONS)
        return;

    phys_regions[phys_region_count].start = start;
    phys_regions[phys_region_count].end = end;
    phys_region_count++;
}

static void frame_exclude_region(uint32_t ex_start, uint32_t ex_end)
{
    for (int i = 0; i < phys_region_count; i++)
    {
        uint32_t r_start = phys_regions[i].start;
        uint32_t r_end = phys_regions[i].end;

        // no overlap
        if (ex_end <= r_start || ex_start >= r_end)
            continue;

        // FULL COVER
        if (ex_start <= r_start && ex_end >= r_end)
        {
            phys_regions[i] = phys_regions[--phys_region_count];
            i--;
            continue;
        }

        // LEFT CUT
        if (ex_start <= r_start)
        {
            phys_regions[i].start = ex_end;
            continue;
        }

        // RIGHT CUT
        if (ex_end >= r_end)
        {
            phys_regions[i].end = ex_start;
            continue;
        }

        // SPLIT
        if (phys_region_count >= MAX_REGIONS)
            return;

        phys_region_t newr = {ex_end, r_end};

        phys_regions[i].end = ex_start;
        phys_regions[phys_region_count++] = newr;
    }
}

static void frame_reserve_from_regions(int n)
{
    for (int i = 0; i < n; i++)
    {
        if (phys_region_count == 0) break;

        // Find the highest region
        int highest = 0;
        for (int j = 1; j < phys_region_count; j++)
        {
            if (phys_regions[j].end > phys_regions[highest].end)
                highest = j;
        }

        uint32_t r_end = phys_regions[highest].end & ~0xFFF;
        uint32_t r_start = phys_regions[highest].start;

        if (r_end >= r_start + 0x1000)
        {
            uint32_t frame = r_end - 0x1000;
            frame_reserved_pool[frame_reserved_index++] = frame;
            phys_regions[highest].end = frame;
            
            if (phys_regions[highest].end <= phys_regions[highest].start)
            {
                phys_regions[highest] = phys_regions[--phys_region_count];
            }
        }
        else
        {
            // This region is too small, remove it and try again
            phys_regions[highest] = phys_regions[--phys_region_count];
            i--; // Retry this frame
        }

        if (frame_reserved_index >= FRAME_RESERVED_COUNT) break;
    }
}

void memory_init(void *arch_data)
{
    multiboot_info_t *mbi = (multiboot_info_t *)arch_data;

    phys_region_count = 0;

    // 1. Add all usable regions
    if (mbi->flags & (1 << 6))
    {
        mmap_entry_t *mmap = (mmap_entry_t *)mbi->mmap_addr;
        uint32_t mmap_limit = mbi->mmap_addr + mbi->mmap_length;

        while ((uint32_t)mmap < mmap_limit)
        {
            if (mmap->type == 1)
            {
                uint64_t start = mmap->addr;
                uint64_t end = start + mmap->len;

                if (end > 0x100000)
                {
                    if (start < 0x100000)
                        start = 0x100000;
                    add_region(start, end);
                }
            }

            mmap = (mmap_entry_t *)((uint32_t)mmap + mmap->size + 4);
        }
    }

    // 2. EXCLUDE (PROPERLY)

    // Use placement_end which includes page tables allocated by paging_init
    uint32_t k_end = (placement_end + 0xFFF) & ~0xFFF;

    // Reserve everything from 0 to k_end (Low memory + Kernel + Page Tables)
    frame_exclude_region(0, k_end);

    // Precise Multiboot info/module reservation
    if (mbi)
    {
        frame_exclude_region((uint32_t)mbi, (uint32_t)mbi + sizeof(multiboot_info_t));

        if ((mbi->flags & (1 << 2)) && mbi->cmdline)
        {
            frame_exclude_region(mbi->cmdline, mbi->cmdline + strlen((const char *)mbi->cmdline) + 1);
        }

        if (mbi->flags & (1 << 6))
        {
            frame_exclude_region(mbi->mmap_addr, mbi->mmap_addr + mbi->mmap_length);
        }

        // MODULES AND THEIR DATA
        if (mbi->flags & (1 << 3))
        {
            uint32_t mods_start = mbi->mods_addr;
            uint32_t mods_end = mods_start + mbi->mods_count * sizeof(multiboot_module_t);
            frame_exclude_region(mods_start, mods_end);

            multiboot_module_t *m = (multiboot_module_t *)mods_start;
            for (uint32_t i = 0; i < mbi->mods_count; i++)
            {
                frame_exclude_region(m[i].mod_start, m[i].mod_end);
                if (m[i].cmdline)
                    frame_exclude_region(m[i].cmdline, m[i].cmdline + strlen((const char *)m[i].cmdline) + 1);
            }
        }
    }

    // Pre-reserve frames for PMM to avoid overlap with slab heap
    frame_reserve_from_regions(FRAME_RESERVED_COUNT);

    // 3. Heap list
    heap_free_list = NULL;
    MemoryBlock *last = NULL;

    for (int i = 0; i < phys_region_count; i++)
    {
        uint32_t r_start = (phys_regions[i].start + 15) & ~15;
        uint32_t r_end = phys_regions[i].end & ~15;

        if (r_end - r_start < sizeof(MemoryBlock) + 1024)
            continue;

        MemoryBlock *block = (MemoryBlock *)r_start;

        block->size = r_end - r_start - sizeof(MemoryBlock);
        block->is_free = 1;
        block->next = NULL;

        if (!heap_free_list)
            heap_free_list = block;
        else
            last->next = block;

        last = block;
    }

    heap_initialized = 1;
}

// ---------------- KMALLOC ----------------

void *kmalloc(size_t size)
{
    if (!heap_initialized || !heap_free_list)
    {
        panic("kmalloc called before heap init!");
    }

    size = (size + 3) & ~3;

    MemoryBlock *curr = heap_free_list;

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
    MemoryBlock *curr = heap_free_list;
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
    MemoryBlock *curr = heap_free_list;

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

// --- Frame Allocator ---

static uint32_t frame_current_region = 0;
static uint32_t frame_current_addr = 0;
static int frame_initialized = 0;
static phys_region_t frame_regions[MAX_REGIONS];
static int frame_region_count = 0;

static void frame_exclude_from_frames(uint32_t ex_start, uint32_t ex_end)
{
    for (int i = 0; i < frame_region_count; i++)
    {
        uint32_t r_start = frame_regions[i].start;
        uint32_t r_end = frame_regions[i].end;

        if (ex_end <= r_start || ex_start >= r_end)
            continue;

        if (ex_start <= r_start && ex_end >= r_end)
        {
            frame_regions[i] = frame_regions[--frame_region_count];
            i--;
            continue;
        }

        if (ex_start <= r_start)
        {
            frame_regions[i].start = ex_end;
            continue;
        }
        if (ex_end >= r_end)
        {
            frame_regions[i].end = ex_start;
            continue;
        }

        // split
        phys_region_t newr = {ex_end, r_end};
        frame_regions[i].end = ex_start;
        frame_regions[frame_region_count++] = newr;
    }
}

void frame_init(void)
{
    frame_region_count = 0;

    for (int i = 0; i < phys_region_count; i++)
    {
        uint32_t start = (phys_regions[i].start + 0xFFF) & ~0xFFF;
        uint32_t end = phys_regions[i].end & ~0xFFF;

        if (end > start)
        {
            frame_regions[frame_region_count].start = start;
            frame_regions[frame_region_count].end = end;
            frame_region_count++;
        }
    }

    // Exclude the slab heap region from the physical frame allocator.
    if (heap_free_list)
    {
        uint32_t heap_start = (uint32_t)heap_free_list;
        MemoryBlock *curr = heap_free_list;
        while (curr->next)
            curr = curr->next;
        uint32_t heap_end = ((uint32_t)curr + sizeof(MemoryBlock) + curr->size + 0xFFF) & ~0xFFF;

        frame_exclude_from_frames(heap_start, heap_end);
    }

    // Guard: ensure at least one usable region remains after exclusions.
    if (frame_region_count == 0 && frame_reserved_index == 0)
    {
        kprint("frame_init: no usable regions after exclusions!", RED, 1);
        panic("frame_init: region list empty");
    }

    frame_current_region = 0;
    if (frame_region_count > 0)
        frame_current_addr = frame_regions[0].start;
    frame_initialized = 1;
}

uint32_t frame_alloc(void)
{
    if (!frame_initialized)
        panic("frame_alloc: not initialized!");

    // First, check the reserved pool
    if (frame_reserved_index > 0)
    {
        return frame_reserved_pool[--frame_reserved_index];
    }

    while (frame_current_region < (uint32_t)frame_region_count)
    {
        uint32_t r_end = frame_regions[frame_current_region].end & ~0xFFF;

        if (frame_current_addr + 0x1000 <= r_end)
        {
            uint32_t frame = frame_current_addr;
            frame_current_addr += 0x1000;
            return frame;
        }

        frame_current_region++;
        if (frame_current_region < (uint32_t)frame_region_count)
            frame_current_addr = frame_regions[frame_current_region].start;
    }

    // Diagnostic dump before panic
    kprint("frame_alloc: current_region=", WHITE_COLOR, 0);
    kprint_hex(frame_current_region, WHITE_COLOR);
    kprint(" region_count=", WHITE_COLOR, 0);
    kprint_hex((uint32_t)frame_region_count, WHITE_COLOR);
    if (frame_current_region < (uint32_t)frame_region_count)
    {
        kprint(" current region: start=", WHITE_COLOR, 0);
        kprint_hex(frame_regions[frame_current_region].start, WHITE_COLOR);
        kprint(" end=", WHITE_COLOR, 0);
        kprint_hex(frame_regions[frame_current_region].end, WHITE_COLOR);
    }
    kprint("", WHITE_COLOR, 1);

    panic("frame_alloc: out of physical frames");
    return 0;
}
