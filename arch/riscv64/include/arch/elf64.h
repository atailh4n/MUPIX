// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_ELF64_H
#define __ARCH_RISCV64_ELF64_H

#include <stddef.h>
#include <kernel/auxv.h>
#include <arch/trap.h>

/*
 * ELF64 program loader for riscv64 userland.
 *
 * The i386 loader (arch/i386/kernel/elf32.c) is ELF32 and maps into the i386
 * address space; this one is the riscv64 counterpart and maps into the
 * Sv39 user directory that is active when it is called (paging_switch
 * first).  Its layout constants are the user ABI of this architecture.
 */

/* User stack: 16 KiB just below USER_TOP (arch/paging.h). */
#define USER_STACK_PAGES 4

/*
 * elf64_load - Load one ET_EXEC riscv64 ELF into the active user space
 * @data:  whole file, in kernel memory
 * @size:  file size in bytes
 * @argv:  kernel copies of the argument strings (may be NULL)
 * @argc:  number of arguments
 * @envp:  kernel copies of the environment strings (may be NULL)
 * @envc:  number of environment strings
 * @out:   receives the initial trap frame (sepc/sp/a0/a1/a2/sstatus)
 * @image_end:  optional, receives the highest loaded segment end
 * @stack_base: optional, receives the first page of the user stack
 * @aux:   optional, receives AT_PHDR/AT_PHENT/AT_PHNUM/AT_ENTRY
 *         information for the auxiliary vector (kernel/auxv.h)
 *
 * Validates the header and every PT_LOAD against @size and USER_TOP,
 * maps the segments page by page with W^X permissions taken from
 * p_flags, maps a fresh stack below USER_TOP and lays out argc/argv/
 * envp and the auxiliary vector on it.  Returns 0 or -1; on failure the
 * caller owns (and must destroy) the partially populated address space.
 */
/* Validate an ELF64 riscv64 image before mutating process state. */
int elf64_validate(const void *data, size_t size);

int elf64_load(const void *data, size_t size, const char *path,
               const char *const argv[], int argc,
               const char *const envp[], int envc,
               struct trap_frame *out, uintptr_t *image_end,
               uintptr_t *stack_base, auxv_image_t *aux,
               uint32_t uid, uint32_t euid, uint32_t gid, uint32_t egid,
               int secure);

#endif /* __ARCH_RISCV64_ELF64_H */
