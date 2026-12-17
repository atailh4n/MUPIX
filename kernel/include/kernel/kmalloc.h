/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_KMALLOC_H
#define KERNEL_KMALLOC_H

#include <stddef.h>
#include <stdint.h>

/**
 * Kernel heap default size used when the caller does not know how much
 * memory is safe to consume (e.g. early boot before policy tuning).
 */
#define KMALLOC_DEFAULT_SIZE (4 * 1024 * 1024)

/*
 * Allocation contract:
 *
 *  - kmalloc(size) returns NULL when the request cannot be satisfied
 *    (heap exhausted, size overflow, heap not initialized).  It never
 *    panics; every caller is expected to check.
 *  - kmalloc_fatal(size, what) is the explicit "this allocation must
 *    succeed" policy for boot/critical paths: it panics with @what.
 *  - Returned storage is aligned for any object type (_Alignof(max_align_t))
 *    and remains valid until kfree().
 *  - kfree(NULL) is a no-op.  kfree() of a pointer that was not returned
 *    by kmalloc(), of an already-freed pointer, or of a misaligned
 *    pointer is a kernel bug and panics with a diagnostic.
 */
void kmalloc_init(size_t heap_size);
void *kmalloc(size_t size);
void *kmalloc_fatal(size_t size, const char *what);
void kfree(void *ptr);

#endif
