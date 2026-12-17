// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/multiboot.h>
#include <kernel/types.h>
#include <arch/memlayout.h>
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
 *
 * The Multiboot structure holds physical addresses.  Everything that is
 * dereferenced goes through phys_to_virt(); everything that is handed to
 * the PMM stays physical.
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

/*
 * 64-bit variant for ranges whose end is computed from a count/size
 * product. phys_addr_t is 32-bit, so an end at or above 4 GiB is
 * clamped to 0xFFFFFFFF. That loses at most the final byte, which still
 * lies in the last managed 4 KiB frame: the PMM marks whole frames, so
 * the frame is reserved anyway. Such ranges are only ever bootloader
 * data at the very top of the address space.
 */
static bool reserve_push_u64(pmm_reserved_region_t *reserved, size_t capacity,
                             size_t *count, uint64_t start, uint64_t end)
{
    if (end <= start)
        return true;
    if (start > 0xFFFFFFFFULL)
        return true;
    if (end > 0xFFFFFFFFULL)
        end = 0xFFFFFFFFULL;
    return reserve_push(reserved, capacity, count, (uintptr_t)start, (uintptr_t)end);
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

    mmap_entry_t *entry = (mmap_entry_t *)phys_to_virt(mbi->mmap_addr);
    const uintptr_t end_addr = (uintptr_t)entry + mbi->mmap_length;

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

        if (entry->addr > 0xFFFFFFFFULL)
        {
            /*
             * phys_addr_t is 32-bit, so a region that begins above 4 GiB
             * cannot be expressed at all. Record it as an empty
             * non-usable region: truncating the start address instead
             * would make it look like it covered all of low memory.
             */
            regions[count].start  = 0xFFFFFFFFu;
            regions[count].end    = 0xFFFFFFFFu;
            regions[count].usable = false;
        }
        else
        {
            regions[count].start = (phys_addr_t)entry->addr;
            // Clamp regions that reach past 4 GiB.
            regions[count].end = (phys_addr_t)(region_end > 0xFFFFFFFFULL
                                                   ? 0xFFFFFFFFULL
                                                   : region_end);
            regions[count].usable = (entry->type == MULTIBOOT_ENTRY_TYPE_MEMORY);
        }

        count++;

        entry = (mmap_entry_t *)((uintptr_t)entry + entry->size + sizeof(entry->size));
    }

    if (count == 0)
        return false;

    size_t reserved_count = 0;

    // The Multiboot info structure itself
    const uintptr_t mbi_phys = virt_to_phys(mbi);
    if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                      mbi_phys, mbi_phys + sizeof(multiboot_info_t)))
        return false;

    // Kernel command line
    if ((mbi->flags & (1 << 2)) && mbi->cmdline)
    {
        const uintptr_t cmd = (uintptr_t)mbi->cmdline;
        if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                          cmd, cmd + strlen((const char *)phys_to_virt(cmd)) + 1))
            return false;
    }

    // Memory map array
    if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                      (uintptr_t)mbi->mmap_addr,
                      (uintptr_t)mbi->mmap_addr + mbi->mmap_length))
        return false;

    // Boot loader name string (flags bit 9)
    if ((mbi->flags & (1 << 9)) && mbi->boot_loader_name)
    {
        const uintptr_t name = (uintptr_t)mbi->boot_loader_name;
        if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                          name, name + strlen((const char *)phys_to_virt(name)) + 1))
            return false;
    }

    /*
     * Bootloader symbol tables. The syms[4] array is a union:
     *   bit 4 (a.out):  [0]=tabsize, [1]=strsize, [2]=addr
     *   bit 5 (ELF):    [0]=shnum,   [1]=shsize, [2]=addr, [3]=shndx
     * The address is syms[2] in both cases; preferring bit 5 matches GRUB
     * for an ELF kernel. Sizes are count*size (ELF) or tab+str (a.out).
     */
    if (mbi->flags & (1 << 5))
    {
        const uint64_t shdr_addr = mbi->syms[2];
        const uint64_t shdr_size = (uint64_t)mbi->syms[0] * (uint64_t)mbi->syms[1];
        if (shdr_addr && shdr_size)
        {
            if (!reserve_push_u64(reserved, reserved_capacity, &reserved_count,
                                  shdr_addr, shdr_addr + shdr_size))
                return false;
        }
    }
    else if (mbi->flags & (1 << 4))
    {
        const uint64_t aout_addr = mbi->syms[2];
        const uint64_t aout_size = (uint64_t)mbi->syms[0] + (uint64_t)mbi->syms[1];
        if (aout_addr && aout_size)
        {
            if (!reserve_push_u64(reserved, reserved_capacity, &reserved_count,
                                  aout_addr, aout_addr + aout_size))
                return false;
        }
    }

    // Multiboot modules (the initrd) and their command lines
    if ((mbi->flags & (1 << 3)) && mbi->mods_count && mbi->mods_addr)
    {
        const multiboot_module_t *mods =
            (const multiboot_module_t *)phys_to_virt(mbi->mods_addr);

        // The module descriptor array itself
        if (!reserve_push_u64(reserved, reserved_capacity, &reserved_count,
                              mbi->mods_addr,
                              (uint64_t)mbi->mods_addr +
                                  (uint64_t)mbi->mods_count * sizeof(multiboot_module_t)))
            return false;

        for (uint32_t i = 0; i < mbi->mods_count; i++)
        {
            if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                              mods[i].mod_start, mods[i].mod_end))
                return false;

            if (mods[i].cmdline)
            {
                const uintptr_t mcmd = (uintptr_t)mods[i].cmdline;
                if (!reserve_push(reserved, reserved_capacity, &reserved_count,
                                  mcmd, mcmd + strlen((const char *)phys_to_virt(mcmd)) + 1))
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
