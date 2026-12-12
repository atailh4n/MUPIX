#include "kernel/vm.h"
#include "kernel/pmm.h"
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/panic.h>
#include <arch/vga.h>
#include <string.h>

#include "kernel/console.h"

/**
 * VM Implementation
 *
 * This module provides a high-level interface for managing virtual memory.
 * It currently uses a two-level page table structure as defined by the x86
 * architecture.
 */

void vm_init(void)
{
    // Ensuring the kernel page directory is initialized
    if (kernel_page_dir == NULL)
    {
        panic("VM: Kernel page directory not found. paging_init must run first.");
    }
    console_puts("[OK] vm init"); console_putc('\n');
}

int vm_map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    // If no physical address provided, allocate one from PMM
    if (paddr == 0)
    {
        paddr = pmm_alloc();
        if (paddr == 0)
            return -1;
    }

    map_page(vaddr, paddr, flags);
    return 0;
}

int vm_unmap_page(uint32_t vaddr)
{
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    if (!(kernel_page_dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        return -1;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(kernel_page_dir[pd_idx] & ~0xFFF);
    pt[pt_idx] = 0; // Clear the entry

    // Invalidate TLB entry for this address
    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");

    return 0;
}

int vm_get_page_info(uint32_t vaddr, uint32_t *paddr, uint32_t *flags)
{
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    if (!(kernel_page_dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        return 0;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(kernel_page_dir[pd_idx] & ~0xFFF);
    if (!(pt[pt_idx] & PAGING_PAGE_PRESENT))
    {
        return 0;
    }

    if (paddr)
        *paddr = pt[pt_idx] & ~0xFFF;
    if (flags)
        *flags = pt[pt_idx] & 0xFFF;

    return 1;
}

/**
 * vm_handle_fault - Page Fault Handler
 *
 * Triggered by CPU Exception 14.
 * CR2 register contains the faulting virtual address.
 */
void vm_handle_fault(struct regs *r)
{
    uint32_t faulting_address;
    asm volatile("mov %%cr2, %0" : "=r"(faulting_address));

    // Log to serial as VGA will be cleared by panic
    console_puts("\nPAGE FAULT at 0x");
    // Simple hex to serial without console_put_hex(which might be risky here)
    char hex[] = "0123456789ABCDEF";
    for (int i = 28; i >= 0; i -= 4)
        console_putc(hex[(faulting_address >> i) & 0xF]);
    console_puts(" - EIP: 0x");
    for (int i = 28; i >= 0; i -= 4)
        console_putc(hex[(r->eip >> i) & 0xF]);
    console_puts("\n");

    int present = r->err_code & 0x1; // Page present
    int rw = r->err_code & 0x2;      // Write operation

    if (!present)
        console_puts("Reason: Not Present\n");
    if (rw)
        console_puts("Reason: Write access\n");

    console_puts("Error code: 0x");
    for (int i = 28; i >= 0; i -= 4)
        console_putc(hex[(r->err_code >> i) & 0xF]);
    console_puts("\n");

    // For now, any page fault is considered fatal
    panic("PAGE FAULT NOT IMPLEMENTED");
}
