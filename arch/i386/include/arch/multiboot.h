#ifndef _ARCH_I386_MULTIBOOT_H
#define _ARCH_I386_MULTIBOOT_H

struct multiboot_info
{
    unsigned int flags;
    uint64_t mem;
    unsigned int boot_device;
    unsigned int cmdline;
    unsigned int mods_count;
    unsigned int mods_addr;
    unsigned int syms[4];
    unsigned int mmap_length;
    unsigned int mmap_addr;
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

#endif
