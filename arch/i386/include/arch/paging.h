#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdint.h>


/**
 * x86 Paging Constants and Functions
 */

#define PAGING_PAGE_PRESENT 0x1
#define PAGING_PAGE_RW      0x2
#define PAGING_PAGE_USER    0x4

/* The kernel's page directory */
extern uint32_t *kernel_page_dir;

/* End of memory reserved for kernel and page tables */
extern uint32_t placement_end;

/**
 * map_page - Low-level page mapping
 * @vaddr: Virtual address
 * @paddr: Physical address
 * @flags: Hardware flags
 * 
 * Directly modifies the page tables to map a virtual address.
 */
void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

#endif
