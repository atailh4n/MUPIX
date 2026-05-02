#include <stdint.h>
#include <arch/multiboot.h>
#include <stddef.h>

// Page directory and first page table
// Aligned to 4KB as required by hardware
uint32_t page_directory[1024] __attribute__((aligned(4096)));
uint32_t first_page_table[1024] __attribute__((aligned(4096)));

extern uint32_t end;
uint32_t kernel_end_final = 0;
uint32_t placement_address = (uint32_t)&end;

uint32_t kmalloc_low_level(uint32_t size, int align)
{
    // If alignment is requested and the address isn't already aligned
    if (align && (placement_address & 0xFFF))
    {
        placement_address &= 0xFFFFF000;
        placement_address += 0x1000;
    }

    uint32_t tmp = placement_address;
    placement_address += size;
    return tmp;
}

void paging_init(multiboot_info_t *mbi)
{
    // Avoid overwriting multiboot modules and multiboot info
    if (mbi->flags & (1 << 3))
    {
        multiboot_module_t *mods = (multiboot_module_t *)mbi->mods_addr;
        for (uint32_t i = 0; i < mbi->mods_count; i++)
        {
            if (mods[i].mod_end > placement_address)
                placement_address = mods[i].mod_end;
        }
    }
    if (((uint32_t)mbi + sizeof(multiboot_info_t)) > placement_address)
        placement_address = (uint32_t)mbi + sizeof(multiboot_info_t);

    placement_address = (placement_address + 0xFFF) & ~0xFFF;

    // 1. Calculate exactly what we have
    uint32_t mem_upper = 0;
    if (mbi->flags & 1)
    {
        mem_upper = mbi->mem_upper;
    }
    else
    {
        // Fallback to a safe default if no memory info (e.g. 128MB)
        mem_upper = 127 * 1024;
    }

    // mem_upper is KB above 1MB. Total memory in MB:
    uint32_t total_mem_mb = (1024 + mem_upper) / 1024;

    // Each page table covers 4MB.
    // For 4GB, tables_needed will be 1024.
    uint32_t tables_needed = (total_mem_mb + 3) / 4;
    if (tables_needed > 1024)
        tables_needed = 1024;

    // 2. Allocate the Page Directory
    // We use our placement allocator since the heap isn't up yet
    uint32_t *dir = (uint32_t *)kmalloc_low_level(4096, 1);

    for (uint32_t i = 0; i < 1024; i++)
    {
        if (i < tables_needed)
        {
            // 3. Dynamically allocate each required Page Table
            uint32_t *table = (uint32_t *)kmalloc_low_level(4096, 1);

            for (uint32_t j = 0; j < 1024; j++)
            {
                uint32_t phys_addr = (i * 0x400000) + (j * 0x1000);
                table[j] = phys_addr | 3; // Present + RW
            }

            dir[i] = ((uint32_t)table) | 3;
        }
        else
        {
            dir[i] = 0 | 2; // Not present
        }
    }

    // 5. Switch
    asm volatile("mov %0, %%cr3" : : "r"(dir));
    uint32_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= 0x80000000;
    asm volatile("mov %0, %%cr0" : : "r"(cr0));

    kernel_end_final = placement_address;
}

// Map a virtual address to a physical address in the first page table
// Note: This is a very limited version for educational purposes
void map_page(uint32_t virtual_addr, uint32_t physical_addr)
{
    uint32_t page_index = virtual_addr / 4096;
    if (page_index < 1024)
    {
        first_page_table[page_index] = physical_addr | 3;
        // Invalidate TLB for this address
        asm volatile("invlpg (%0)" ::"r"(virtual_addr) : "memory");
    }
}
