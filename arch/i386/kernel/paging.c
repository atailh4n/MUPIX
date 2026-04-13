#include <stdint.h>
#include <arch/vga.h>

// Page directory and first page table
// Aligned to 4KB as required by hardware
uint32_t page_directory[1024] __attribute__((aligned(4096)));
uint32_t first_page_table[1024] __attribute__((aligned(4096)));

void paging_init() {
    // 1. Identity map the first 4MB
    // This ensures that the kernel (at 1MB) and VGA (at 0xB8000) are mapped
    // to their physical addresses in virtual memory.
    for(int i = 0; i < 1024; i++) {
        // Each entry is: Physical Address | Flags
        // Flags: 3 = Present + Read/Write
        first_page_table[i] = (i * 4096) | 3;
    }

    // 2. Setup the Page Directory
    // Map the first 4MB of virtual memory to our first page table
    page_directory[0] = ((uint32_t)first_page_table) | 3;

    // Mark other entries as not present
    for(int i = 1; i < 1024; i++) {
        page_directory[i] = 0 | 2; // Read/Write but NOT present
    }

    // 3. Inform the CPU about our Page Directory
    // Move address of page_directory to CR3 register
    asm volatile("mov %0, %%cr3": : "r"(page_directory));

    // 4. Enable Paging
    // Set the PG bit (bit 31) in CR0 register
    uint32_t cr0;
    asm volatile("mov %%cr0, %0": "=r"(cr0));
    cr0 |= 0x80000000;
    asm volatile("mov %0, %%cr0": : "r"(cr0));

    kprint("Paging enabled (Identity map 4MB)", GREEN, 1);
}

// Map a virtual address to a physical address in the first page table
// Note: This is a very limited version for educational purposes
void map_page(uint32_t virtual_addr, uint32_t physical_addr) {
    uint32_t page_index = virtual_addr / 4096;
    if (page_index < 1024) {
        first_page_table[page_index] = physical_addr | 3;
        // Invalidate TLB for this address
        asm volatile("invlpg (%0)" ::"r"(virtual_addr) : "memory");
    }
}
