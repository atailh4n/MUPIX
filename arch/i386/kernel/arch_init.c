#include "arch/arch_init.h"
#include <arch/idt.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/memlayout.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <arch/ata.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/kmalloc.h>
#include <kernel/vm.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <kernel/block.h>
#include <kernel/fat32.h>
#include <string.h>

/**
 * i386 Architecture Initialization
 *
 * This module orchestrates the boot process for the i386 architecture.
 * It sets up memory management, hardware tables (GDT/IDT), and starts
 * the scheduler before handing off to the generic kernel main.
 *
 * The kernel runs in the higher half; the Multiboot pointer the
 * bootloader hands over is physical and is translated once, here.
 */

static void put_u32(uint32_t value)
{
    char buf[10];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }
    while (value && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (i > 0)
        console_putc(buf[--i]);
}

/* Mount the first block device read-only and report a one-line summary. */
static void fat32_boot_probe(void)
{
    block_device_t *disk = block_first();
    fat32_volume_t *volume;
    int rc;

    if (!disk)
    {
        console_puts("[--] fat32: no block device\n");
        return;
    }

    rc = fat32_mount_boot(disk);
    if (rc != FAT32_OK)
    {
        console_puts("[--] fat32: ");
        console_puts(disk->name);
        console_puts(": not FAT32\n");
        return;
    }

    volume = fat32_boot_volume();
    console_puts("[OK] fat32: ");
    console_puts(disk->name);
    console_putc(' ');
    put_u32(volume->cluster_count);
    console_puts(" clusters, ");
    put_u32(volume->cluster_bytes);
    console_puts(" B/cluster, dirty=");
    console_putc(volume->dirty ? '1' : '0');
    console_putc('\n');
}

void arch_init(unsigned int magic, uint32_t mb_info_phys)
{
    if (magic != MULTIBOOT_MAGIC)
    {
        panic("arch_init: Wrong MULTIBOOT_MAGIC");
    }

    multiboot_info_t *mb_info = (multiboot_info_t *)phys_to_virt(mb_info_phys);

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

    paging_init(&memmap);

    vm_init();

    kmalloc_init(KMALLOC_DEFAULT_SIZE);

    ata_init();

    fat32_boot_probe();

    sched_init();

    if ((mb_info->flags & (1 << 3)) && mb_info->mods_count > 0)
    {
        multiboot_module_t *mod =
            (multiboot_module_t *)phys_to_virt(mb_info->mods_addr);

        /* The whole initrd must be inside the direct-map window. */
        if (mod->mod_start >= DIRECT_MAP_LIMIT || mod->mod_end > DIRECT_MAP_LIMIT)
            panic("arch_init: initrd above the direct-map window");

        mupixfs_init(phys_to_virt(mod->mod_start));
    }

    extern void kmain(void);
    kmain();
}

void arch_idle(void)
{
    asm volatile("hlt");
}
