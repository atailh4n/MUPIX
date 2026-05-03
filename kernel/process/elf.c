#include <kernel/elf.h>
#include <kernel/malloc.h>
#include <kernel/kernel.h>
#include <string.h>
#include <arch/vga.h>

int elf_load(void *elf_data, void **entry_point)
{
    Elf32_Ehdr *header = (Elf32_Ehdr *)elf_data;

    if (header->e_ident[0] != 0x7F ||
        header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' ||
        header->e_ident[3] != 'F')
    {
        kprint("ELF: Invalid magic", RED, 1);
        return -1;
    }

    if (header->e_machine != 3)
    {
        kprint("ELF: Invalid machine type", RED, 1);
        return -1;
    }

    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf_data + header->e_phoff);

    for (int i = 0; i < header->e_phnum; i++)
    {
        if (ph[i].p_type != PT_LOAD)
            continue;

        if (ph[i].p_vaddr < 0x1000)
        {
            kprint("ELF: Segment below 0x1000", RED, 1);
            return -1;
        }

        if (ph[i].p_memsz < ph[i].p_filesz)
        {
            kprint("ELF: memsz < filesz", RED, 1);
            return -1;
        }

        // Segmentin kapladığı tüm sayfaları map'le
        uint32_t seg_start = ph[i].p_vaddr & ~0xFFF;
        uint32_t seg_end = (ph[i].p_vaddr + ph[i].p_memsz + 0xFFF) & ~0xFFF;

        for (uint32_t page = seg_start; page < seg_end; page += 0x1000)
        {
            // Identity map — fiziksel == sanal, USER erişimine aç
            map_page(page, page, PAGE_PRESENT | PAGE_RW | PAGE_USER);
        }

        // Şimdi güvenle yaz
        void *dest = (void *)ph[i].p_vaddr;
        memcpy(dest, (uint8_t *)elf_data + ph[i].p_offset, ph[i].p_filesz);

        if (ph[i].p_memsz > ph[i].p_filesz)
            memset((uint8_t *)dest + ph[i].p_filesz, 0, ph[i].p_memsz - ph[i].p_filesz);
    }

    *entry_point = (void *)header->e_entry;
    return 0;
}
