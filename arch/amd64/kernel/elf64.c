// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <arch/elf64.h>
#include <arch/gdt.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/aslr.h>
#include <kernel/pmm.h>
#include <kernel/random.h>
#include <kernel/sched.h>

typedef struct
{
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct
{
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

_Static_assert(sizeof(Elf64_Ehdr) == 64, "bad Elf64_Ehdr size");
_Static_assert(sizeof(Elf64_Phdr) == 56, "bad Elf64_Phdr size");

#define EI_MAG0     0
#define EI_CLASS    4
#define EI_DATA     5
#define ELFCLASS64  2
#define ELFDATA2LSB 1

#define ET_EXEC     2
#define EM_X86_64   62
#define PT_LOAD     1

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define PAGE_SIZE        4096ULL
#define USER_MIN_ADDR    0x1000ULL
#define MAX_VEC          32
#define ELF64_MAX_PHNUM  64u

static uint64_t align_down(uint64_t v)
{
    return v & ~(PAGE_SIZE - 1);
}

static uint64_t align_up(uint64_t v)
{
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

static void read_phdr64(const uint8_t *file, const Elf64_Ehdr *eh, uint16_t idx,
                        Elf64_Phdr *out)
{
    const uint64_t off = eh->e_phoff + (uint64_t)idx * (uint64_t)eh->e_phentsize;
    memcpy(out, file + off, sizeof(*out));
}

static int stack_write(const phys_addr_t *frames, uint64_t stack_base,
                       uint64_t va, const void *src, uint64_t len)
{
    const uint64_t stack_end = stack_base + USER_STACK_PAGES * PAGE_SIZE;
    const uint8_t *s = src;

    if (len == 0)
        return 0;
    if (va < stack_base || len > stack_end - va)
        return -1;

    while (len > 0)
    {
        uint64_t page = (va - stack_base) / PAGE_SIZE;
        uint64_t off = va & (PAGE_SIZE - 1);
        uint64_t chunk = PAGE_SIZE - off;
        uint8_t *dst;

        if (chunk > len)
            chunk = len;

        dst = (uint8_t *)phys_to_virt(frames[page]) + off;
        memcpy(dst, s, chunk);

        va += chunk;
        s += chunk;
        len -= chunk;
    }
    return 0;
}

int elf64_validate(const void *data, size_t size)
{
    const uint8_t *file = (const uint8_t *)data;
    Elf64_Ehdr eh;

    if (!data || size < sizeof(eh))
        return -1;
    memcpy(&eh, file, sizeof(eh));

    if (eh.e_ident[EI_MAG0] != 0x7F || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F')
        return -1;
    if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB)
        return -1;
    if (eh.e_type != ET_EXEC || eh.e_machine != EM_X86_64 || eh.e_version != 1)
        return -1;
    if (eh.e_ehsize < sizeof(eh))
        return -1;
    if (eh.e_phnum == 0 || eh.e_phnum > ELF64_MAX_PHNUM ||
        eh.e_phentsize < sizeof(Elf64_Phdr))
        return -1;
    if (eh.e_phoff > size ||
        (uint64_t)eh.e_phnum * (uint64_t)eh.e_phentsize > size - eh.e_phoff)
        return -1;

    const uint64_t stack_low = USER_TOP - USER_STACK_PAGES * PAGE_SIZE -
                               ASLR_STACK_MAX_OFFSET;
    if (eh.e_entry < USER_MIN_ADDR || eh.e_entry >= stack_low)
        return -1;

    int load_count = 0;
    int entry_covered = 0;

    for (uint16_t i = 0; i < eh.e_phnum; i++)
    {
        Elf64_Phdr p;
        read_phdr64(file, &eh, i, &p);

        if (p.p_type != PT_LOAD)
            continue;

        if (p.p_memsz < p.p_filesz)
            return -1;
        if (p.p_memsz == 0)
            continue;

        /* Hardware W^X enforcement. */
        if ((p.p_flags & (PF_W | PF_X)) == (PF_W | PF_X))
            return -1;

        if (p.p_vaddr < USER_MIN_ADDR || p.p_vaddr >= stack_low)
            return -1;
        if (p.p_memsz > stack_low - p.p_vaddr)
            return -1;
        if (p.p_offset > size || p.p_filesz > size - p.p_offset)
            return -1;

        const uint64_t start = align_down(p.p_vaddr);
        const uint64_t end = align_up(p.p_vaddr + p.p_memsz);
        if (end <= start || end > stack_low)
            return -1;

        for (uint16_t j = 0; j < i; j++)
        {
            Elf64_Phdr q;
            read_phdr64(file, &eh, j, &q);
            if (q.p_type != PT_LOAD || q.p_memsz == 0)
                continue;
            const uint64_t qstart = align_down(q.p_vaddr);
            const uint64_t qend = align_up(q.p_vaddr + q.p_memsz);
            if (start < qend && qstart < end)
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

int elf64_load(const void *data, size_t size, const char *path,
               const char *const argv[], int argc,
               const char *const envp[], int envc,
               struct regs *out, uintptr_t *image_end,
               uintptr_t *stack_base_out, auxv_image_t *aux)
{
    const uint8_t *file = data;
    Elf64_Ehdr eh_copy;
    const Elf64_Ehdr *eh = &eh_copy;
    phys_addr_t frames[USER_STACK_PAGES];
    uint64_t highest = 0;
    uintptr_t phdr_va = 0;
    auxv_pair_t auxv[AUXV_PAIRS];
    auxv_image_t aux_img;
    const uint64_t stack_offset = (uint64_t)aslr_stack_offset();
    uint64_t stack_base = USER_TOP - USER_STACK_PAGES * PAGE_SIZE - stack_offset;
    uint64_t sp = USER_TOP - stack_offset;
    uint64_t arg_ptrs[MAX_VEC];
    uint64_t env_ptrs[MAX_VEC];
    uint64_t vec[MAX_VEC + 1];
    uint64_t argv_va, envp_va = 0;
    uint64_t path_va, random_va;
    uint8_t random[AUXV_RANDOM_BYTES];

    if (!data || !out || argc < 0 || argc > MAX_VEC || envc < 0 || envc > MAX_VEC)
        return -1;
    if ((argc > 0 && !argv) || (envc > 0 && !envp))
        return -1;

    if (elf64_validate(data, size) < 0)
        return -1;
    memcpy(&eh_copy, file, sizeof(eh_copy));

    for (uint16_t i = 0; i < eh->e_phnum; i++)
    {
        Elf64_Phdr p_copy;
        const Elf64_Phdr *p = &p_copy;
        uint64_t flags = 0;
        uint64_t seg_start, seg_end;

        read_phdr64(file, eh, i, &p_copy);
        if (p->p_type != PT_LOAD || p->p_memsz == 0)
            continue;

        if (phdr_va == 0 && eh->e_phoff >= p->p_offset &&
            eh->e_phoff - p->p_offset < p->p_filesz)
            phdr_va = auxv_phdr((uintptr_t)eh->e_phoff, (uintptr_t)p->p_offset,
                                (uintptr_t)p->p_vaddr);

        if (p->p_flags & PF_R)
            flags |= PAGING_PAGE_R;
        if (p->p_flags & PF_W)
            flags |= PAGING_PAGE_W;
        if (p->p_flags & PF_X)
            flags |= PAGING_PAGE_X;
        if (!(flags & (PAGING_PAGE_R | PAGING_PAGE_W | PAGING_PAGE_X)))
            flags = PAGING_PAGE_R;

        seg_start = align_down(p->p_vaddr);
        seg_end = align_up(p->p_vaddr + p->p_memsz);

        if (seg_end > highest)
            highest = seg_end;

        for (uint64_t va = seg_start; va < seg_end; va += PAGE_SIZE)
        {
            phys_addr_t frame = pmm_alloc();
            if (!frame)
                return -1;
            uint8_t *page = (uint8_t *)phys_to_virt(frame);
            memset(page, 0, PAGE_SIZE);

            const uint64_t copy_start = va > p->p_vaddr ? va : p->p_vaddr;
            const uint64_t file_end = p->p_vaddr + p->p_filesz;
            const uint64_t copy_end =
                (va + PAGE_SIZE) < file_end ? (va + PAGE_SIZE) : file_end;

            if (copy_end > copy_start)
            {
                memcpy(page + (copy_start - va),
                       file + p->p_offset + (copy_start - p->p_vaddr),
                       copy_end - copy_start);
            }

            if (map_user_page(va, frame, flags) < 0)
            {
                pmm_free(frame);
                return -1;
            }
        }
    }

    for (int i = 0; i < USER_STACK_PAGES; i++)
    {
        frames[i] = pmm_alloc();
        if (!frames[i])
            return -1;
        memset(phys_to_virt(frames[i]), 0, PAGE_SIZE);
        if (map_user_page(stack_base + (uint64_t)i * PAGE_SIZE, frames[i],
                          PAGING_PAGE_R | PAGING_PAGE_W) < 0)
        {
            pmm_free(frames[i]);
            return -1;
        }
    }

    {
        uint64_t len = strlen(path) + 1;
        sp -= len;
        if (stack_write(frames, stack_base, sp, path, len) < 0)
            return -1;
        path_va = sp;
    }
    for (int i = argc - 1; i >= 0; i--)
    {
        uint64_t len = strlen(argv[i]) + 1;
        sp -= len;
        if (stack_write(frames, stack_base, sp, argv[i], len) < 0)
            return -1;
        arg_ptrs[i] = sp;
    }
    for (int i = envc - 1; i >= 0; i--)
    {
        uint64_t len = strlen(envp[i]) + 1;
        sp -= len;
        if (stack_write(frames, stack_base, sp, envp[i], len) < 0)
            return -1;
        env_ptrs[i] = sp;
    }

    random_bytes(random, sizeof(random));
    sp -= sizeof(random);
    sp &= ~(uint64_t)7;
    random_va = sp;
    if (stack_write(frames, stack_base, sp, random, sizeof(random)) < 0)
        return -1;

    aux_img.phdr = phdr_va;
    aux_img.phent = eh->e_phentsize;
    aux_img.phnum = eh->e_phnum;
    aux_img.entry = eh->e_entry;
    sched_task_t *current = sched_get_current();
    auxv_build(auxv, &aux_img, (uintptr_t)path_va, (uintptr_t)random_va,
               current && current->proc ? current->proc->uid : 0,
               current && current->proc ? current->proc->gid : 0, 0);

    sp &= ~(uint64_t)7;
    {
        const uint64_t block =
            AUXV_PAIRS * AUXV_PAIR_WORDS * sizeof(uint64_t) +
            (uint64_t)(envc + 1) * sizeof(uint64_t) +
            (uint64_t)(argc + 1) * sizeof(uint64_t);

        if (sp < stack_base + block)
            return -1;
        sp -= (sp - block) & (uint64_t)15;
    }

    sp -= AUXV_PAIRS * AUXV_PAIR_WORDS * sizeof(uint64_t);
    if (stack_write(frames, stack_base, sp, auxv, sizeof(auxv)) < 0)
        return -1;

    sp -= (uint64_t)(envc + 1) * sizeof(uint64_t);
    for (int i = 0; i < envc; i++)
        vec[i] = env_ptrs[i];
    vec[envc] = 0;
    if (stack_write(frames, stack_base, sp, vec,
                    (uint64_t)(envc + 1) * sizeof(uint64_t)) < 0)
        return -1;
    envp_va = sp;

    sp -= (uint64_t)(argc + 1) * sizeof(uint64_t);
    for (int i = 0; i < argc; i++)
        vec[i] = arg_ptrs[i];
    vec[argc] = 0;
    if (stack_write(frames, stack_base, sp, vec,
                    (uint64_t)(argc + 1) * sizeof(uint64_t)) < 0)
        return -1;
    argv_va = sp;

    if ((sp & 15) != 0 || sp < stack_base)
        return -1;

    memset(out, 0, sizeof(*out));
    out->rip = eh->e_entry;
    out->cs = GDT_USER_CS;
    out->rflags = 0x202ULL; /* IF = 1, reserved bit 1 = 1 */
    out->rsp = sp;
    out->ss = GDT_USER_DS;
    out->rdi = (uint64_t)argc;
    out->rsi = argv_va;
    out->rdx = envp_va;

    if (image_end)
        *image_end = highest;
    if (stack_base_out)
        *stack_base_out = stack_base;
    if (aux)
        *aux = aux_img;
    return 0;
}
