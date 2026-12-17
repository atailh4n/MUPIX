/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _SYS_MMAN_H
#define _SYS_MMAN_H

#include <stddef.h>
#include <stdint.h>

/*
 * Memory-mapping interface (syscalls 38..41, see sdk/ABI.md section 7).
 *
 * Only anonymous private mappings are supported:
 *
 *   mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
 *
 * MAP_FIXED honors the address when the whole range is free and
 * page-aligned.  Without it the kernel allocates top-down from just below
 * the stack.  MAP_SHARED and file-backed mappings are rejected.
 */

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20

#define MAP_FAILED ((void *)-1)

/* Returns the mapping address, or MAP_FAILED with errno set. */
void *mmap(void *addr, size_t len, int prot, int flags, int fd,
           uint32_t offset);
int munmap(void *addr, size_t len);
int mprotect(void *addr, size_t len, int prot);

/*
 * brk(2): set the program break, or query it with NULL.  Returns the
 * resulting break (the old one if the request is out of range).
 */
void *brk(void *addr);

/* sbrk(2): move the break by @increment; returns the previous break or
 * (void *)-1 with errno = ENOMEM. */
void *sbrk(intptr_t increment);

#endif /* _SYS_MMAN_H */
