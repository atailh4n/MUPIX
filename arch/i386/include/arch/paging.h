#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/pmm.h>

/**
 * x86 Paging Constants and Functions
 */

#define PAGING_PAGE_PRESENT 0x1
#define PAGING_PAGE_RW      0x2
#define PAGING_PAGE_USER    0x4
#define PAGING_PAGE_PWT     0x8
#define PAGING_PAGE_PCD     0x10

/*
 * The page directory currently loaded in CR3 (virtual address).  Kernel
 * mappings are shared by every address space; the user half (PDE 0..767)
 * belongs to the process whose directory is active.
 */
extern uint32_t *kernel_page_dir;

/**
 * paging_init - Build and install the kernel page directory
 * @memmap: Boot memory map; every usable region below DIRECT_MAP_LIMIT
 *          is direct-mapped at KERNEL_VIRT_BASE, plus the first MiB with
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
 * Maps @vaddr in the directory currently loaded in CR3.  User mappings
 * (PAGING_PAGE_USER) must stay below KERNEL_VIRT_BASE.
 */
void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

/**
 * paging_user_range_ok - Validate a user-supplied buffer
 * @addr: user virtual address
 * @len: number of bytes
 * @write: require write access (copy_to_user), else read access
 *
 * The single authoritative check for pointers that come from ring 3.
 * It walks the directory currently loaded in CR3 (kernel_page_dir):
 *
 *  - the whole range must stay below KERNEL_VIRT_BASE; the end is checked
 *    with the subtraction form, so a wrapped addr + len can never pass,
 *  - every page the range touches must be present, user-accessible
 *    (PDE and PTE) and, for a write, writable (PDE and PTE),
 *  - len == 0 is trivially OK: nothing is accessed, so there is nothing
 *    to validate (callers may still reject a NULL base themselves).
 *
 * No allocation, no side effects, safe to call from a syscall or a fault
 * handler.  Returns true when the whole range is usable.
 */
bool paging_user_range_ok(uint32_t addr, size_t len, bool write);

/**
 * paging_kernel_dir_phys - Physical address of the kernel page directory
 */
phys_addr_t paging_kernel_dir_phys(void);

/**
 * paging_create_user_dir - Allocate a fresh user address space
 *
 * Returns the physical address of a new page directory whose upper half
 * (kernel space, PDE 768..1023) is shared verbatim with the kernel
 * directory and whose lower half is empty and private, or 0 on failure.
 */
phys_addr_t paging_create_user_dir(void);

/**
 * paging_destroy_dir - Free a user address space
 * @dir_phys: Directory from paging_create_user_dir()/paging_clone_dir()
 *
 * Frees every user page table and every user frame in PDE 0..767, then
 * the directory frame itself.  A no-op for 0 (the kernel address space);
 * never touches the shared kernel half or the currently active directory.
 */
void paging_destroy_dir(phys_addr_t dir_phys);

/**
 * paging_clone_dir - Copy a user address space (fork)
 * @src_phys: Source directory, or 0 for the kernel directory
 *
 * Allocates a new directory and eagerly copies every present user page
 * into a fresh frame, preserving the original flags (no COW).
 * Returns the new physical directory address, or 0 on failure.
 */
phys_addr_t paging_clone_dir(phys_addr_t src_phys);

/**
 * paging_switch - Load an address space into CR3
 * @dir_phys: Directory physical address, or 0 for the kernel directory
 *
 * Updates kernel_page_dir to point at the new directory.  Skips the CR3
 * write (and the TLB flush) when the directory is already active.
 */
void paging_switch(phys_addr_t dir_phys);

#endif
