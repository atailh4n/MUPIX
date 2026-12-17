/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_ELF32_H
#define ARCH_I386_ELF32_H

#include <stdint.h>
#include <stddef.h>
#include <kernel/auxv.h>

#define ELF_MAGIC 0x464C457F

typedef uint32_t Elf32_Addr;
typedef uint16_t Elf32_Half;
typedef uint32_t Elf32_Off;
typedef int32_t  Elf32_Sword;
typedef uint32_t Elf32_Word;

typedef struct {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
} Elf32_Ehdr;

typedef struct {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
} Elf32_Phdr;

#define PT_LOAD 1

/* Program-header flags. */
#define PF_X 0x1
#define PF_W 0x2
#define PF_R 0x4

#define ET_EXEC    2
#define EM_386     3
#define ELFCLASS32 1
#define ELFDATA2LSB 1

/*
 * elf_validate - Validate an ELF32 i386 image before mutating process state
 * Returns 0 if valid, -1 if malformed or out-of-bounds.
 */
int elf_validate(const void *elf_data, size_t elf_size);

/*
 * elf_load - Load one ELF32 i386 image into the active user space
 * @elf_data:   whole file, in kernel memory
 * @elf_size:   exact byte size of @elf_data
 * @entry:      receives e_entry
 * @image_end:  optional, receives the highest loaded segment end
 * @aux:        optional, receives AT_PHDR/AT_PHENT/AT_PHNUM/AT_ENTRY
 *              information for the auxiliary vector (kernel/auxv.h)
 *
 * Returns 0 or -1.
 */
int elf_load(const void *elf_data, size_t elf_size, void (**entry)(void),
             uintptr_t *image_end, auxv_image_t *aux);

#endif
