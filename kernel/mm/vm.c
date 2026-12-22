// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/vm.h"
#include "kernel/pmm.h"
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/idt.h>
#include <kernel/ex_table.h>
#include <kernel/panic.h>
#include <kernel/probe.h>
#include <kernel/sched.h>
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
    if (paging_current_dir() == NULL)
    {
        panic("VM: Kernel page directory not found. paging_init must run first.");
    }
    console_puts("[OK] vm init"); console_putc('\n');
}

int vm_map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    int allocated = 0;
    // If no physical address provided, allocate one from PMM
    if (paddr == 0)
    {
        paddr = pmm_alloc();
        if (paddr == 0)
            return -1;
        allocated = 1;
    }

    if (map_page(vaddr, paddr, flags) < 0)
    {
        if (allocated)
            pmm_free(paddr);
        return -1;
    }
    return 0;
}

int vm_unmap_page(uint32_t vaddr)
{
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;
    uint32_t *dir = paging_current_dir();

    if (!dir || !(dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        return -1;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFF);
    pt[pt_idx] = 0; // Clear the entry

    // Invalidate TLB entry for this address
    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");

    return 0;
}

int vm_get_page_info(uint32_t vaddr, uint32_t *paddr, uint32_t *flags)
{
    uint32_t pd_idx = vaddr >> 22;
    uint32_t pt_idx = (vaddr >> 12) & 0x3FF;
    uint32_t *dir = paging_current_dir();

    if (!dir || !(dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        return 0;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFF);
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
    /*
     * Check kernel exception fixup table before printing or panicking:
     * a fault inside arch_usercopy_raw/arch_strncpy_from_user_raw is an
     * expected -EFAULT (e.g. sibling thread unmapping a page mid-copy).
     */
    if ((r->cs & 3) != 3)
    {
        const uintptr_t fixup = ex_table_lookup(r->eip);
        if (fixup != 0)
        {
            r->eip = (uint32_t)fixup;
            return;
        }
    }

    uint32_t faulting_address;
    asm volatile("mov %%cr2, %0" : "=r"(faulting_address));

    probe_emit(PROBE_PAGE_FAULT, (uintptr_t)faulting_address);

    // Log to serial as VGA will be cleared by panic
    console_puts("\nPAGE FAULT at 0x");
    console_put_hex(faulting_address);
    console_puts(" - EIP: 0x");
    console_put_hex(r->eip);
    console_puts("\n");

    int present = r->err_code & 0x1; // Page present
    int rw = r->err_code & 0x2;      // Write operation

    if (!present)
        console_puts("Reason: Not Present\n");
    if (rw)
        console_puts("Reason: Write access\n");

    console_puts("Error code: 0x");
    console_put_hex(r->err_code);
    console_puts("\n");

    /*
     * r->cs is authoritative for "came from user mode".  The error
     * code's user bit is also set when ring 0 touches a user page; that
     * is a kernel bug (an unchecked user pointer) and must still panic.
     */
    if ((r->cs & 3) == 3)
    {
        const sched_task_t *task = sched_get_current();
        console_puts("User fault - terminating PID 0x");
        console_put_hex(task ? task->pid : 0);
        console_puts("\n");

        /*
         * Kill only the faulting task: mark it ZOMBIE and switch away.
         * Its parent reaps it (and frees its address space) later.
         * No demand paging, no COW, no signals.
         */
        sched_exit(-1);
    }

    // A fault from ring 0 is a kernel bug: fatal.
    panic("PAGE FAULT NOT IMPLEMENTED");
}
