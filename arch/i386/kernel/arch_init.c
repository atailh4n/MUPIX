#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/multiboot.h>
#include <kernel/memorymgr.h>
#include <kernel/kernel.h>

#define MAX_FILENAME 64

// String uzunluğunu hesaplamak için basit bir yardımcı fonksiyon
static int custom_strlen(const char *str)
{
    int len = 0;
    while (str[len] != '\0')
        len++;
    return len;
}

void dump_multiboot_info(multiboot_info_t *mbi)
{
    tty_puts("--- MULTIBOOT INFO ---\n"); // 22 karakter + \n

    // 1. Bootloader İsmi
    if (mbi->flags & (1 << 9))
    {
        char *name = (char *)mbi->boot_device;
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
