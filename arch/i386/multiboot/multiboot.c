#include <arch/multiboot.h>
#include <kernel/types.h>
#include <arch/paging.h>
#include <kernel/pmm.h>
#include <kernel/console.h>
#include <stdbool.h>

// REMARK: can be C. it's great.

bool multiboot_build_memmap(const multiboot_info_t *mbi, boot_mem_region_t *regions, size_t capacity, boot_memmap_t *out_map)
{
    if (!mbi || !regions || !out_map)
        return false;

    if (!(mbi->flags & (1 << 6)) && !(mbi->flags & (1 << 3)))
        return false;

    mmap_entry_t *entry = (mmap_entry_t *)(uintptr_t)mbi->mmap_addr;
    const uintptr_t end_addr = (uintptr_t)mbi->mmap_addr + mbi->mmap_length;

    size_t count = 0;

    while ((uintptr_t)entry < end_addr && count < capacity)
    {
        regions[count].start = (phys_addr_t)entry->addr;
        regions[count].end = (phys_addr_t)(entry->addr + entry->len);
        regions[count].usable = (entry->type == MULTIBOOT_ENTRY_TYPE_MEMORY);

        count++;

        entry = (mmap_entry_t *)((uintptr_t)entry + entry->size + sizeof(entry->size));
    }

    if (mbi->mods_count <= 0)
        return false;

    const multiboot_module_t *mod = (multiboot_module_t *)(uintptr_t)mbi->mods_addr;

    out_map->regions = regions;
    out_map->region_count = count;

    return true;
}