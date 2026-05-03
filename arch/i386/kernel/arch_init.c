#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <kernel/memorymgr.h>
#include <kernel/kernel.h>
#include <kernel/tty.h>

#define MAX_FILENAME 64

void dump_multiboot_info(multiboot_info_t *mbi)
{
    tty_puts("--- MULTIBOOT INFO ---\n"); // 22 karakter + \n

    // 1. Bootloader İsmi
    if (mbi->flags & (1 << 9))
    {
        char *name = (char *)mbi->boot_loader_name;
        tty_puts("Bootloader: ");
        tty_puts(name);
        tty_puts("\n");
    }

    // 2. Mem Map Kontrolü
    if (mbi->flags & (1 << 6))
    {
        tty_puts("Memory Map: Present\n");
    }

    // 3. Modül Bilgisi
    if (mbi->flags & (1 << 3))
    {
        if (mbi->mods_count > 0)
        {
            tty_puts("Modules: Found\n");
        }
        else
        {
            tty_puts("Modules: None\n");
        }
    }

    // 4. Command Line
    if (mbi->flags & (1 << 2))
    {
        char *cmd = (char *)mbi->cmdline;
        tty_puts("CMD: ");
        tty_puts(cmd);
        tty_puts("\n");
    }

    tty_puts("----------------------\n");
}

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

    dump_multiboot_info(mb_info);

    // 1. Initialize MUPIXFS Early (while multiboot info is definitely safe)
    if (mb_info->flags & (1 << 3) && mb_info->mods_count > 0)
    {
        extern void mupixfs_init(void *mmap_addr);
        multiboot_module_t *mod = (multiboot_module_t *)mb_info->mods_addr;
        mupixfs_init((void *)mod->mod_start);
    }

    /*
     * Memory subsystem initialization order (MUST be this sequence):
     *
     * 1. paging_init()    - builds page tables via placement allocator (kmalloc_low_level).
     *                      Sets kernel_end_final = placement_address after all page table
     *                      frames are allocated in low memory.
     * 2. memory_init()    - reads multiboot mmap, then excludes 0..k_end (kernel_end_final
     *                      page-aligned) to remove kernel + page table frames from the heap
     *                      region list. Builds the slab allocator's free list.
     * 3. pmm_init()       - builds the physical frame allocator's region list from the
     *                      cleaned-up heap regions, then excludes the heap itself.
     *
     * Do NOT interleave other subsystem inits between steps 1-3, as each step depends
     * on state set by the previous one (kernel_end_final, region list, etc.).
     */
    // 2. Initialize Paging First
    extern void paging_init(multiboot_info_t * mbi);
    paging_init(mb_info);

    // 3. Initialize Memory Manager (must be after paging_init to use kernel_end_final)
    extern void memory_init(void *arch_data);
    memory_init((void *)mb_info);

    // 4. Initialize Physical Frame Allocator (must be after memory_init for heap regions)
    extern void pmm_init(void);
    pmm_init();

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
