#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdint.h>
#include <kernel/pmm.h>

/**
 * x86 Paging Constants and Functions
 */

#define PAGING_PAGE_PRESENT 0x1
#define PAGING_PAGE_RW      0x2
#define PAGING_PAGE_USER    0x4
#define PAGING_PAGE_PCD     0x10

/* The kernel's page directory (virtual address of the directory). */
extern uint32_t *kernel_page_dir;

/**
 * paging_init - Build and install the kernel page directory
 * @memmap: Boot memory map; every usable region in the 1 GiB window is
 *          direct-mapped at KERNEL_VIRT_BASE, plus the first MiB with
 *          the VGA/ROM window uncached.
 *
 * Replaces the bootstrap directory installed by boot.asm.  Must run
 * after pmm_init().
 */
void paging_init(const boot_memmap_t *memmap);

/**
 * map_page - Low-level page mapping
 * @vaddr: Virtual address
 * @paddr: Physical address
 * @flags: Hardware flags
 *
 * Directly modifies the kernel page tables to map a virtual address.
 */
void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

#endif
