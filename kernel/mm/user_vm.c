// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/user_vm.h>

#include <kernel/errno.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/vma.h>

#include <arch/memlayout.h>
#include <arch/paging.h>

#include <string.h>

/*
 * Per-process user regions and the brk/mmap family
 * (kernel/include/kernel/user_vm.h).
 *
 * LAYOUT (set up once per exec by user_vm_setup):
 *
 *   low    image ... brk_start ........................ brk_limit
 *          [  ELF segments ][ heap grows up ->        ]
 *                                   ... mmap grows down ...
 *          [ <- mmap area ][ stack ][ kernel half ]
 *          mmap_hint starts at stack_base and moves DOWN
 *
 * The heap is capped at USER_HEAP_MAX and always kept at least one MiB
 * below the stack.  The mmap area walks down from the stack and checks
 * both the VMA list and the page tables, so it can never land on the heap
 * either.  Every region is a VMA node; the stack is recorded as one from
 * the start, the heap node appears when brk first grows.
 *
 * OWNERSHIP: the task that owns the address space is the only one that
 * runs these calls (or the parent after it stopped), so no lock is needed.
 */

#define USER_PAGE_SIZE 4096u
#define USER_STACK_GUARD (1024u * 1024u)

static uintptr_t align_down(uintptr_t v)
{
    return v & ~(uintptr_t)(USER_PAGE_SIZE - 1);
}

static uintptr_t align_up(uintptr_t v)
{
    return (v + USER_PAGE_SIZE - 1) & ~(uintptr_t)(USER_PAGE_SIZE - 1);
}

void user_vm_setup(process_t *task, uintptr_t image_end,
                   uintptr_t stack_base, uintptr_t stack_pages)
{
    if (!task)
        return;

    /* The caller released the old image's VMAs first (exec path). */
    task->vmas = NULL;

    task->brk_start = align_up(image_end);
    task->brk_current = task->brk_start;

    uintptr_t limit = task->brk_start + USER_HEAP_MAX;
    const uintptr_t guard =
        stack_base > USER_STACK_GUARD ? stack_base - USER_STACK_GUARD : 0;

    if (limit < task->brk_start) /* overflow */
        limit = guard;
    if (guard != 0 && limit > guard)
        limit = guard;
    if (limit < task->brk_start)
        limit = task->brk_start;
    task->brk_limit = limit;

    /* mmap grows down from just below the stack, one guard page away. */
    task->mmap_hint = stack_base >= USER_PAGE_SIZE
                          ? stack_base - USER_PAGE_SIZE
                          : stack_base;

    if (stack_pages != 0)
        (void)vma_add(&task->vmas, stack_base,
                      stack_base + stack_pages * USER_PAGE_SIZE,
                      VMA_PROT_READ | VMA_PROT_WRITE, 0, VMA_KIND_STACK, NULL);
}

/*
 * Map @len fresh zeroed anonymous pages at @start and apply @prot.
 * Frames are zeroed through the direct map before they become user
 * visible, so an mmap never exposes stale memory.  Returns 0 or -1 after
 * rolling back everything it mapped.
 */
static int map_anon_range(uintptr_t start, size_t len, uint32_t prot)
{
    const phys_addr_t dir = paging_current_dir_phys();
    uintptr_t done = 0;

    for (uintptr_t page = start; page < start + len; page += USER_PAGE_SIZE)
    {
        const phys_addr_t frame = pmm_alloc();

        if (!frame)
        {
            paging_user_unmap_range_free(dir, start, done);
            return -1;
        }

        memset(phys_to_virt(frame), 0, USER_PAGE_SIZE);

#if defined(__i386__)
        uint32_t flags = PAGING_PAGE_PRESENT | PAGING_PAGE_USER;
        if (prot & USER_PROT_WRITE)
            flags |= PAGING_PAGE_RW;
        map_page((uint32_t)page, (uint32_t)frame, flags);
#else
        uint64_t flags = 0;
        if (prot & USER_PROT_READ)
            flags |= PAGING_PAGE_R;
        if (prot & USER_PROT_WRITE)
            flags |= PAGING_PAGE_W;
        if (prot & USER_PROT_EXEC)
            flags |= PAGING_PAGE_X;
        /*
         * A PROT_NONE page still needs a valid leaf before
         * paging_user_protect() clears U; a W-only request needs R.
         */
        if (!(flags & (PAGING_PAGE_R | PAGING_PAGE_W | PAGING_PAGE_X)))
            flags = PAGING_PAGE_R;
        map_user_page((uint64_t)page, (uint64_t)frame, flags);
#endif

        done += USER_PAGE_SIZE;
    }

    paging_user_protect(dir, start, len, prot);
    return 0;
}

/* Keep the single HEAP VMA in sync with the current break. */
static void heap_vma_sync(process_t *task, uintptr_t end)
{
    vma_t **pp = &task->vmas;

    while (*pp && (*pp)->kind != VMA_KIND_HEAP)
        pp = &(*pp)->next;

    if (end <= task->brk_start)
    {
        if (*pp)
        {
            vma_t *dead = *pp;

            *pp = dead->next;
            kfree(dead);
        }
        return;
    }

    if (*pp)
    {
        (*pp)->end = end;
        return;
    }

    (void)vma_add(&task->vmas, task->brk_start, end,
                  VMA_PROT_READ | VMA_PROT_WRITE, 0, VMA_KIND_HEAP, NULL);
}

intptr_t user_brk(uintptr_t addr)
{
    process_t *task = current_proc();

    if (!task)
        return 0;

    if (addr == 0)
        return (intptr_t)task->brk_current;

    if (task->brk_start == 0 || addr < task->brk_start ||
        addr > task->brk_limit)
        return (intptr_t)task->brk_current; /* POSIX: keep the old break */

    const uintptr_t old = task->brk_current;
    const phys_addr_t dir = paging_current_dir_phys();

    if (addr > old)
    {
        const uintptr_t map_start = align_up(old);
        const uintptr_t map_end = align_up(addr);

        /* Never grow into a fixed mmap that was placed above the heap. */
        if (vma_find_overlap(task->vmas, map_start, map_end))
            return (intptr_t)old;
        /* Nor over pages that exist without a (cloned) VMA, e.g. a shm
         * mapping copied into a forked child. */
        if (map_end > map_start &&
            !paging_user_range_free(map_start, map_end - map_start))
            return (intptr_t)old;

        for (uintptr_t page = map_start; page < map_end; page += USER_PAGE_SIZE)
        {
            const phys_addr_t frame = pmm_alloc();

            if (!frame)
            {
                paging_user_unmap_range_free(dir, map_start,
                                             page - map_start);
                return (intptr_t)old;
            }

            memset(phys_to_virt(frame), 0, USER_PAGE_SIZE);
#if defined(__i386__)
            map_page((uint32_t)page, (uint32_t)frame,
                     PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER);
#else
            map_user_page((uint64_t)page, (uint64_t)frame,
                          PAGING_PAGE_R | PAGING_PAGE_W);
#endif
        }
    }
    else if (addr < old)
    {
        const uintptr_t unmap_start = align_up(addr);
        const uintptr_t unmap_end = align_up(old);

        if (unmap_end > unmap_start)
            paging_user_unmap_range_free(dir, unmap_start,
                                         unmap_end - unmap_start);
    }

    task->brk_current = addr;
    heap_vma_sync(task, align_up(addr));
    return (intptr_t)addr;
}

intptr_t user_mmap(void *addr, size_t len, int prot, int flags, int fd,
                   uint32_t offset)
{
    process_t *task = current_proc();
    uintptr_t map_addr;
    size_t map_len;

    if (!task || task->mmap_hint == 0)
        return -ENOMEM;

    if (len == 0)
        return -EINVAL;
    /*
     * W^X is a kernel rule, not a user one: an anonymous mapping may ask
     * for PROT_WRITE|PROT_EXEC explicitly (a JIT like tcc needs it).  File
     * mappings, when they exist, will never be W+X.
     */
    if ((uint32_t)prot & ~(uint32_t)(USER_PROT_READ | USER_PROT_WRITE |
                                    USER_PROT_EXEC))
        return -EINVAL;

    /* MAP_PRIVATE|MAP_ANONYMOUS is the only supported combination. */
    if (flags & USER_MAP_SHARED)
        return -EINVAL;
    if (!(flags & USER_MAP_PRIVATE) || !(flags & USER_MAP_ANONYMOUS))
        return -EINVAL;
    if (flags & ~(USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | USER_MAP_FIXED))
        return -EINVAL;
    if (fd >= 0)
        return -ENODEV; /* file-backed mappings are not supported */
    if (offset != 0)
        return -EINVAL;

    map_len = align_up(len);
    if (map_len < len)
        return -ENOMEM;

    if (flags & USER_MAP_FIXED)
    {
        map_addr = (uintptr_t)addr;

        if (map_addr & (USER_PAGE_SIZE - 1))
            return -EINVAL;
        if (map_addr < USER_PAGE_SIZE)
            return -EINVAL; /* never map the NULL page */
        if (!paging_user_range_in_bounds(map_addr, map_len))
            return -EINVAL;
        if (vma_find_overlap(task->vmas, map_addr, map_addr + map_len))
            return -EINVAL;
        if (!paging_user_range_free(map_addr, map_len))
            return -EINVAL;
    }
    else
    {
        /*
         * Top-down allocation from mmap_hint.  A page-by-page descent is
         * enough: the list is short and every candidate is checked against
         * both the VMA list and the page tables.
         */
        map_addr = align_down(task->mmap_hint);

        for (;;)
        {
            if (map_len > map_addr)
                return -ENOMEM;
            map_addr -= map_len;

            if (map_addr < USER_PAGE_SIZE || map_addr < task->brk_limit)
                return -ENOMEM;
            if (!paging_user_range_in_bounds(map_addr, map_len))
                return -ENOMEM;
            if (vma_find_overlap(task->vmas, map_addr, map_addr + map_len))
                continue;
            if (!paging_user_range_free(map_addr, map_len))
                continue;
            break;
        }

        task->mmap_hint = map_addr;
    }

    if (map_anon_range(map_addr, map_len, (uint32_t)prot) < 0)
        return -ENOMEM;

    if (vma_add(&task->vmas, map_addr, map_addr + map_len, (uint32_t)prot,
                (uint32_t)flags, VMA_KIND_ANON, NULL) < 0)
    {
        paging_user_unmap_range_free(paging_current_dir_phys(), map_addr,
                                     map_len);
        return -ENOMEM;
    }

    return (intptr_t)map_addr;
}

intptr_t user_munmap(void *addr, size_t len)
{
    process_t *task = current_proc();
    const uintptr_t start = (uintptr_t)addr;
    size_t map_len;
    vma_t *removed = NULL;

    if (!task)
        return -EINVAL;
    if (start & (USER_PAGE_SIZE - 1))
        return -EINVAL;
    if (len == 0)
        return -EINVAL;

    map_len = align_up(len);
    if (map_len < len)
        return -EINVAL;
    if (!paging_user_range_in_bounds(start, map_len))
        return -EINVAL;

    /* A shm mapping owns one object reference and cannot be split. */
    for (vma_t *n = task->vmas; n; n = n->next)
    {
        if (n->start < start + map_len && start < n->end && n->object &&
            !(n->start >= start && n->end <= start + map_len))
            return -EINVAL;
    }

    if (vma_remove_range(&task->vmas, start, start + map_len, &removed) < 0 &&
        !removed)
    {
        /* Nothing overlapped: POSIX munmap success.  An overlapping range
         * with no detached piece means allocation failed mid-way. */
        return vma_find_overlap(task->vmas, start, start + map_len)
                   ? -ENOMEM
                   : 0;
    }

    const phys_addr_t dir = paging_current_dir_phys();
    while (removed)
    {
        vma_t *next = removed->next;
        const size_t span = removed->end - removed->start;

        if (removed->object)
        {
            paging_user_unmap_range(dir, removed->start, span);
            shm_mapping_release(removed->object);
        }
        else
        {
            paging_user_unmap_range_free(dir, removed->start, span);
        }

        kfree(removed);
        removed = next;
    }

    return 0;
}

intptr_t user_mprotect(void *addr, size_t len, int prot)
{
    process_t *task = current_proc();
    const uintptr_t start = (uintptr_t)addr;
    size_t map_len;

    if (!task)
        return -EINVAL;
    if (start & (USER_PAGE_SIZE - 1))
        return -EINVAL;
    if (len == 0)
        return -EINVAL;
    if ((uint32_t)prot & ~(uint32_t)(USER_PROT_READ | USER_PROT_WRITE |
                                    USER_PROT_EXEC))
        return -EINVAL;

    map_len = align_up(len);
    if (map_len < len)
        return -EINVAL;
    if (!paging_user_range_in_bounds(start, map_len))
        return -EINVAL;

    /*
     * A device mapping's PTEs carry the uncached attribute; rewriting them
     * through the generic protect path would silently make device
     * registers cacheable.  Refuse instead.
     */
    for (vma_t *n = task->vmas; n; n = n->next)
    {
        if (n->start < start + map_len && start < n->end &&
            n->kind == VMA_KIND_DEVICE)
            return -EINVAL;
    }

    if (vma_protect_range(&task->vmas, start, start + map_len,
                          (uint32_t)prot) < 0)
        return -EINVAL;

    paging_user_protect(paging_current_dir_phys(), start, map_len,
                        (uint32_t)prot);
    return 0;
}
