// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/elf32.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/aslr.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/vm.h>
#include <stdint.h>
#include <string.h>

/*
 * ELF32 Executable Loader (i386)
 *
 * Validates the entire ELF header, program header table, file bounds,
 * virtual-address bounds (below the ASLR user stack window), non-overlapping
 * PT_LOAD page ranges, W^X flags, and entry point before allocating or
 * mapping a single page.  Every allocated page is zeroed so stale physical
 * RAM can never leak through segment head/tail padding.
 */

#define ELF32_MAX_PHNUM      64u
#define ELF32_USER_STACK_TOP 0xBFFFC000u
#define ELF32_USER_EXEC_MAX  (ELF32_USER_STACK_TOP - (uint32_t)ASLR_STACK_MAX_OFFSET)

static int read_phdr(const uint8_t *base, const Elf32_Ehdr *eh, uint16_t idx,
                     Elf32_Phdr *out)
{
    const size_t off = (size_t)eh->e_phoff + (size_t)idx * (size_t)eh->e_phentsize;
    memcpy(out, base + off, sizeof(*out));
    return 0;
}

int elf_validate(const void *elf_data, size_t elf_size)
{
    Elf32_Ehdr eh;

    if (!elf_data || elf_size < sizeof(eh))
        return -1;

    memcpy(&eh, elf_data, sizeof(eh));

    if (eh.e_ident[0] != 0x7F || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F')
        return -1;

    if (eh.e_ident[4] != ELFCLASS32 || eh.e_ident[5] != ELFDATA2LSB ||
        eh.e_ident[6] != 1)
        return -1;

    if (eh.e_type != ET_EXEC || eh.e_machine != EM_386 || eh.e_version != 1)
        return -1;

    if (eh.e_ehsize < sizeof(eh))
        return -1;

    if (eh.e_phnum == 0 || eh.e_phnum > ELF32_MAX_PHNUM ||
        eh.e_phentsize < sizeof(Elf32_Phdr))
        return -1;

    const uint64_t ph_table_bytes = (uint64_t)eh.e_phnum * (uint64_t)eh.e_phentsize;
    if ((uint64_t)eh.e_phoff > (uint64_t)elf_size ||
        ph_table_bytes > (uint64_t)elf_size - (uint64_t)eh.e_phoff)
        return -1;

    if (eh.e_entry < 0x1000u || eh.e_entry >= ELF32_USER_EXEC_MAX)
        return -1;

    const uint8_t *bytes = (const uint8_t *)elf_data;
    int load_count = 0;
    int entry_covered = 0;

    for (uint16_t i = 0; i < eh.e_phnum; i++)
    {
        Elf32_Phdr p;
        read_phdr(bytes, &eh, i, &p);

        if (p.p_type != PT_LOAD)
            continue;

        if (p.p_filesz > p.p_memsz)
            return -1;

        if (p.p_memsz == 0)
            continue;

        /* Reject W+X segments (W^X). */
        if ((p.p_flags & (PF_W | PF_X)) == (PF_W | PF_X))
            return -1;

        if (p.p_vaddr < 0x1000u || p.p_vaddr >= ELF32_USER_EXEC_MAX ||
            p.p_memsz > ELF32_USER_EXEC_MAX - p.p_vaddr)
            return -1;

        if ((uint64_t)p.p_offset > (uint64_t)elf_size ||
            (uint64_t)p.p_filesz > (uint64_t)elf_size - (uint64_t)p.p_offset)
            return -1;

        const uint32_t seg_start = p.p_vaddr & ~0xFFFu;
        const uint32_t seg_end = (p.p_vaddr + p.p_memsz + 0xFFFu) & ~0xFFFu;
        if (seg_end <= seg_start || seg_end > ELF32_USER_EXEC_MAX)
            return -1;

        /* Reject overlapping PT_LOAD page ranges. */
        for (uint16_t j = 0; j < i; j++)
        {
            Elf32_Phdr q;
            read_phdr(bytes, &eh, j, &q);
            if (q.p_type != PT_LOAD || q.p_memsz == 0)
                continue;
            const uint32_t q_start = q.p_vaddr & ~0xFFFu;
            const uint32_t q_end = (q.p_vaddr + q.p_memsz + 0xFFFu) & ~0xFFFu;
            if (seg_start < q_end && q_start < seg_end)
                return -1;
        }

        if (eh.e_entry >= p.p_vaddr &&
            eh.e_entry - p.p_vaddr < p.p_memsz)
            entry_covered = 1;

        load_count++;
    }

    if (load_count == 0 || !entry_covered)
        return -1;

    return 0;
}

int elf_load(const void *elf_data, size_t elf_size, void (**entry)(void),
             uintptr_t *image_end, auxv_image_t *aux)
{
    if (elf_validate(elf_data, elf_size) < 0)
    {
        console_puts("ELF: validation failed\n");
        return -1;
    }

    const uint8_t *bytes = (const uint8_t *)elf_data;
    Elf32_Ehdr header;
    memcpy(&header, bytes, sizeof(header));

    uintptr_t highest = 0;
    uintptr_t phdr_va = 0;

    for (uint16_t i = 0; i < header.e_phnum; i++)
    {
        Elf32_Phdr ph;
        read_phdr(bytes, &header, i, &ph);

        if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;
        if (header.e_phoff >= ph.p_offset &&
            header.e_phoff - ph.p_offset < ph.p_filesz)
        {
            phdr_va = auxv_phdr(header.e_phoff, ph.p_offset, ph.p_vaddr);
            break;
        }
    }

    for (uint16_t i = 0; i < header.e_phnum; i++)
    {
        Elf32_Phdr ph;
        read_phdr(bytes, &header, i, &ph);

        if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;

        const uint32_t seg_start = ph.p_vaddr & ~0xFFFu;
        const uint32_t seg_end = (ph.p_vaddr + ph.p_memsz + 0xFFFu) & ~0xFFFu;

        if (seg_end > highest)
            highest = seg_end;

        for (uint32_t page = seg_start; page < seg_end; page += 0x1000u)
        {
            const phys_addr_t phys = pmm_alloc();
            if (phys == 0)
            {
                console_puts("ELF: out of physical memory\n");
                return -1;
            }
            /* Zero the entire frame so head/tail padding leaks zero stale RAM. */
            memset(phys_to_virt(phys), 0, PMM_FRAME_SIZE);
            if (map_page(page, (uint32_t)phys,
                         PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER) < 0)
            {
                pmm_free(phys);
                console_puts("ELF: Failed to map page for segment\n");
                return -1;
            }
        }

        if (ph.p_filesz > 0)
            memcpy((void *)ph.p_vaddr, bytes + ph.p_offset, ph.p_filesz);

        /* W^X: drop write permission for non-writable segments. */
        if (!(ph.p_flags & PF_W))
            paging_user_clear_write(seg_start, seg_end - seg_start);
    }

    *entry = (void (*)(void))header.e_entry;
    if (image_end)
        *image_end = highest;
    if (aux)
    {
        aux->phdr = phdr_va;
        aux->phent = header.e_phentsize;
        aux->phnum = header.e_phnum;
        aux->entry = header.e_entry;
    }

    return 0;
}
