/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef VM_H
#define VM_H

#include <stdint.h>

/* Saved register set from a trap; defined by the architecture
 * (arch/idt.h on i386).  Only the pointer is passed around here. */
struct regs;

/**
 * VM Subsystem - Virtual Memory Manager
 * 
 * Manages the virtual address space and interacts with the architecture-specific
 * paging hardware.
 */

/**
 * vm_init - Initialize virtual memory subsystem
 * 
 * Hooks the page fault handler and ensures the kernel page directory is set up.
 */
void vm_init(void);

/**
 * vm_map_page - Map a virtual page to a physical frame
 * @vaddr: Virtual address (must be 4KB aligned)
 * @paddr: Physical address (must be 4KB aligned). If 0, a frame is allocated via PMM.
 * @flags: Page flags (PAGE_PRESENT, PAGE_RW, PAGE_USER)
 * @return: 0 on success, non-zero on failure
 */
int vm_map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

/**
 * vm_unmap_page - Remove a virtual mapping
 * @vaddr: Virtual address to unmap
 * @return: 0 on success
 */
int vm_unmap_page(uint32_t vaddr);

/**
 * vm_get_page_info - Query the status of a virtual page
 * @vaddr: Virtual address to query
 * @paddr: Pointer to store physical address (if mapped)
 * @flags: Pointer to store flags (if mapped)
 * @return: 1 if mapped, 0 if not
 */
int vm_get_page_info(uint32_t vaddr, uint32_t *paddr, uint32_t *flags);

/**
 * vm_handle_fault - Handle a page fault exception
 * @r: Register state at time of fault
 * 
 * Called by the IDT when a page fault occurs (Exception 14).
 */
void vm_handle_fault(struct regs *r);

#endif
