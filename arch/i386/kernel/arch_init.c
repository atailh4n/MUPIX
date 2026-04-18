#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <kernel/memorymgr.h>
#include <kernel/kernel.h>

#define MAX_FILENAME 64

void arch_init(unsigned int magic, multiboot_info_t *mb_info)
{
    if (magic != 0x2BADB002)
    {
        // We can't use kprint yet if VGA isn't ready, but let's assume it is or just halt
        kprint("WRONG MULTIBOOT MAGIC!", RED, 1);
        asm volatile("cli");
        asm volatile("hlt");
        while (1)
        {
        }
        return;
    }

    clear_screen();

    // 1. Initialize Paging First
    extern void paging_init(multiboot_info_t * mbi);
    paging_init(mb_info);

    // 2. Initialize Memory Manager (must be after paging_init to use kernel_end_final)
    extern void memory_init(void *arch_data);
    memory_init((void *)mb_info);

    // 3. Initialize MUPIXFS (after memory is reserved)
    if (mb_info->flags & (1 << 3) && mb_info->mods_count > 0)
    {
        extern void mupixfs_init(void *mmap_addr);
        multiboot_module_t *mod = (multiboot_module_t *)mb_info->mods_addr;
        mupixfs_init((void *)mod->mod_start);
    }

    // Initialize GDT
    gdt_init();

    // Initialize Tasks
    extern void task_init();
    task_init();

    // Initialize IDT
    idt_init();

    // Call generic kernel main
    extern void kmain(void);
    kmain();
}

void arch_idle(void)
{
    asm volatile("hlt");
}
