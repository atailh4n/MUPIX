// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <arch/elf32.h>
#include <kernel/vm.h>
#include <kernel/pmm.h>
#include <string.h>
#include <arch/memlayout.h>
#include <arch/paging.h>

/**
 * ELF Executable Loader
 * 
 * This module parses ELF32 binaries and loads them into memory. It handles
 * LOAD segments, performs necessary virtual memory mapping, and clears
 * BSS sections.
 */

int elf_load(void *elf_data, void (**entry)(void), uintptr_t *image_end,
             auxv_image_t *aux) {
    const Elf32_Ehdr *header = elf_data;
    uintptr_t highest = 0;
    uintptr_t phdr_va = 0;

    // 1. Basic validation
    if (header->e_ident[0] != 0x7F ||
        header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' ||
        header->e_ident[3] != 'F') {
        console_puts("ELF: Invalid magic number"); console_putc('\n');
        return -1;
    }

    if (header->e_machine != 3) { // i386
        console_puts("ELF: Invalid machine type (expected i386)"); console_putc('\n');
        return -1;
    }

    // 2. Iterate through Program Headers
    const Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf_data + header->e_phoff);

    /*
     * AT_PHDR: the address where the program header table is mapped in
     * the new image.  user.ld places the headers inside the first
     * PT_LOAD (FILEHDR PHDRS), so the table's file offset e_phoff lies
     * in that segment's file range: its virtual address is
     * p_vaddr + (e_phoff - p_offset).  0 if no segment covers it.
     */
    for (int i = 0; i < header->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        if (header->e_phoff >= ph[i].p_offset &&
            header->e_phoff - ph[i].p_offset < ph[i].p_filesz) {
            phdr_va = auxv_phdr(header->e_phoff, ph[i].p_offset, ph[i].p_vaddr);
            break;
        }
    }

    for (int i = 0; i < header->e_phnum; i++) {
        // Only interested in loadable segments
        if (ph[i].p_type != PT_LOAD)
            continue;

        // Security check: avoid mapping into low memory (0-4KB)
        if (ph[i].p_vaddr < 0x1000) {
            console_puts("ELF: Security violation - segment below 0x1000"); console_putc('\n');
            return -1;
        }

        /*
         * The segment must stay entirely in user space: mapping at or
         * above KERNEL_VIRT_BASE would overwrite the shared kernel half.
         * The subtraction form also rejects p_vaddr + p_memsz overflow.
         */
        if (ph[i].p_vaddr >= KERNEL_VIRT_BASE ||
            ph[i].p_memsz > KERNEL_VIRT_BASE - ph[i].p_vaddr) {
            console_puts("ELF: Security violation - segment in kernel space"); console_putc('\n');
            return -1;
        }

        if (ph[i].p_memsz < ph[i].p_filesz) {
            console_puts("ELF: Malformed segment (memsz < filesz)"); console_putc('\n');
            return -1;
        }

        // 3. Map all pages required by the segment
        const uint32_t seg_start = ph[i].p_vaddr & ~0xFFF;
        const uint32_t seg_end = (ph[i].p_vaddr + ph[i].p_memsz + 0xFFF) & ~0xFFF;

        if (seg_end > highest)
            highest = seg_end;

        for (uint32_t page = seg_start; page < seg_end; page += 0x1000) {
            /* paddr 0: vm_map_page allocates a frame through the PMM. */
            if (vm_map_page(page, 0, PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER) < 0) {
                console_puts("ELF: Failed to map page for segment"); console_putc('\n');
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

        /*
         * 6. W^X: a segment without PF_W becomes read-only.  The copy
         * above ran with the pages writable; now the PTEs lose their
         * write bit.
         *
         * i386 without PAE has no NX bit, so code is read-only but still
         * executable, and data is executable too.  riscv64 maps the
         * final R/W/X permissions directly from p_flags in its ELF64
         * loader.
         */
        if (!(ph[i].p_flags & PF_W)) {
            paging_user_clear_write(seg_start, seg_end - seg_start);
        }
    }

    // 7. Return entry point for execution
    *entry = (void (*)(void))header->e_entry;
    if (image_end)
        *image_end = highest;
    if (aux) {
        aux->phdr = phdr_va;
        aux->phent = header->e_phentsize;
        aux->phnum = header->e_phnum;
        aux->entry = header->e_entry;
    }
    return 0;
}
