#include <kernel/shmem.h>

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
 *   PTEs, drops the reference and frees the node.  task_release_mappings()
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

    for (uint32_t i = 0; i < shm->pages; i++)
        pmm_free(shm->first_frame + (phys_addr_t)i * SHM_PAGE_SIZE);

    shm->first_frame = 0;
    shm->pages = 0;
    shm->size = 0;
}

/* Resolve @fd to a shm object, requiring @access on the handle. */
static object_header_t *shm_from_fd(int fd, uint32_t access)
{
    object_handle_table_t *table;
    object_header_t *object;

    if (fd <= 0)
        return NULL;

    table = task_handle_table();
    if (!table)
        return NULL;

    object = object_from_handle(table, (handle_t)fd, access);
    if (!object || object->type != &shm_object_type)
        return NULL;

    return object;
}

int shm_create(size_t size)
{
    task_t *current = task_get_current();
    object_handle_table_t *table = task_handle_table();
    object_security_t security;
    object_header_t *object;
    shm_body_t *shm;
    phys_addr_t first_frame;
    handle_t handle;
    size_t rounded;

    if (!current || !table || size == 0)
        return -1;

    if (size > SHM_MAX_SIZE)
        return -1;

    /* Round up to a page; reject anything above the 1 MiB cap. */
    rounded = (size + (SHM_PAGE_SIZE - 1)) & ~(size_t)(SHM_PAGE_SIZE - 1);
    if (rounded == 0 || rounded > SHM_MAX_SIZE)
        return -1;

    security.owner_id = current->uid;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&shm_object_type, sizeof(shm_body_t), &security);
    if (!object)
        return -1;

    shm = object_body(object);
    shm->pages = (uint32_t)(rounded / SHM_PAGE_SIZE);
    shm->size = rounded;
    shm->mappings = 0;
    shm->first_frame = 0;

    if (!pmm_alloc_contiguous(shm->pages, &first_frame))
    {
        object_dereference(object);
        return -1;
    }

    shm->first_frame = first_frame;

    /* Zero through the direct map: user pages must never leak old data. */
    memset(phys_to_virt(first_frame), 0, rounded);

    if (object_insert_handle(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                             current->uid, table, &handle, NULL) != OBJ_OK)
    {
        /* destroy callback frees the frames at ref_count == 0 */
        object_dereference(object);
        return -1;
    }

    return (int)handle;
}

int shm_map(int fd, uintptr_t vaddr, uint32_t flags)
{
    sched_task_t *self = sched_get_current();
    const int writable = (flags & SHM_MAP_WRITABLE) != 0;
    uint32_t access = OBJECT_ACCESS_READ;
    object_header_t *object;
    shm_body_t *shm;
    size_t len;

    if (!self)
        return -1;

    if (vaddr & (SHM_PAGE_SIZE - 1))
        return -1;

    if (writable)
        access |= OBJECT_ACCESS_WRITE;

    object = shm_from_fd(fd, access);
    if (!object)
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
        map_page((uint32_t)va, (uint32_t)pa,
                 PAGING_PAGE_PRESENT | PAGING_PAGE_USER |
                     (writable ? PAGING_PAGE_RW : 0));
#else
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

int shm_unmap(uintptr_t vaddr)
{
    sched_task_t *self = sched_get_current();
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

void task_release_mappings(sched_task_t *task, phys_addr_t dir_phys)
{
    vma_t *node;

    if (!task)
        return;

    node = task->vmas;
    task->vmas = NULL;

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

