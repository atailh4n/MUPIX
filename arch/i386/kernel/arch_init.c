#include "arch/arch_init.h"
#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/kmalloc.h>
#include <kernel/vm.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <string.h>

/**
 * i386 Architecture Initialization
 *
 * This module orchestrates the boot process for the i386 architecture.
 * It sets up memory management, hardware tables (GDT/IDT), and starts
 * the scheduler before handing off to the generic kernel main.
 */

void arch_init(unsigned int magic, multiboot_info_t *mb_info)
{
    if (magic != MULTIBOOT_MAGIC)
    {
        panic("arch_init: Wrong MULTIBOOT_MAGIC");
    }

    gdt_init();
    idt_init();

    asm volatile("sti");

    bool memmap_built = false;
    boot_memmap_t memmap;
    boot_mem_region_t regions[PMM_MAX_REGIONS];
    pmm_reserved_region_t reserved[PMM_MAX_RESERVED];

    memmap_built = multiboot_build_memmap(mb_info, regions, PMM_MAX_REGIONS,
                                          reserved, PMM_MAX_RESERVED, &memmap);

    if (!memmap_built)
        panic("arch_init: Failed to build memory map");

    pmm_init(&memmap);

    extern void paging_init(multiboot_info_t * mbi);
    paging_init(mb_info);

    /*
     * paging_init() carves its page directory and page tables out of
     * the first free frames after the kernel, above the Multiboot data
     * and modules. Those frames are not otherwise known to the PMM, so
     * reserve the whole [kernel_end, placement_end) span before the heap
     * (kmalloc_init) or the scheduler can hand them out. The span is
     * derived from the kernel image and paging placement, not a fixed
     * physical range; anything already reserved inside it (modules, MBI)
     * is simply reserved twice.
     */
    extern uint8_t __kernel_end;
    const phys_addr_t paging_start = (phys_addr_t)&__kernel_end;
    if (placement_end > paging_start)
        pmm_mark_used(paging_start, placement_end - paging_start);

    vm_init();

    kmalloc_init(KMALLOC_DEFAULT_SIZE);

    sched_init();

    if (mb_info->flags & (1 << 3) && mb_info->mods_count > 0)
    {
        multiboot_module_t *mod = (multiboot_module_t *)mb_info->mods_addr;

        mupixfs_init((void *)mod->mod_start);
    }

    extern void kmain(void);
    kmain();
}

void arch_idle(void)
{
    asm volatile("hlt");
}
