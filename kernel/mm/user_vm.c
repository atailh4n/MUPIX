// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/user_vm.h>

#include <kernel/device.h>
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
 * Per-process user regions and the brk/mmap/munmap/mprotect family.
 *
 * All mutations to a process's VMA list, brk/mmap metadata and user page
 * tables are serialized under process_t->mm_lock so concurrent CLONE_THREAD
 * siblings cannot race or corrupt mappings.
 */

#define USER_PAGE_SIZE   4096u
#define USER_STACK_GUARD (1024u * 1024u)

static uintptr_t align_down(uintptr_t v)
{
    return v & ~(uintptr_t)(USER_PAGE_SIZE - 1);
}

static uintptr_t align_up(uintptr_t v)
{
    return (v + USER_PAGE_SIZE - 1) & ~(uintptr_t)(USER_PAGE_SIZE - 1);
}

static int overlaps_device_mmio_area(uintptr_t start, size_t len)
{
    const uintptr_t dev_start = (uintptr_t)DEVICE_MMIO_AREA_BASE;
    const uintptr_t dev_end = dev_start + (uintptr_t)DEVICE_MMIO_AREA_SIZE;
    const uintptr_t end = start + len;

    return start < dev_end && dev_start < end;
}

void user_vm_setup(process_t *task, uintptr_t image_end,
                   uintptr_t stack_base, uintptr_t stack_pages)
{
    if (!task)
        return;

    spin_lock(&task->mm_lock);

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
    task->mmap_top = stack_base >= USER_PAGE_SIZE
                         ? stack_base - USER_PAGE_SIZE
                         : stack_base;
    task->mmap_hint = task->mmap_top;

    if (stack_pages != 0)
        (void)vma_add(&task->vmas, stack_base,
                      stack_base + stack_pages * USER_PAGE_SIZE,
                      VMA_PROT_READ | VMA_PROT_WRITE, 0, VMA_KIND_STACK, NULL);

    spin_unlock(&task->mm_lock);
}

/*
 * Install the final permissions on the first PTE store. In particular,
 * a PROT_NONE mapping must never appear readable to another thread.
 * Returns 0 or -1 after rolling back everything it mapped.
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

        int rc;
#if defined(__i386__)
        uint32_t flags = prot ? PAGING_PAGE_PRESENT | PAGING_PAGE_USER
                              : PAGING_PAGE_PROT_NONE;
        if (prot & USER_PROT_WRITE)
            flags |= PAGING_PAGE_RW;
        rc = map_page((uint32_t)page, (uint32_t)frame, flags);
#else
        uint64_t flags = 0;
        if (prot & USER_PROT_READ)
            flags |= PAGING_PAGE_R;
        if (prot & USER_PROT_WRITE)
            flags |= PAGING_PAGE_W;
        if (prot & USER_PROT_EXEC)
            flags |= PAGING_PAGE_X;
        rc = map_user_page((uint64_t)page, (uint64_t)frame, flags);
#endif
        if (rc < 0)
        {
            pmm_free(frame);
            paging_user_unmap_range_free(dir, start, done);
            return -1;
        }

        done += USER_PAGE_SIZE;
    }

    /* Preserve the range-wide TLB synchronization after installing the
     * leaves. A sibling hart may have cached an invalid translation. */
    paging_user_protect(dir, start, len, prot);
    return 0;
}

/*
 * Remove ONLY VMA_KIND_HEAP pages intersecting [unmap_start, unmap_end) and
 * free their anonymous frames.  Never touches non-heap mappings (e.g. a
 * VMA_KIND_SHM or VMA_KIND_ANON placed inside a hole punched by munmap),
 * closing the brk()-over-shm physical-frame UAF.
 */
static void brk_shrink_heap_only(process_t *task, phys_addr_t dir,
                                 uintptr_t unmap_start, uintptr_t unmap_end)
{
    vma_t **pp = &task->vmas;

    while (*pp)
    {
        vma_t *n = *pp;

        if (n->kind != VMA_KIND_HEAP || n->object != NULL ||
            n->end <= unmap_start || n->start >= unmap_end)
        {
            pp = &n->next;
            continue;
        }

        if (n->start >= unmap_start && n->end <= unmap_end)
        {
            /* Entire heap node lies in the shrunk tail: detach and free. */
            *pp = n->next;
            paging_user_unmap_range_free(dir, n->start, n->end - n->start);
            kfree(n);
        }
        else if (n->start < unmap_start && n->end <= unmap_end)
        {
            /* Trim the upper tail of this heap node. */
            const uintptr_t old_end = n->end;
            n->end = unmap_start;
            paging_user_unmap_range_free(dir, unmap_start, old_end - unmap_start);
            pp = &n->next;
        }
        else if (n->start >= unmap_start && n->end > unmap_end)
        {
            /* Trim the lower head (defensive). */
            const uintptr_t old_start = n->start;
            n->start = unmap_end;
            paging_user_unmap_range_free(dir, old_start, unmap_end - old_start);
            pp = &n->next;
        }
        else
        {
            /* Unmap range lies strictly inside this heap node: split it. */
            vma_t *right = (vma_t *)kmalloc(sizeof(*right));
            if (!right)
                return;
            *right = *n;
            right->start = unmap_end;
            right->next = n->next;
            n->end = unmap_start;
            n->next = right;
            paging_user_unmap_range_free(dir, unmap_start,
                                         unmap_end - unmap_start);
            pp = &right->next;
        }
    }
}

intptr_t user_brk(uintptr_t addr)
{
    process_t *task = current_proc();

    if (!task)
        return 0;

    spin_lock(&task->mm_lock);

    if (addr == 0)
    {
        const uintptr_t cur = task->brk_current;
        spin_unlock(&task->mm_lock);
        return (intptr_t)cur;
    }

    if (task->brk_start == 0 || addr < task->brk_start ||
        addr > task->brk_limit)
    {
        const uintptr_t cur = task->brk_current;
        spin_unlock(&task->mm_lock);
        return (intptr_t)cur; /* POSIX: keep the old break */
    }

    const uintptr_t old = task->brk_current;
    const phys_addr_t dir = paging_current_dir_phys();

    if (addr > old)
    {
        const uintptr_t map_start = align_up(old);
        const uintptr_t map_end = align_up(addr);

        if (map_end > map_start)
        {
            if (vma_find_overlap(task->vmas, map_start, map_end) ||
                overlaps_device_mmio_area(map_start, map_end - map_start) ||
                !paging_user_range_free(map_start, map_end - map_start))
            {
                spin_unlock(&task->mm_lock);
                return (intptr_t)old;
            }

            if (map_anon_range(map_start, map_end - map_start,
                               USER_PROT_READ | USER_PROT_WRITE) < 0)
            {
                spin_unlock(&task->mm_lock);
                return (intptr_t)old;
            }

            /*
             * Add [map_start, map_end) as a VMA_KIND_HEAP node; vma_add()
             * coalesces with an adjacent heap node and NEVER overlaps an
             * intervening SHM/ANON VMA in a munmap hole.
             */
            if (vma_add(&task->vmas, map_start, map_end,
                        VMA_PROT_READ | VMA_PROT_WRITE, 0,
                        VMA_KIND_HEAP, NULL) < 0)
            {
                paging_user_unmap_range_free(dir, map_start,
                                             map_end - map_start);
                spin_unlock(&task->mm_lock);
                return (intptr_t)old;
            }
        }
    }
    else if (addr < old)
    {
        const uintptr_t unmap_start = align_up(addr);
        const uintptr_t unmap_end = align_up(old);

        if (unmap_end > unmap_start)
            brk_shrink_heap_only(task, dir, unmap_start, unmap_end);
    }

    task->brk_current = addr;
    spin_unlock(&task->mm_lock);
    return (intptr_t)addr;
}

/* Search top-down in [low_bound, start_top) for a free window of @map_len. */
static uintptr_t find_mmap_gap(process_t *task, uintptr_t start_top,
                               uintptr_t low_bound, size_t map_len)
{
    uintptr_t cursor = align_down(start_top);

    while (cursor >= map_len)
    {
        uintptr_t cand = cursor - map_len;

        if (cand < low_bound || cand < USER_PAGE_SIZE)
            return 0;

        /* Skip past the reserved user/device MMIO window in one jump. */
        if (overlaps_device_mmio_area(cand, map_len))
        {
            const uintptr_t dev_base = (uintptr_t)DEVICE_MMIO_AREA_BASE;
            if (dev_base < low_bound + map_len)
                return 0;
            cursor = dev_base;
            continue;
        }

        if (!paging_user_range_in_bounds(cand, map_len))
            return 0;

        /* Jump directly below any overlapping VMA instead of stepping blindly. */
        vma_t *hit = vma_find_overlap(task->vmas, cand, cand + map_len);
        if (hit)
        {
            if (hit->start <= low_bound)
                return 0;
            cursor = align_down(hit->start);
            continue;
        }

        if (!paging_user_range_free(cand, map_len))
        {
            if (cursor <= USER_PAGE_SIZE)
                return 0;
            cursor -= USER_PAGE_SIZE;
            continue;
        }

        return cand;
    }

    return 0;
}

intptr_t user_mmap(void *addr, size_t len, int prot, int flags, int fd,
                   uint32_t offset)
{
    process_t *task = current_proc();
    uintptr_t map_addr;
    size_t map_len;

    if (!task)
        return -ENOMEM;

    if (len == 0)
        return -EINVAL;
    if ((uint32_t)prot & ~(uint32_t)(USER_PROT_READ | USER_PROT_WRITE |
                                    USER_PROT_EXEC))
        return -EINVAL;

    if (flags & USER_MAP_SHARED)
        return -EINVAL;
    if (!(flags & USER_MAP_PRIVATE) || !(flags & USER_MAP_ANONYMOUS))
        return -EINVAL;
    if (flags & ~(USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | USER_MAP_FIXED))
        return -EINVAL;
    if (fd >= 0)
        return -ENODEV;
    if (offset != 0)
        return -EINVAL;

    map_len = align_up(len);
    if (map_len < len)
        return -ENOMEM;

    spin_lock(&task->mm_lock);

    if (task->mmap_top == 0)
    {
        spin_unlock(&task->mm_lock);
        return -ENOMEM;
    }

    if (flags & USER_MAP_FIXED)
    {
        map_addr = (uintptr_t)addr;

        if (map_addr & (USER_PAGE_SIZE - 1))
        {
            spin_unlock(&task->mm_lock);
            return -EINVAL;
        }
        if (map_addr < USER_PAGE_SIZE)
        {
            spin_unlock(&task->mm_lock);
            return -EINVAL; /* never map the NULL page */
        }
        if (!paging_user_range_in_bounds(map_addr, map_len) ||
            overlaps_device_mmio_area(map_addr, map_len))
        {
            spin_unlock(&task->mm_lock);
            return -EINVAL;
        }
        if (vma_find_overlap(task->vmas, map_addr, map_addr + map_len) ||
            !paging_user_range_free(map_addr, map_len))
        {
            spin_unlock(&task->mm_lock);
            return -EINVAL;
        }
    }
    else
    {
        /*
         * Search top-down from mmap_hint; if we hit brk_limit, wrap around
         * once from mmap_top so VA space freed by munmap() is reclaimed.
         */
        const uintptr_t low =
            task->brk_limit > USER_PAGE_SIZE ? task->brk_limit : USER_PAGE_SIZE;

        map_addr = find_mmap_gap(task, task->mmap_hint, low, map_len);
        if (map_addr == 0 && task->mmap_hint < task->mmap_top)
            map_addr = find_mmap_gap(task, task->mmap_top, low, map_len);
        if (map_addr == 0)
        {
            spin_unlock(&task->mm_lock);
            return -ENOMEM;
        }

        task->mmap_hint = map_addr;
    }

    if (map_anon_range(map_addr, map_len, (uint32_t)prot) < 0)
    {
        spin_unlock(&task->mm_lock);
        return -ENOMEM;
    }

    if (vma_add(&task->vmas, map_addr, map_addr + map_len, (uint32_t)prot,
                (uint32_t)flags, VMA_KIND_ANON, NULL) < 0)
    {
        paging_user_unmap_range_free(paging_current_dir_phys(), map_addr,
                                     map_len);
        spin_unlock(&task->mm_lock);
        return -ENOMEM;
    }

    spin_unlock(&task->mm_lock);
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

    spin_lock(&task->mm_lock);

    /* A shm/device mapping owns one object reference and cannot be split. */
    for (vma_t *n = task->vmas; n; n = n->next)
    {
        if (n->start < start + map_len && start < n->end && n->object &&
            !(n->start >= start && n->end <= start + map_len))
        {
            spin_unlock(&task->mm_lock);
            return -EINVAL;
        }
    }

    if (vma_remove_range(&task->vmas, start, start + map_len, &removed) < 0 &&
        !removed)
    {
        const int had_overlap =
            vma_find_overlap(task->vmas, start, start + map_len) != NULL;
        spin_unlock(&task->mm_lock);
        return had_overlap ? -ENOMEM : 0;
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

    /* Reclaim VA hint when unmapping above the current hint. */
    if (start + map_len > task->mmap_hint && start + map_len <= task->mmap_top)
        task->mmap_hint = start + map_len;

    spin_unlock(&task->mm_lock);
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

    spin_lock(&task->mm_lock);

    for (vma_t *n = task->vmas; n; n = n->next)
    {
        if (n->start < start + map_len && start < n->end)
        {
            if (n->kind == VMA_KIND_DEVICE)
            {
                spin_unlock(&task->mm_lock);
                return -EINVAL;
            }
            /*
             * Never upgrade a read-only SHM / display capability mapping to
             * writable via mprotect() — capability rights are enforced at
             * map time and recorded in n->flags (SHM_MAP_WRITABLE).
             */
            if (n->kind == VMA_KIND_SHM &&
                ((uint32_t)prot & USER_PROT_WRITE) &&
                !(n->flags & SHM_MAP_WRITABLE))
            {
                spin_unlock(&task->mm_lock);
                return -EACCES;
            }
        }
    }

    if (vma_protect_range(&task->vmas, start, start + map_len,
                          (uint32_t)prot) < 0)
    {
        spin_unlock(&task->mm_lock);
        return -EINVAL;
    }

    paging_user_protect(paging_current_dir_phys(), start, map_len,
                        (uint32_t)prot);
    spin_unlock(&task->mm_lock);
    return 0;
}
