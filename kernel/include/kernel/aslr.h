/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ASLR_H
#define KERNEL_ASLR_H

#include <stdint.h>
#include <kernel/random.h>

/*
 * Stack ASLR-lite.
 *
 * Only the initial user stack position is randomized: the executable
 * image stays at its linked address (PIE/ASLR of the image is future
 * work).  The stack keeps its size and is shifted DOWN by a random
 * number of 4 KiB pages, so it always stays below the architecture's
 * user limit and above any program segment.
 *
 * ASLR_STACK_PAGES is the size of the shift window.  32 pages = 128 KiB
 * of entropy for the stack base.
 */
#define ASLR_STACK_PAGES 32

/* Largest possible shift (all but the zero slot), in bytes. */
#define ASLR_STACK_MAX_OFFSET ((uintptr_t)(ASLR_STACK_PAGES - 1) * 4096)

/* One random page-aligned downward shift, in bytes. */
static inline uintptr_t aslr_stack_offset(void)
{
    return (uintptr_t)(random_u32() % ASLR_STACK_PAGES) * 4096;
}

#endif /* KERNEL_ASLR_H */
