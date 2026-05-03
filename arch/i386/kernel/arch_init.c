#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <kernel/pmm.h>
#include <kernel/kmalloc.h>
#include <kernel/vm.h>
#include <kernel/sched.h>
#include <kernel/kernel.h>
#include <kernel/tty.h>
#include <string.h>

/**
 * i386 Architecture Initialization
 *
 * This module orchestrates the boot process for the i386 architecture.
 * It sets up memory management, hardware tables (GDT/IDT), and starts
 * the scheduler before handing off to the generic kernel main.
 */

void dump_multiboot_info(multiboot_info_t *mbi)
{
    tty_puts("[OK] multiboot info");
    tty_puts("--- MULTIBOOT INFO ---\n");
    if (mbi->flags & (1 << 9))
    {
        tty_puts("Bootloader: ");
        tty_puts((char *)mbi->boot_loader_name);
        tty_puts("\n");
    }
    if (mbi->flags & (1 << 6))
        tty_puts("Memory Map: Present\n");
    if (mbi->flags & (1 << 3))
        tty_puts("Modules: Found\n");
    if (mbi->flags & (1 << 2))
    {
        tty_puts("CMD: ");
        tty_puts((char *)mbi->cmdline);
        tty_puts("\n");
    }
    tty_puts("----------------------\n");
}

void arch_init(unsigned int magic, multiboot_info_t *mb_info)
{
    if (magic != 0x2BADB002)
    {
        // VGA might not be ready but we attempt a print anyway
        kprint("WRONG MULTIBOOT MAGIC!", RED, 1);
        asm volatile("cli");
        asm volatile("hlt");
        for (;;)
            asm volatile("nop");
    }

    clear_screen();
    dump_multiboot_info(mb_info);

    // 1. Initialize MUPIXFS Early
    if (mb_info->flags & (1 << 3) && mb_info->mods_count > 0)
    {
        extern void mupixfs_init(void *mmap_addr);
        multiboot_module_t *mod = (multiboot_module_t *)mb_info->mods_addr;
        mupixfs_init((void *)mod->mod_start);
    }

    // 2. Initialize Paging (Identity map low memory, build kernel directory)
    extern void paging_init(multiboot_info_t * mbi);
    paging_init(mb_info);

    // 3. Physical Memory Manager (carve pool, parse memory map)
    pmm_init(mb_info);

    // 4. Heap Allocator (build free list from remaining regions)
    int count;
    pmm_region_t *regions = pmm_get_regions(&count);
    kmalloc_init(regions, count);

    // 5. Virtual Memory Manager (hook page fault)
    vm_init();

    // 6. Global Descriptor Table & TSS
    gdt_init();

    // 7. Interrupt Descriptor Table, PIC, and Timer
    idt_init();

    // 8. Scheduler (create kernel task)
    sched_init();

    // 9. Generic Kernel Main
    extern void kmain(void);
    kmain();
}

void arch_idle(void)
{
    asm volatile("hlt");
}
