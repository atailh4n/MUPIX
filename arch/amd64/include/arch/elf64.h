// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_ELF64_H
#define ARCH_AMD64_ELF64_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/auxv.h>
#include <arch/idt.h>

#define USER_STACK_PAGES 16 /* 64 KiB initial user stack on amd64 */

int elf64_validate(const void *data, size_t size);

int elf64_load(const void *data, size_t size, const char *path,
               const char *const argv[], int argc,
               const char *const envp[], int envc,
               struct regs *out, uintptr_t *image_end,
               uintptr_t *stack_base_out, auxv_image_t *aux,
               uint32_t uid, uint32_t euid, uint32_t gid, uint32_t egid,
               int secure);

#endif /* ARCH_AMD64_ELF64_H */
