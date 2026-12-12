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
} __attribute__((packed));
typedef struct multiboot_info multiboot_info_t;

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
