#include <arch/multiboot.h>
#include <kernel/types.h>
#include <arch/paging.h>
#include <kernel/pmm.h>
#include <kernel/console.h>
#include <string.h>
#include <stdbool.h>

/*
 * Multiboot memory map parsing.
 *
 * A real mmap (flags bit 6) is required. The previous fallback accepted
 * flags bit 3 (modules) as if it implied a memory map and then parsed the
 * mmap anyway; it is removed rather than faked from mem_lower/mem_upper.
 *
 * Besides the usable/non-usable regions, this also reports the ranges
 * the bootloader owns (MBI, command lines, mmap array, modules) so the
 * PMM can reserve them before it hands out any frame.
 */

static bool reserve_push(pmm_reserved_region_t *reserved, size_t capacity,
                         size_t *count, uintptr_t start, uintptr_t end)
{
    if (end <= start)
        return true;    // nothing to reserve

    if (*count >= capacity)
    {
        console_puts("[ERR] multiboot: too many reserved ranges (max ");
        console_put_hex((uint32_t)capacity);
        console_puts(")\n");
        return false;
    }

    reserved[*count].start = (phys_addr_t)start;
    reserved[*count].end   = (phys_addr_t)end;
    (*count)++;
    return true;
}

bool multiboot_build_memmap(const multiboot_info_t *mbi,
                            boot_mem_region_t *regions, size_t capacity,
                            pmm_reserved_region_t *reserved, size_t reserved_capacity,
                            boot_memmap_t *out_map)
{
    if (!mbi || !regions || !out_map)
        return false;

    // Require a real memory map. No mem_lower/mem_upper fallback.
    if (!(mbi->flags & (1 << 6)) || mbi->mmap_length == 0 || mbi->mmap_addr == 0)
        return false;

    mmap_entry_t *entry = (mmap_entry_t *)(uintptr_t)mbi->mmap_addr;
    const uintptr_t end_addr = (uintptr_t)mbi->mmap_addr + mbi->mmap_length;

    size_t count = 0;

    while ((uintptr_t)entry < end_addr)
    {
        if (count >= capacity)
        {
            console_puts("[ERR] multiboot: mmap has more than ");
            console_put_hex((uint32_t)capacity);
            console_puts(" entries\n");
            return false;
        }

        const uint64_t region_end = entry->addr + entry->len;

        regions[count].start = (phys_addr_t)entry->addr;
        // phys_addr_t is 32-bit; clamp regions that reach past 4 GiB.
        regions[count].end = (phys_addr_t)(region_end > 0xFFFFFFFFULL
                                               ? 0xFFFFFFFFULL
                                               : region_end);
        regions[count].usable = (entry->type == MULTIBOOT_ENTRY_TYPE_MEMORY);

        count++;

        entry = (mmap_entry_t *)((uintptr_t)entry + entry->size + sizeof(entry->size));
    }

    if (count == 0)
        return false;

    size_t reserved_count = 0;

    // The Multiboot info structure itself
    if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                      (uintptr_t)mbi, (uintptr_t)mbi + sizeof(multiboot_info_t)))
        return false;

    // Kernel command line
    if ((mbi->flags & (1 << 2)) && mbi->cmdline)
    {
        const uintptr_t cmd = (uintptr_t)mbi->cmdline;
        if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                          cmd, cmd + strlen((const char *)cmd) + 1))
            return false;
    }

    // Memory map array
    if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                      (uintptr_t)mbi->mmap_addr,
                      (uintptr_t)mbi->mmap_addr + mbi->mmap_length))
        return false;

    // Multiboot modules (the initrd) and their command lines
    if ((mbi->flags & (1 << 3)) && mbi->mods_count && mbi->mods_addr)
    {
        const multiboot_module_t *mods =
            (const multiboot_module_t *)(uintptr_t)mbi->mods_addr;

        for (uint32_t i = 0; i < mbi->mods_count; i++)
        {
            if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                              mods[i].mod_start, mods[i].mod_end))
                return false;

            if (mods[i].cmdline)
            {
                const uintptr_t mcmd = (uintptr_t)mods[i].cmdline;
                if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                                  mcmd, mcmd + strlen((const char *)mcmd) + 1))
                    return false;
            }
        }
    }

    out_map->regions = regions;
    out_map->region_count = count;
    out_map->reserved = reserved;
    out_map->reserved_count = reserved_count;

    return true;
}
