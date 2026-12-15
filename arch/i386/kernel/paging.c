#include <kernel/console.h>
#include <stdint.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <arch/vga.h>
#include <stddef.h>
#include <string.h>


// Page directory and first page table
// Aligned to 4KB as required by hardware
uint32_t page_directory[1024] __attribute__((aligned(4096)));
uint32_t first_page_table[1024] __attribute__((aligned(4096)));

extern uint32_t * __kernel_end;
uint32_t *kernel_page_dir = NULL;
uint32_t placement_end = 0;
uint32_t placement_address = (uint32_t)&__kernel_end;

uint32_t kmalloc_low_level(uint32_t size, int align)
{
    // If alignment is requested and the address isn't already aligned
    if (align && (placement_address & 0xFFF) != 0)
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

    if ((mbi->flags & (1 << 2)) && mbi->cmdline)
    {
        uint32_t cmdline_end = mbi->cmdline + strlen((char *)mbi->cmdline) + 1;
        if (cmdline_end > placement_address)
            placement_address = cmdline_end;
    }

    if ((mbi->flags & (1 << 6)) && (mbi->mmap_addr + mbi->mmap_length) > placement_address)
        placement_address = mbi->mmap_addr + mbi->mmap_length;

    placement_address = (placement_address + 0xFFF) & ~0xFFF;

    // 1. Calculate exactly what we have
    uint32_t max_addr = 0;

    if (mbi->flags & (1 << 6))
    {
        mmap_entry_t *mmap = (mmap_entry_t *)mbi->mmap_addr;
        uint32_t mmap_end = mbi->mmap_addr + mbi->mmap_length;

        while ((uint32_t)mmap < mmap_end)
        {
            if (mmap->type == 1)
            {
                uint64_t end_addr = mmap->addr + mmap->len;
                if (end_addr > 0xFFFFFFFFULL)
                    end_addr = 0xFFFFFFFFULL;

                if ((uint32_t)end_addr > max_addr)
                    max_addr = (uint32_t)end_addr;
            }
            mmap = (mmap_entry_t *)((uint32_t)mmap + mmap->size + sizeof(mmap->size));
        }
    }

    // Also check mem_upper as fallback
    if ((mbi->flags & 1) && max_addr == 0)
    {
        max_addr = (mbi->mem_upper + 1024) * 1024;
    }

    // Default to 128MB if nothing else found
    if (max_addr < 0x8000000)
        max_addr = 0x8000000;

    // Ensure we map at least up to placement_address
    if (max_addr < (placement_address + 0x400000))
        max_addr = placement_address + 0x400000;

    // Round up to 4MB boundary for tables_needed
    uint32_t total_mem_mb = (max_addr >> 20) + ((max_addr & 0xFFFFF) ? 1 : 0);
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

    kernel_page_dir = dir;

    // 5. Switch
    asm volatile("mov %0, %%cr3" : : "r"(dir));
    uint32_t cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= 0x80000000;
    asm volatile("mov %0, %%cr0" : : "r"(cr0));

    placement_end = placement_address;
    console_puts("[OK] paging init"); console_putc('\n');
}

void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    uint32_t *page_dir = kernel_page_dir;

    // If no page table is present for this vaddr, allocate a new one
    if (!(page_dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        uint32_t new_pt = pmm_alloc();
        memset((void *)new_pt, 0, 4096);
        page_dir[pd_idx] = new_pt | PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER;
    }

    uint32_t *pt = (uint32_t *)(page_dir[pd_idx] & ~0xFFF);

    // remark: Upgrade Page Directory entry flags to allow requested access
    // If a page in the table is USER, the directory entry must also be USER.
    page_dir[pd_idx] |= (flags & (PAGING_PAGE_USER | PAGING_PAGE_RW));

    pt[pt_idx] = paddr | flags;

    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");
}
