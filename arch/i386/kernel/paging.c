#include <stdint.h>
#include <arch/vga.h>

// Page directory and first 4 page tables (covering 16MB)
// Aligned to 4KB as required by hardware
uint32_t page_directory[1024] __attribute__((aligned(4096)));
uint32_t page_tables[4][1024] __attribute__((aligned(4096)));

void paging_init() {
    // 1. Identity map the first 16MB
    // This ensures that the kernel (at 1MB), VGA (at 0xB8000), 
    // and the heap (starting at 2MB) are safely mapped.
    for (int t = 0; t < 4; t++) {
        for (int i = 0; i < 1024; i++) {
            // Each entry is: Physical Address | Flags
            // Flags: 3 = Present + Read/Write
            page_tables[t][i] = ((t * 1024 + i) * 4096) | 3;
        }
        // Map the page table into the Page Directory
        page_directory[t] = ((uint32_t)page_tables[t]) | 3;
    }

    // Mark remaining page directory entries as not present
    for (int i = 4; i < 1024; i++) {
        page_directory[i] = 0 | 2; // Read/Write but NOT present
    }

    // 2. Inform the CPU about our Page Directory
    // Move address of page_directory to CR3 register
    asm volatile("mov %0, %%cr3": : "r"(page_directory));

    // 3. Enable Paging
    // Set the PG bit (bit 31) in CR0 register
    uint32_t cr0;
    asm volatile("mov %%cr0, %0": "=r"(cr0));
    cr0 |= 0x80000000;
    asm volatile("mov %0, %%cr0": : "r"(cr0));

    kprint("Paging enabled (Identity map 16MB)", GREEN, 1);
}

// Map a virtual address to a physical address
void map_page(uint32_t virtual_addr, uint32_t physical_addr) {
    uint32_t page_index = virtual_addr / 4096;
    uint32_t table_index = page_index / 1024;
    uint32_t entry_index = page_index % 1024;
    
    if (table_index < 4) {
        page_tables[table_index][entry_index] = physical_addr | 3;
        // Invalidate TLB for this address
        asm volatile("invlpg (%0)" ::"r"(virtual_addr) : "memory");
    }
}
