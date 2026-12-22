// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VMA_H
#define KERNEL_VMA_H

#include <stddef.h>
#include <stdint.h>

/**
 * Per-task virtual-memory-area list (kernel/mm/vma.c).
 *
 * Every user mapping of a task -- the ELF image, the stack, the brk heap,
 * anonymous mmap regions and shared-memory mappings -- is described by one
 * struct vma, kept sorted by @start and non-overlapping.  The list is the
 * single source of truth for "what does this task have mapped, and with
 * which permissions"; the page tables are the hardware view of it.
 *
 * LOCKING: the list belongs to one task and is only touched by that task,
 * or after it has stopped running (fork clones the parent's list, reap
 * releases the zombie's).  Exactly like the handle table and the old shm
 * mapping list, it needs no lock.
 *
 * OBJECT REFERENCES: a node with @object non-NULL (kind VMA_KIND_SHM or
 * VMA_KIND_DEVICE) owns one reference on that object.  The list routines
 * themselves never take or drop references; the caller that creates the
 * node takes one and the code that destroys the node drops it
 * (process_release_mappings() at exec/reap, shm_unmap() for a single
 * mapping).
 */

struct object_header;

/* Protection bits, numerically equal to the user PROT_* values. */
#define VMA_PROT_NONE  0u
#define VMA_PROT_READ  (1u << 0)
#define VMA_PROT_WRITE (1u << 1)
#define VMA_PROT_EXEC  (1u << 2)

/* Node kinds. */
#define VMA_KIND_ANON  0u /* anonymous mmap / brk pages        */
#define VMA_KIND_SHM   1u /* shared-memory object mapping     */
#define VMA_KIND_STACK 2u /* the user stack                   */
#define VMA_KIND_HEAP  3u /* the brk heap                     */
/*
 * A device MMIO window mapped by mmio_map().  Object-backed like a shm
 * node: @object references the device capability, so the generic teardown
 * paths (munmap, exec, reap) clear the PTEs WITHOUT returning the frames
 * to the PMM -- device frames are not PMM-owned.  Never split, never
 * inherited by fork, never mprotect'ed (the uncached PTE attribute must
 * survive; mmio_map sets it once).
 */
#define VMA_KIND_DEVICE 4u

typedef struct vma
{
    uintptr_t start;             /* inclusive, page aligned */
    uintptr_t end;               /* exclusive, page aligned */
    uint32_t prot;               /* VMA_PROT_* */
    uint32_t flags;              /* caller-defined (mmap flags) */
    uint32_t kind;               /* VMA_KIND_* */
    struct object_header *object;/* referenced object, or NULL */
    struct vma *next;
} vma_t;

/**
 * vma_add - Insert [start, end)
 *
 * Rejects an invalid or overlapping range and merges the new node with an
 * adjacent compatible node.  Only object-less nodes merge (two shm
 * mappings stay separate even when adjacent, because each owns its own
 * object reference).  Returns 0 or -1 (overlap / out of memory).
 */
int vma_add(vma_t **list, uintptr_t start, uintptr_t end, uint32_t prot,
            uint32_t flags, uint32_t kind, struct object_header *object);

/** vma_find - Node containing @addr, or NULL. */
vma_t *vma_find(vma_t *list, uintptr_t addr);

/** vma_find_overlap - First node intersecting [start, end), or NULL. */
vma_t *vma_find_overlap(vma_t *list, uintptr_t start, uintptr_t end);

/**
 * vma_remove_range - Remove [start, end), splitting nodes at the edges
 *
 * Every detached piece is appended to @removed (sorted by start) so the
 * caller can unmap its pages and free anonymous frames or drop object
 * references.  A range that only partially covers a shm-backed node is
 * refused (-1, nothing changed): splitting it would duplicate the single
 * object reference.  Returns 0 when something was removed, -1 otherwise
 * (no overlap, partial shm, or allocation failure with @removed holding
 * whatever was already detached).
 */
int vma_remove_range(vma_t **list, uintptr_t start, uintptr_t end,
                     vma_t **removed);

/**
 * vma_protect_range - Change the protection of [start, end)
 *
 * Requires the range to be fully covered by VMAs (splitting nodes at the
 * edges when needed).  A partial shm-backed node is refused for the same
 * reason as in vma_remove_range.  Returns 0 or -1 (gap, partial shm,
 * allocation failure).
 */
int vma_protect_range(vma_t **list, uintptr_t start, uintptr_t end,
                     uint32_t prot);

/**
 * vma_clone - Deep-copy @src into @dst (fork)
 *
 * Shared-memory and device nodes are skipped: a fork does not inherit
 * those mappings (the child's address space is an eager page copy, and the
 * object mapping belongs to the parent).  The copy is independent: freeing
 * or changing one list never affects the other.  Returns 0 or -1 (out of
 * memory; @dst stays empty).
 */
int vma_clone(vma_t *src, vma_t **dst);

/**
 * vma_destroy_all - Free every node of @list
 *
 * Frees the nodes only; object references are the caller's business (see
 * process_release_mappings()).
 */
void vma_destroy_all(vma_t *list);

static inline int vma_skip_fork(const vma_t *vma)
{
    return vma->object != NULL || vma->kind == VMA_KIND_DEVICE ||
           vma->kind == VMA_KIND_SHM;
}

/* Return non-zero if @vaddr belongs to a non-fork-inherited VMA (SHM/DEVICE). */
static inline int vma_addr_skip_fork(const vma_t *list, uintptr_t vaddr)
{
    for (const vma_t *n = list; n; n = n->next)
    {
        if (vaddr >= n->start && vaddr < n->end)
            return vma_skip_fork(n);
    }
    return 0;
}

#endif /* KERNEL_VMA_H */
