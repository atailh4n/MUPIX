#include <kernel/elf.h>
#include <kernel/memorymgr.h>
#include <string.h>
#include <arch/vga.h>

int elf_load(void *elf_data, void **entry_point) {
    Elf32_Ehdr *header = (Elf32_Ehdr *)elf_data;

    if (header->e_ident[0] != 0x7F || 
        header->e_ident[1] != 'E' || 
        header->e_ident[2] != 'L' || 
        header->e_ident[3] != 'F') {
        kprint("ELF: Invalid magic", RED, 1);
        return -1;
    }

    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf_data + header->e_phoff);

    for (int i = 0; i < header->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            void *dest = (void *)ph[i].p_vaddr;
            memcpy(dest, (uint8_t *)elf_data + ph[i].p_offset, ph[i].p_filesz);
            if (ph[i].p_memsz > ph[i].p_filesz) {
                memset((uint8_t *)dest + ph[i].p_filesz, 0, ph[i].p_memsz - ph[i].p_filesz);
            }
        }
    }

    *entry_point = (void *)header->e_entry;
    return 0;
}
