#include "kernel/vm.h"
#include "kernel/pmm.h"
#include <arch/paging.h>
#include <kernel/panic.h>
#include <string.h>

/**
 * VM Implementation
 * 
 * This module provides a high-level interface for managing virtual memory.
 * It currently uses a two-level page table structure as defined by the x86 
 * architecture.
 */

void vm_init(void) {
    // Ensuring the kernel page directory is initialized
    if (kernel_page_dir == NULL) {
        panic("VM: Kernel page directory not found. paging_init must run first.");
    }
}

int vm_map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags) {
    // If no physical address provided, allocate one from PMM
    if (paddr == 0) {
        paddr = pmm_alloc();
        if (paddr == 0) return -1;
    }

    map_page(vaddr, paddr, flags);
    return 0;
}

int vm_unmap_page(uint32_t vaddr) {
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    if (!(kernel_page_dir[pd_idx] & PAGE_PRESENT)) {
        return -1;
    }

    uint32_t *pt = (uint32_t *)(kernel_page_dir[pd_idx] & ~0xFFF);
    pt[pt_idx] = 0; // Clear the entry

    // Invalidate TLB entry for this address
    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");

    return 0;
}

int vm_get_page_info(uint32_t vaddr, uint32_t *paddr, uint32_t *flags) {
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    if (!(kernel_page_dir[pd_idx] & PAGE_PRESENT)) {
        return 0;
    }

    uint32_t *pt = (uint32_t *)(kernel_page_dir[pd_idx] & ~0xFFF);
    if (!(pt[pt_idx] & PAGE_PRESENT)) {
        return 0;
    }

    if (paddr) *paddr = pt[pt_idx] & ~0xFFF;
    if (flags) *flags = pt[pt_idx] & 0xFFF;

    return 1;
}

/**
 * vm_handle_fault - Page Fault Handler
 * 
 * Triggered by CPU Exception 14. 
 * CR2 register contains the faulting virtual address.
 */
void vm_handle_fault(struct regs *r) {
    uint32_t faulting_address;
    asm volatile("mov %%cr2, %0" : "=r" (faulting_address));

    int present = !(r->err_code & 0x1); // Page not present
    int rw = r->err_code & 0x2;           // Write operation
    int us = r->err_code & 0x4;           // Processor was in user-mode
    int reserved = r->err_code & 0x8;     // Overwritten CPU-reserved bits
    int id = r->err_code & 0x10;          // Caused by an instruction fetch

    // For now, any page fault is considered fatal
    panic("PAGE FAULT NOT IMPLEMENTED");
    
    // Future implementation:
    // 1. Check if address is in a valid VMA (Virtual Memory Area)
    // 2. If valid but not present, call pmm_alloc and vm_map_page (Demand Paging)
    // 3. If Copy-on-Write (COW), duplicate the frame
    // 4. If none of the above, send SIGSEGV to process or panic if kernel
}
