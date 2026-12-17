// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/shmem.h>

#include <kernel/fd.h>
#include <kernel/errno.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vma.h>

#include <arch/memlayout.h>
#include <arch/paging.h>

#include <string.h>

/*
 * Shared-memory objects (IPC-3).
 *
 * Body: a contiguous physical run of zeroed frames.  The run is allocated
 * with pmm_alloc_contiguous() and freed one frame at a time by the type's
 * destroy callback, which object_dereference() calls at ref_count == 0.
 *
 * REFERENCES
 *   - one per handle (object manager),
 *   - one per user mapping (a VMA_KIND_SHM node in the task's VMA list).
 * A handle closed while its pages are mapped therefore does NOT destroy
 * the object: the mapping reference keeps the frames alive until
 * shm_unmap() (or exec/reap) drops it.
 *
 * MAPPING LIFETIME
 *   shm_map() records the mapping as a VMA node.  shm_unmap() clears the
 *   PTEs, drops the reference and frees the node.  process_release_mappings()
 *   does the same for every shm node and is called at exec and at reap
 *   BEFORE paging_destroy_dir(), because the directory teardown would
 *   otherwise pmm_free the shm frames through their still-present PTEs
 *   (double free).
 *
 * The VMA list is per task and only touched by that task, or after it
 * has stopped running (reap), so it needs no lock.  The body's mappings
 * counter is atomic because several tasks may map the same object.
 */

#define SHM_PAGE_SIZE 4096u

typedef struct shm_body
{
    uint32_t pages;
    phys_addr_t first_frame;
    size_t size;
    uint32_t mappings;
    /*
     * 1 for a normal shm_create() object (the frames came from the PMM and
     * are freed at destroy), 0 for an adopted run (the display object wraps
     * the framebuffer: those frames belong to the driver for the life of
     * the machine and must never be returned to the PMM).
     */
    uint8_t owns_frames;
    /*
     * 1 when the object came from dma_create(): only such a buffer exposes
     * its physical address (see dma_phys in kernel/shmem.h for why the
     * distinction is the security boundary).
     */
    uint8_t is_dma;
} shm_body_t;

static void shm_destroy(object_header_t *object);

static object_type_t shm_object_type = {
    .name = "shm",
    .parse = NULL, /* a shm object cannot contain a path */
    .destroy = shm_destroy,
};

/* Free the contiguous run exactly once, at ref_count == 0. */
static void shm_destroy(object_header_t *object)
{
    shm_body_t *shm = object_body(object);

    if (!shm || shm->first_frame == 0)
        return;

    /* Adopted frames (the framebuffer) are the driver's, not ours. */
    if (shm->owns_frames)
    {
        for (uint32_t i = 0; i < shm->pages; i++)
            pmm_free(shm->first_frame + (phys_addr_t)i * SHM_PAGE_SIZE);
    }

    shm->first_frame = 0;
    shm->pages = 0;
    shm->size = 0;
    shm->owns_frames = 0;
}

/* Resolve @fd to a shm object, requiring @access on the handle. */
static object_header_t *shm_from_fd(int fd, uint32_t access)
{
    object_header_t *object = fd_get_object(fd, access);

    if (!object || object->type != &shm_object_type)
        return NULL;

    return object;
}

int shm_create(size_t size)
{
    task_t *current = task_get_current();
    object_security_t security;
    object_header_t *object;
    shm_body_t *shm;
    phys_addr_t first_frame;
    int fd;
    size_t rounded;

    if (!current || size == 0)
        return -1;

    if (size > SHM_MAX_SIZE)
        return -1;

    /* Round up to a page; reject anything above the 1 MiB cap. */
    rounded = (size + (SHM_PAGE_SIZE - 1)) & ~(size_t)(SHM_PAGE_SIZE - 1);
    if (rounded == 0 || rounded > SHM_MAX_SIZE)
        return -1;

    security.owner_id = current->proc->uid;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&shm_object_type, sizeof(shm_body_t), &security);
    if (!object)
        return -1;

    shm = object_body(object);
    shm->pages = (uint32_t)(rounded / SHM_PAGE_SIZE);
    shm->size = rounded;
    shm->mappings = 0;
    shm->first_frame = 0;
    shm->owns_frames = 1;
    shm->is_dma = 0;

    if (!pmm_alloc_contiguous(shm->pages, &first_frame))
    {
        object_dereference(object);
        return -1;
    }

    shm->first_frame = first_frame;

    /* Zero through the direct map: user pages must never leak old data. */
    memset(phys_to_virt(first_frame), 0, rounded);

    fd = fd_install_object(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (fd < 0)
    {
        /* destroy callback frees the frames at ref_count == 0 */
        object_dereference(object);
        return -1;
    }

    return fd;
}

int dma_create(size_t size)
{
    task_t *current = task_get_current();
    object_security_t security;
    object_header_t *object;
    shm_body_t *shm;
    phys_addr_t first_frame;
    int fd;
    size_t rounded;

    /*
     * DMA is a hardware capability, not a data-sharing one: the buffer's
     * physical address is only safe to know for a process already trusted
     * with a device (see dma_phys in kernel/shmem.h).  Only root creates
     * them; afterwards the handle itself is the capability.
     */
    if (!current || !current->proc || current->proc->uid != 0)
        return -EACCES;

    if (size == 0 || size > SHM_MAX_SIZE)
        return -EINVAL;

    rounded = (size + (SHM_PAGE_SIZE - 1)) & ~(size_t)(SHM_PAGE_SIZE - 1);
    if (rounded == 0 || rounded > SHM_MAX_SIZE)
        return -EINVAL;

    /* Root-owned and root-only in the namespace, like the device objects. */
    security.owner_id = 0;
    security.mode = 0;

    object = object_create(&shm_object_type, sizeof(shm_body_t), &security);
    if (!object)
        return -ENOMEM;

    shm = object_body(object);
    shm->pages = (uint32_t)(rounded / SHM_PAGE_SIZE);
    shm->size = rounded;
    shm->mappings = 0;
    shm->first_frame = 0;
    shm->owns_frames = 1;
    shm->is_dma = 1;

    if (!pmm_alloc_contiguous(shm->pages, &first_frame))
    {
        object_dereference(object);
        return -ENOMEM;
    }

    shm->first_frame = first_frame;
    memset(phys_to_virt(first_frame), 0, rounded);

    fd = fd_install_object(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (fd < 0)
    {
        object_dereference(object);
        return fd;
    }

    return fd;
}

int dma_phys(int fd, phys_addr_t *out)
{
    object_header_t *object =
        shm_from_fd(fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    shm_body_t *shm;

    if (!object)
        return -EBADF;
    if (!out)
        return -EINVAL;

    shm = object_body(object);
    if (!shm || shm->first_frame == 0)
        return -EINVAL;

    /* A plain shm is a data-sharing object and never reveals its frames. */
    if (!shm->is_dma)
        return -EINVAL;

    *out = shm->first_frame;
    return 0;
}

int shm_map(int fd, uintptr_t vaddr, uint32_t flags)
{
    const int writable = (flags & SHM_MAP_WRITABLE) != 0;
    uint32_t access = OBJECT_ACCESS_READ;
    object_header_t *object;

    if (writable)
        access |= OBJECT_ACCESS_WRITE;

    object = shm_from_fd(fd, access);
    if (!object)
        return -1;

    return shm_map_object(object, vaddr, flags);
}

int shm_map_object(object_header_t *object, uintptr_t vaddr, uint32_t flags)
{
    process_t *self = current_proc();
    const int writable = (flags & SHM_MAP_WRITABLE) != 0;
    shm_body_t *shm;
    size_t len;

    if (!self || !object || object->type != &shm_object_type)
        return -1;

    if (vaddr & (SHM_PAGE_SIZE - 1))
        return -1;

    shm = object_body(object);
    if (!shm || shm->pages == 0 || shm->first_frame == 0)
        return -1;

    len = (size_t)shm->pages * SHM_PAGE_SIZE;

    /*
     * The whole range must be in user space and every page unmapped.
     * paging_user_range_free() also rejects a range crossing the arch
     * user limit (KERNEL_VIRT_BASE on i386, USER_TOP on riscv64).
     */
    if (!paging_user_range_free(vaddr, len))
        return -1;

    /* One VMA per shm mapping: no overlap with any existing mapping. */
    if (vma_find_overlap(self->vmas, vaddr, vaddr + len))
        return -1;

    for (uint32_t i = 0; i < shm->pages; i++)
    {
        const uintptr_t va = vaddr + (uintptr_t)i * SHM_PAGE_SIZE;
        const phys_addr_t pa = shm->first_frame + (phys_addr_t)i * SHM_PAGE_SIZE;

#if defined(__i386__)
        uint32_t pte_flags = PAGING_PAGE_PRESENT | PAGING_PAGE_USER |
                             (writable ? PAGING_PAGE_RW : 0);

        /* Framebuffer memory must not be cached differently from the
         * kernel's uncached MMIO mapping of the same range. */
        if (flags & SHM_MAP_UNCACHED)
            pte_flags |= PAGING_PAGE_PCD | PAGING_PAGE_PWT;

        map_page((uint32_t)va, (uint32_t)pa, pte_flags);
#else
        (void)flags; /* caching is not expressible in the current PTEs */
        map_user_page((uint64_t)va, (uint64_t)pa,
                      PAGING_PAGE_R | (writable ? PAGING_PAGE_W : 0));
#endif
    }

    object_reference(object);
    if (vma_add(&self->vmas, vaddr, vaddr + len,
                VMA_PROT_READ | (writable ? VMA_PROT_WRITE : 0),
                flags, VMA_KIND_SHM, object) < 0)
    {
        paging_user_unmap_range(paging_current_dir_phys(), vaddr, len);
        object_dereference(object);
        return -1;
    }

    __atomic_add_fetch(&shm->mappings, 1, __ATOMIC_RELAXED);
    return 0;
}

object_header_t *shm_adopt(phys_addr_t first_frame, size_t size)
{
    object_security_t security;
    object_header_t *object;
    shm_body_t *shm;
    size_t rounded;

    if (first_frame == 0 || size == 0)
        return NULL;
    if (first_frame & (SHM_PAGE_SIZE - 1))
        return NULL;

    rounded = (size + (SHM_PAGE_SIZE - 1)) & ~(size_t)(SHM_PAGE_SIZE - 1);
    if (rounded == 0)
        return NULL;

    /* Kernel-internal object: owned by the kernel identity. */
    security.owner_id = 0;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&shm_object_type, sizeof(shm_body_t), &security);
    if (!object)
        return NULL;

    shm = object_body(object);
    shm->pages = (uint32_t)(rounded / SHM_PAGE_SIZE);
    shm->size = rounded;
    shm->mappings = 0;
    shm->first_frame = first_frame;
    shm->owns_frames = 0; /* the framebuffer is never returned to the PMM */
    shm->is_dma = 0;      /* adopted data, not a DMA capability */

    return object;
}

int shm_unmap(uintptr_t vaddr)
{
    process_t *self = current_proc();
    vma_t *node;
    vma_t *removed = NULL;
    shm_body_t *shm;
    uintptr_t end;

    if (!self)
        return -1;

    node = vma_find(self->vmas, vaddr);
    if (!node || node->start != vaddr || node->kind != VMA_KIND_SHM ||
        !node->object)
        return -1; /* no such mapping (also a double unmap) */

    end = node->end;

    if (vma_remove_range(&self->vmas, vaddr, end, &removed) < 0)
        return -1;

    paging_user_unmap_range(paging_current_dir_phys(), vaddr, end - vaddr);

    shm = object_body(node->object);
    if (shm)
        __atomic_sub_fetch(&shm->mappings, 1, __ATOMIC_RELAXED);

    object_dereference(node->object);

    vma_destroy_all(removed);
    return 0;
}

void shm_mapping_release(object_header_t *object)
{
    if (!object)
        return;

    if (object->type == &shm_object_type)
    {
        shm_body_t *shm = object_body(object);

        if (shm)
            __atomic_sub_fetch(&shm->mappings, 1, __ATOMIC_RELAXED);
    }

    object_dereference(object);
}

void process_release_mappings(process_t *proc, phys_addr_t dir_phys)
{
    vma_t *node;

    if (!proc)
        return;

    node = proc->vmas;
    proc->vmas = NULL;

    while (node)
    {
        vma_t *next = node->next;

        if (node->object)
        {
            /*
             * Clear the PTEs first.  @dir_phys is the address space being
             * torn down and need not be active (reap runs in the parent).
             */
            paging_user_unmap_range(dir_phys, node->start,
                                    node->end - node->start);
            shm_mapping_release(node->object);
        }
        /*
         * Anonymous, heap and stack nodes keep their PTEs: the following
         * paging_destroy_dir() frees those frames through them.
         */

        kfree(node);
        node = next;
    }
}

