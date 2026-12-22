// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MULTIBOOT2_H
#define ARCH_MULTIBOOT2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/pmm.h>

/* Multiboot2 specification constants. */
#define MULTIBOOT2_HEADER_MAGIC     0xE85250D6u
#define MULTIBOOT2_BOOTLOADER_MAGIC 0x36D76289u

#define MB2_TAG_END              0u
#define MB2_TAG_CMDLINE          1u
#define MB2_TAG_BOOT_LOADER_NAME 2u
#define MB2_TAG_MODULE           3u
#define MB2_TAG_BASIC_MEMINFO    4u
#define MB2_TAG_MMAP             6u
#define MB2_TAG_FRAMEBUFFER      8u
#define MB2_TAG_ACPI_OLD         14u
#define MB2_TAG_ACPI_NEW         15u

#define MB2_MMAP_AVAILABLE       1u

#define MB2_FB_TYPE_INDEXED      0u
#define MB2_FB_TYPE_RGB          1u
#define MB2_FB_TYPE_EGA_TEXT     2u

typedef struct mb2_parsed
{
    /* Total Multiboot2 info structure span in physical memory. */
    uint64_t info_phys;
    uint32_t info_size;

    /* First module (MUPIXFS initrd), if present. */
    bool has_initrd;
    uint64_t initrd_start;
    uint64_t initrd_end;

    /* Linear RGB framebuffer (UEFI GOP or VBE), if present. */
    bool has_fb;
    bool is_ega_text;
    uint64_t fb_addr;
    uint32_t fb_pitch;
    uint32_t fb_width;
    uint32_t fb_height;
    uint8_t fb_bpp;
    uint8_t fb_type;
    uint8_t fb_red_pos;
    uint8_t fb_red_mask;
    uint8_t fb_green_pos;
    uint8_t fb_green_mask;
    uint8_t fb_blue_pos;
    uint8_t fb_blue_mask;

    /* ACPI RSDP copied directly from Multiboot2 tag 15 (v2) or tag 14 (v1). */
    bool has_acpi_rsdp;
    uint32_t acpi_rsdp_len;
    uint8_t acpi_rsdp[64];

    /*
     * Command line (tag type 1), as a pointer + length into the reserved
     * Multiboot2 info block.  Not NUL-terminated by contract.
     */
    bool has_cmdline;
    const char *cmdline;
    uint32_t cmdline_len;
} mb2_parsed_t;

bool mb2_parse(uint64_t info_phys, mb2_parsed_t *out,
               boot_mem_region_t *regions, size_t max_regions,
               pmm_reserved_region_t *reserved, size_t max_reserved,
               boot_memmap_t *memmap);

#endif /* ARCH_MULTIBOOT2_H */
