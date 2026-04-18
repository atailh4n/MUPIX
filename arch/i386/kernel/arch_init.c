#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <kernel/memorymgr.h>
#include <kernel/kernel.h>

void arch_init(unsigned int magic, multiboot_info_t *mb_info)
{
    if (magic != 0x2BADB002)
    {
        // We can't use kprint yet if VGA isn't ready, but let's assume it is or just halt
        return;
    }

    clear_screen();

    // Initialize GDT
    gdt_init();

    // Initialize IDT
    idt_init();

    // Initialize Paging
    extern void paging_init(multiboot_info_t * mbi);
    paging_init(mb_info);

    extern void memory_init(void *arch_data);
    // Initialize Memory Manager
    memory_init((void *)mb_info);

    // Initialize Tasks
    extern void task_init();
    task_init();

    // Initialize MUPIXFS
    if (mb_info->flags & (1 << 3) && mb_info->mods_count > 0)
    {
        extern void mupixfs_init(void *mmap_addr);
        multiboot_module_t *mod = (multiboot_module_t *)mb_info->mods_addr;
        mupixfs_init((void *)mod->mod_start);
    }

    // Call generic kernel main
    extern void kmain(void);
    kmain();
}

void arch_idle(void)
{
    asm volatile("hlt");
}
