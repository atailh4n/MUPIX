/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _ARCH_I386_MULTIBOOT_H
#define _ARCH_I386_MULTIBOOT_H


#ifndef MULTIBOOT_MAGIC
#define MULTIBOOT_MAGIC 0x2BADB002
#endif

typedef enum multiboot_entry_type {
    MULTIBOOT_ENTRY_TYPE_MEMORY = 1,
    MULTIBOOT_ENTRY_TYPE_RESERVED = 2,
    MULTIBOOT_ENTRY_TYPE_ACPI_RECLAIMABLE = 3,
    MULTIBOOT_ENTRY_TYPE_ACPI_NVS = 4,
    MULTIBOOT_ENTRY_TYPE_BAD_MEMORY = 5
} multiboot_entry_type_t;

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <kernel/pmm.h>

/*
 * Framebuffer fields (Multiboot 1, flags bit 12).  Appended after the VBE
 * fields; framebuffer_addr is 64-bit and comes first, which is why the
 * whole tail is packed.
 */
struct multiboot_info
{
    uint32_t flags;
    uint32_t mem_lower;
    uint32_t mem_upper;
    uint32_t boot_device;
    uint32_t cmdline;
    uint32_t mods_count;
    uint32_t mods_addr;
    uint32_t syms[4];
    uint32_t mmap_length;
    uint32_t mmap_addr;
    uint32_t drives_length;
    uint32_t drives_addr;
    uint32_t config_table;
    uint32_t boot_loader_name;
    uint32_t apm_table;
    uint32_t vbe_control_info;
    uint32_t vbe_mode_info;
    uint16_t vbe_mode;
    uint16_t vbe_interface_seg;
    uint16_t vbe_interface_off;
    uint16_t vbe_interface_len;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t  framebuffer_bpp;
    uint8_t  framebuffer_type;   /* 0 indexed, 1 RGB, 2 EGA text */
    uint8_t  color_info[6];      /* palette fields or RGB masks, see below */
} __attribute__((packed));
typedef struct multiboot_info multiboot_info_t;

/* framebuffer_type values (Multiboot 1 spec, section 3.3.6). */
#define MULTIBOOT_FB_TYPE_INDEXED 0
#define MULTIBOOT_FB_TYPE_RGB     1
#define MULTIBOOT_FB_TYPE_EGA     2

/*
 * color_info layout, by framebuffer_type:
 *   INDEXED: uint32 palette_addr, uint16 palette_num_colors
 *   RGB:     uint8 red_field_position, red_mask_size,
 *            green_field_position, green_mask_size,
 *            blue_field_position, blue_mask_size
 *   EGA:     unused
 */
#define MULTIBOOT_FB_COLOR(idx)   (((const uint8_t *)mb_info->color_info)[idx])

/* True when the bootloader supplied a usable linear framebuffer. */
static inline bool multiboot_has_framebuffer(const multiboot_info_t *mbi)
{
    return mbi != NULL && (mbi->flags & (1u << 12)) != 0 &&
           mbi->framebuffer_type == MULTIBOOT_FB_TYPE_RGB &&
           mbi->framebuffer_bpp >= 8 && mbi->framebuffer_width != 0 &&
           mbi->framebuffer_height != 0 && mbi->framebuffer_pitch != 0;
}

struct multiboot_module
{
    uint32_t mod_start;
    uint32_t mod_end;
    uint32_t cmdline;
    uint32_t pad;
} __attribute__((packed));
typedef struct multiboot_module multiboot_module_t;

typedef struct
{
    uint32_t size;
    uint64_t addr;
    uint64_t len;
    uint32_t type;
} __attribute__((packed)) mmap_entry_t;

bool multiboot_build_memmap(const multiboot_info_t *mbi,
                            boot_mem_region_t *regions, size_t capacity,
                            pmm_reserved_region_t *reserved, size_t reserved_capacity,
                            boot_memmap_t *out_map);

#endif
