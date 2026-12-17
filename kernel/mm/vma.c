// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/vma.h>
#include <kernel/kmalloc.h>

/*
 * Per-task VMA list operations (kernel/include/kernel/vma.h).
 *
 * The module is deliberately free of paging, PMM, scheduler and object
 * dependencies: the host test (tests/test_vma.c) compiles this file with
 * plain kmalloc/kfree stubs.  Anything that has to touch hardware or
 * object references lives in the caller (kernel/mm/user_vm.c,
 * kernel/mm/shmem.c).
 */

/* Two object-less neighbours can become one node. */
static int vma_compatible(const vma_t *a, const vma_t *b)
{
    return a->object == NULL && b->object == NULL &&
           a->kind == b->kind && a->prot == b->prot &&
           a->flags == b->flags;
}

int vma_add(vma_t **list, uintptr_t start, uintptr_t end, uint32_t prot,
            uint32_t flags, uint32_t kind, struct object_header *object)
{
    vma_t *node;
    vma_t *prev = NULL;
    vma_t **pp;

    if (!list || start >= end)
        return -1;

    pp = list;
    while (*pp && (*pp)->start < start)
    {
        prev = *pp;
        pp = &(*pp)->next;
    }

    /* Overlap with the next node, or with the previous one. */
    if (*pp && (*pp)->start < end)
        return -1;
    if (prev && prev->end > start)
        return -1;

    node = (vma_t *)kmalloc(sizeof(*node));
    if (!node)
        return -1;

    node->start = start;
    node->end = end;
    node->prot = prot;
    node->flags = flags;
    node->kind = kind;
    node->object = object;
    node->next = *pp;
    *pp = node;

    /* Coalesce with the following node first, then with the previous one. */
    if (node->next && node->end == node->next->start &&
        vma_compatible(node, node->next))
    {
        vma_t *dead = node->next;

        node->end = dead->end;
        node->next = dead->next;
        kfree(dead);
    }

    if (prev && prev->end == node->start && vma_compatible(prev, node))
    {
        prev->end = node->end;
        prev->next = node->next;
        kfree(node);
    }

    return 0;
}

vma_t *vma_find(vma_t *list, uintptr_t addr)
{
    for (vma_t *n = list; n; n = n->next)
    {
        if (addr >= n->start && addr < n->end)
            return n;
    }
    return NULL;
}

vma_t *vma_find_overlap(vma_t *list, uintptr_t start, uintptr_t end)
{
    if (start >= end)
        return NULL;

    for (vma_t *n = list; n; n = n->next)
    {
        if (n->start < end && start < n->end)
            return n;
    }
    return NULL;
}

/*
 * Allocate a detached copy of @n covering [start, end) and push it onto
 * @removed.  Returns 0 or -1.
 */
static int push_piece(vma_t **removed, const vma_t *n,
                      uintptr_t start, uintptr_t end)
{
    if (!removed)
        return 0;

    vma_t *piece = (vma_t *)kmalloc(sizeof(*piece));

    if (!piece)
        return -1;

    *piece = *n;
    piece->start = start;
    piece->end = end;
    piece->next = *removed;
    *removed = piece;
    return 0;
}

int vma_remove_range(vma_t **list, uintptr_t start, uintptr_t end,
                     vma_t **removed)
{
    int removed_any = 0;

    if (!list || start >= end)
        return -1;

    /*
     * A shm-backed node owns exactly one object reference.  Splitting it
     * would need a second reference, which this module cannot take, so a
     * partial overlap is refused before anything is changed.
     */
    for (vma_t *n = *list; n; n = n->next)
    {
        if (n->start < end && start < n->end && n->object &&
            !(n->start >= start && n->end <= end))
            return -1;
    }

    if (removed)
        *removed = NULL;

    vma_t **pp = list;
    while (*pp)
    {
        vma_t *n = *pp;

        if (n->end <= start || n->start >= end)
        {
            pp = &n->next;
            continue;
        }

        if (n->start >= start && n->end <= end)
        {
            /* Fully covered: detach the whole node. */
            *pp = n->next;
            n->next = removed ? *removed : NULL;
            if (removed)
                *removed = n;
            else
                kfree(n);
            removed_any = 1;
            continue;
        }

        if (n->start < start && n->end > end)
        {
            /* Middle: keep both ends, detach the middle. */
            vma_t *right = (vma_t *)kmalloc(sizeof(*right));

            if (!right)
                return -1;
            if (push_piece(removed, n, start, end) < 0)
            {
                kfree(right);
                return -1;
            }

            *right = *n;
            right->start = end;
            right->next = n->next;

            n->end = start;
            n->next = right;
            pp = &right->next;
            removed_any = 1;
            continue;
        }

        if (n->start < start)
        {
            /* Head trim: detach [start, n->end). */
            if (push_piece(removed, n, start, n->end) < 0)
                return -1;
            n->end = start;
            pp = &n->next;
            removed_any = 1;
            continue;
        }

        /* Tail trim: detach [n->start, end). */
        if (push_piece(removed, n, n->start, end) < 0)
            return -1;
        n->start = end;
        pp = &n->next;
        removed_any = 1;
    }

    return removed_any ? 0 : -1;
}

/* Merge every adjacent compatible pair (after a protect split). */
static void vma_coalesce(vma_t **list)
{
    vma_t *n = *list;

    while (n && n->next)
    {
        if (n->end == n->next->start && vma_compatible(n, n->next))
        {
            vma_t *dead = n->next;

            n->end = dead->end;
            n->next = dead->next;
            kfree(dead);
        }
        else
        {
            n = n->next;
        }
    }
}

int vma_protect_range(vma_t **list, uintptr_t start, uintptr_t end,
                      uint32_t prot)
{
    uintptr_t cursor = start;
    vma_t *n;

    if (!list || start >= end)
        return -1;

    /* The whole range must already be mapped. */
    for (n = *list; n && cursor < end; n = n->next)
    {
        if (n->end <= cursor)
            continue;
        if (n->start > cursor)
            return -1; /* gap */
        cursor = (n->end < end) ? n->end : end;
    }
    if (cursor < end)
        return -1;

    /* No shm node may be split (single object reference per node). */
    for (n = *list; n && n->start < end; n = n->next)
    {
        if (n->end <= start || !n->object)
            continue;
        if (n->start < start || n->end > end)
            return -1;
    }

    /* Split at @start. */
    for (n = *list; n; n = n->next)
    {
        if (start > n->start && start < n->end)
        {
            vma_t *right = (vma_t *)kmalloc(sizeof(*right));

            if (!right)
                return -1;
            *right = *n;
            right->start = start;
            right->next = n->next;
            n->end = start;
            n->next = right;
            break;
        }
    }

    /* Split at @end. */
    for (n = *list; n; n = n->next)
    {
        if (end > n->start && end < n->end)
        {
            vma_t *right = (vma_t *)kmalloc(sizeof(*right));

            if (!right)
                return -1;
            *right = *n;
            right->start = end;
            right->next = n->next;
            n->end = end;
            n->next = right;
            break;
        }
    }

    for (n = *list; n; n = n->next)
    {
        if (n->start >= start && n->end <= end)
            n->prot = prot;
    }

    vma_coalesce(list);
    return 0;
}

int vma_clone(vma_t *src, vma_t **dst)
{
    vma_t **tail = dst;

    if (!dst)
        return -1;
    *dst = NULL;

    for (vma_t *n = src; n; n = n->next)
    {
        vma_t *copy;

        /*
         * A fork does not inherit shared-memory or device mappings.  A
         * device node always carries its object, but check the kind too so
         * a future object-less device node still stays out of the child.
         */
        if (n->object || n->kind == VMA_KIND_DEVICE)
            continue;

        copy = (vma_t *)kmalloc(sizeof(*copy));
        if (!copy)
        {
            vma_destroy_all(*dst);
            *dst = NULL;
            return -1;
        }

        *copy = *n;
        copy->next = NULL;
        *tail = copy;
        tail = &copy->next;
    }

    return 0;
}

void vma_destroy_all(vma_t *list)
{
    while (list)
    {
        vma_t *next = list->next;

        kfree(list);
        list = next;
    }
}
