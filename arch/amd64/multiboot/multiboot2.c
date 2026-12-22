// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/multiboot2.h>
#include <arch/memlayout.h>
#include <kernel/memmap.h>
#include <string.h>

/* Multiboot2 binary tag headers (specification 1.6). */
struct mb2_tag
{
    uint32_t type;
    uint32_t size;
};

struct mb2_tag_module
{
    uint32_t type;
    uint32_t size;
    uint32_t mod_start;
    uint32_t mod_end;
    char cmdline[];
};

struct mb2_mmap_entry
{
    uint64_t base_addr;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
};

struct mb2_tag_mmap
{
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
};

struct mb2_tag_fb
{
    uint32_t type;
    uint32_t size;
    uint64_t addr;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint8_t bpp;
    uint8_t fb_type;
    uint16_t reserved;
    /* For fb_type == 1 (RGB): 6 bytes of colour field info follow here. */
    uint8_t red_pos;
    uint8_t red_mask;
    uint8_t green_pos;
    uint8_t green_mask;
    uint8_t blue_pos;
    uint8_t blue_mask;
};

static uint32_t align8(uint32_t v)
{
    return (v + 7u) & ~7u;
}

static void add_reserved(pmm_reserved_region_t *reserved, size_t max_reserved,
                         size_t *count, uint64_t start, uint64_t end)
{
    if (!reserved || !count || end <= start || *count >= max_reserved)
        return;
    reserved[*count].start = (phys_addr_t)start;
    reserved[*count].end = (phys_addr_t)end;
    (*count)++;
}

bool mb2_parse(uint64_t info_phys, mb2_parsed_t *out,
               boot_mem_region_t *regions, size_t max_regions,
               pmm_reserved_region_t *reserved, size_t max_reserved,
               boot_memmap_t *memmap)
{
    if (!out || !regions || !reserved || !memmap || info_phys == 0 ||
        info_phys >= DIRECT_MAP_LIMIT)
        return false;

    memset(out, 0, sizeof(*out));
    memset(memmap, 0, sizeof(*memmap));

    const uint8_t *base = (const uint8_t *)phys_to_virt(info_phys);
    uint32_t total_size = 0;
    memcpy(&total_size, base, sizeof(total_size));
    if (total_size < 16 || total_size > 16u * 1024u * 1024u)
        return false;
    if (info_phys + total_size > DIRECT_MAP_LIMIT)
        return false;

    out->info_phys = info_phys;
    out->info_size = total_size;

    memmap_range_t raw_usable[PMM_MAX_REGIONS];
    size_t raw_count = 0;
    size_t res_count = 0;
    bool have_acpi_v2 = false;

    /* Always reserve the low 1 MiB (BIOS/UEFI legacy area, EBDA, AP trampoline). */
    add_reserved(reserved, max_reserved, &res_count, 0, 0x100000ULL);
    /* Reserve the kernel image itself. */
    add_reserved(reserved, max_reserved, &res_count,
                 arch_kernel_phys_start(), arch_kernel_phys_end());
    /* Reserve the Multiboot2 info structure so PMM does not overwrite it. */
    add_reserved(reserved, max_reserved, &res_count,
                 info_phys, info_phys + total_size);

    uint32_t off = 8;
    while (off + sizeof(struct mb2_tag) <= total_size)
    {
        struct mb2_tag tag;
        memcpy(&tag, base + off, sizeof(tag));

        if (tag.type == MB2_TAG_END)
            break;
        if (tag.size < sizeof(struct mb2_tag) || tag.size > total_size - off)
            break;

        const uint8_t *tp = base + off;

        switch (tag.type)
        {
        case MB2_TAG_CMDLINE:
            if (!out->has_cmdline && tag.size > sizeof(struct mb2_tag))
            {
                /*
                 * The tag payload is a NUL-terminated string padded to
                 * 8 bytes.  Keep the span in the reserved info block and
                 * bound the length by the tag, never by strlen() alone.
                 */
                const char *str = (const char *)(tp + sizeof(struct mb2_tag));
                const uint32_t max =
                    tag.size - (uint32_t)sizeof(struct mb2_tag);
                uint32_t n = 0;

                while (n < max && str[n])
                    n++;
                out->has_cmdline = true;
                out->cmdline = str;
                out->cmdline_len = n;
            }
            break;

        case MB2_TAG_MODULE:
            if (!out->has_initrd && tag.size >= sizeof(struct mb2_tag_module))
            {
                struct mb2_tag_module mod;
                memcpy(&mod, tp, sizeof(mod));
                if (mod.mod_end > mod.mod_start)
                {
                    out->has_initrd = true;
                    out->initrd_start = mod.mod_start;
                    out->initrd_end = mod.mod_end;
                    add_reserved(reserved, max_reserved, &res_count,
                                 mod.mod_start, mod.mod_end);
                }
            }
            break;

        case MB2_TAG_MMAP:
            if (tag.size >= sizeof(struct mb2_tag_mmap))
            {
                struct mb2_tag_mmap mm;
                memcpy(&mm, tp, sizeof(mm));
                if (mm.entry_size >= sizeof(struct mb2_mmap_entry))
                {
                    uint32_t eoff = sizeof(struct mb2_tag_mmap);
                    while (eoff + mm.entry_size <= tag.size &&
                           raw_count < PMM_MAX_REGIONS)
                    {
                        struct mb2_mmap_entry e;
                        memcpy(&e, tp + eoff, sizeof(e));
                        eoff += mm.entry_size;

                        if (e.type != MB2_MMAP_AVAILABLE || e.length == 0)
                            continue;
                        if (e.base_addr >= DIRECT_MAP_LIMIT)
                            continue;

                        uint64_t end = e.base_addr + e.length;
                        if (end < e.base_addr || end > DIRECT_MAP_LIMIT)
                            end = DIRECT_MAP_LIMIT;
                        if (end <= e.base_addr)
                            continue;

                        raw_usable[raw_count].start = e.base_addr;
                        raw_usable[raw_count].end = end;
                        raw_count++;
                    }
                }
            }
            break;

        case MB2_TAG_FRAMEBUFFER:
            if (tag.size >= 32)
            {
                struct mb2_tag_fb fb;
                memset(&fb, 0, sizeof(fb));
                size_t copy_len = tag.size < sizeof(fb) ? tag.size : sizeof(fb);
                memcpy(&fb, tp, copy_len);

                out->fb_addr = fb.addr;
                out->fb_pitch = fb.pitch;
                out->fb_width = fb.width;
                out->fb_height = fb.height;
                out->fb_bpp = fb.bpp;
                out->fb_type = fb.fb_type;

                if (fb.fb_type == MB2_FB_TYPE_RGB && fb.addr != 0 &&
                    fb.width > 0 && fb.height > 0 && fb.pitch > 0)
                {
                    out->has_fb = true;
                    out->fb_red_pos = fb.red_pos;
                    out->fb_red_mask = fb.red_mask;
                    out->fb_green_pos = fb.green_pos;
                    out->fb_green_mask = fb.green_mask;
                    out->fb_blue_pos = fb.blue_pos;
                    out->fb_blue_mask = fb.blue_mask;
                }
                else if (fb.fb_type == MB2_FB_TYPE_EGA_TEXT)
                {
                    out->is_ega_text = true;
                }
            }
            break;

        case MB2_TAG_ACPI_NEW:
            if (tag.size > 8)
            {
                uint32_t rlen = tag.size - 8;
                if (rlen > sizeof(out->acpi_rsdp))
                    rlen = sizeof(out->acpi_rsdp);
                memcpy(out->acpi_rsdp, tp + 8, rlen);
                out->acpi_rsdp_len = rlen;
                out->has_acpi_rsdp = true;
                have_acpi_v2 = true;
            }
            break;

        case MB2_TAG_ACPI_OLD:
            if (!have_acpi_v2 && tag.size > 8)
            {
                uint32_t rlen = tag.size - 8;
                if (rlen > sizeof(out->acpi_rsdp))
                    rlen = sizeof(out->acpi_rsdp);
                memcpy(out->acpi_rsdp, tp + 8, rlen);
                out->acpi_rsdp_len = rlen;
                out->has_acpi_rsdp = true;
            }
            break;

        default:
            break;
        }

        off += align8(tag.size);
    }

    const size_t merged = memmap_range_merge(raw_usable, raw_count);
    if (merged == 0)
        return false;

    const size_t region_count = merged < max_regions ? merged : max_regions;
    for (size_t i = 0; i < region_count; i++)
    {
        regions[i].start = (phys_addr_t)raw_usable[i].start;
        regions[i].end = (phys_addr_t)raw_usable[i].end;
        regions[i].usable = true;
    }

    memmap->regions = regions;
    memmap->region_count = region_count;
    memmap->reserved = reserved;
    memmap->reserved_count = res_count;
    return true;
}
