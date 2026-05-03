#include <kernel/elf.h>
#include <kernel/vm.h>
#include <kernel/pmm.h>
#include <kernel/kernel.h>
#include <string.h>

/**
 * ELF Executable Loader
 * 
 * This module parses ELF32 binaries and loads them into memory. It handles
 * LOAD segments, performs necessary virtual memory mapping, and clears
 * BSS sections.
 */

int elf_load(void *elf_data, void **entry_point) {
    Elf32_Ehdr *header = (Elf32_Ehdr *)elf_data;

    // 1. Basic validation
    if (header->e_ident[0] != 0x7F ||
        header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' ||
        header->e_ident[3] != 'F') {
        kprint("ELF: Invalid magic number", RED, 1);
        return -1;
    }

    if (header->e_machine != 3) { // i386
        kprint("ELF: Invalid machine type (expected i386)", RED, 1);
        return -1;
    }

    // 2. Iterate through Program Headers
    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf_data + header->e_phoff);

    for (int i = 0; i < header->e_phnum; i++) {
        // Only interested in loadable segments
        if (ph[i].p_type != PT_LOAD)
            continue;

        // Security check: avoid mapping into low memory (0-4KB)
        if (ph[i].p_vaddr < 0x1000) {
            kprint("ELF: Security violation - segment below 0x1000", RED, 1);
            return -1;
        }

        if (ph[i].p_memsz < ph[i].p_filesz) {
            kprint("ELF: Malformed segment (memsz < filesz)", RED, 1);
            return -1;
        }

        // 3. Map all pages required by the segment
        uint32_t seg_start = ph[i].p_vaddr & ~0xFFF;
        uint32_t seg_end = (ph[i].p_vaddr + ph[i].p_memsz + 0xFFF) & ~0xFFF;

        for (uint32_t page = seg_start; page < seg_end; page += 0x1000) {
            // Identity mapping for now, but using VM subsystem to abstract allocation
            if (vm_map_page(page, 0, PAGE_PRESENT | PAGE_RW | PAGE_USER) < 0) {
                kprint("ELF: Failed to map page for segment", RED, 1);
                return -1;
            }
        }

        // 4. Copy segment data from file into memory
        void *dest = (void *)ph[i].p_vaddr;
        memcpy(dest, (uint8_t *)elf_data + ph[i].p_offset, ph[i].p_filesz);

        // 5. Zero out any remaining space (BSS)
        if (ph[i].p_memsz > ph[i].p_filesz) {
            memset((uint8_t *)dest + ph[i].p_filesz, 0, ph[i].p_memsz - ph[i].p_filesz);
        }
    }

    // 6. Return entry point for execution
    *entry_point = (void *)header->e_entry;
    return 0;
}
