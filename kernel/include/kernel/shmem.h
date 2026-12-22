// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_SHMEM_H
#define KERNEL_SHMEM_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>

/**
 * Shared-memory objects and their per-process mappings (kernel/mm/shmem.c).
 *
 * A shm object owns one contiguous physical run of zeroed frames.  User
 * mappings are tracked per task so the frames stay alive while mapped:
 * every mapping holds one object reference, released only by shm_unmap()
 * or by process_release_mappings() at exec/reap.  The frames themselves are
 * freed by the object's destroy callback, i.e. when the last handle AND
 * the last mapping are gone.
 *
 * Mappings live in the task's single VMA list (kernel/include/kernel/vma.h)
 * as nodes of kind VMA_KIND_SHM carrying the object pointer.  There is no
 * separate mapping list any more.
 */

struct sched_task;
struct process;
struct object_header;

/* Largest object shm_create() accepts (1 MiB = 256 frames). */
#define SHM_MAX_SIZE (1024u * 1024u)

/* shm_map() flags: bit 0 makes the mapping writable. */
#define SHM_MAP_WRITABLE 1u
/*
 * Map the frames uncached.  Honoured on i386 (PCD|PWT); a no-op on
 * riscv64, which has no way to express it through the current PTE flags.
 * Used by the display object for framebuffer memory that the kernel also
 * maps as device memory.
 */
#define SHM_MAP_UNCACHED 2u

/**
 * shm_create - Allocate a shared-memory object and install a descriptor
 * @size: bytes, rounded up to a page; 0 or more than SHM_MAX_SIZE fails
 *
 * The descriptor grants READ|WRITE.  Returns the fd or -1.
 */
int shm_create(size_t size);

/**
 * dma_create - Allocate a DMA-capable buffer and install a descriptor
 * @size: bytes, rounded up to a page; 0 or more than SHM_MAX_SIZE fails
 *
 * A DMA buffer is a shm object flagged DMA: the same contiguous, zeroed
 * physical run, mapped with the same shm_map() machinery, but its
 * physical address may be queried (dma_phys) because the holder is
 * trusted with a device that DMAs.  Creating one needs CAP_DEVICE_CLAIM
 * (Auth-A A7-08); without it the caller gets -EPERM.  The object belongs
 * to the creating credential.  Once created, the handle is a capability:
 * a process that receives it over IPC can use it (the grant travels with
 * the handle).
 *
 * Returns the fd or a negative errno.
 */
int dma_create(size_t size);

/**
 * dma_create_for_device - Allocate a device-scoped DMA shm object (internal)
 *
 * Like dma_create(), but tags the shm object with (dev_id, dev_gen, owner_gen)
 * so destruction reports back to device_dma_on_buffer_release() for per-device
 * quota accounting and IOMMU-less quarantine safety.  Returns 0 with one
 * reference in *@out_obj (caller installs fd), or a negative errno.
 */
int dma_create_for_device(size_t size, uint32_t dev_id, uint32_t dev_gen,
                          uint32_t owner_gen, struct object_header **out_obj);

/**
 * dma_phys - Physical address of a DMA buffer's first frame (80)
 * @fd: DMA capability with READ|WRITE
 * @out: receives the page-aligned physical base
 *
 * The frames are contiguous, so frame N is *out + N * 4096.
 *
 * WHY THIS IS SAFE ONLY FOR A DMA CAPABILITY: a process that holds both
 * a DMA buffer and a device handle can already program that device to
 * read or write any physical address the bus can reach -- there is no
 * IOMMU in front of it -- so learning where its own buffer lives adds no
 * authority.  A plain shm handle is different: it exists to share data
 * with peers that have no device authority, and handing out a physical
 * address would turn an ordinary data-sharing capability into a
 * physical-memory oracle (e.g. to aim a DMA-capable device the process
 * does not own).  Hence the DMA flag is set only by dma_create, which is
 * root-only, and a plain shm is refused here.
 *
 * Returns 0 or a negative errno (-EBADF for a bad handle, -EINVAL for a
 * plain shm object).
 */
int dma_phys(int fd, phys_addr_t *out);

/**
 * shm_size - Query the mapped byte size of a shm or DMA object fd
 * Returns 0 on success, negative errno on error.
 */
int shm_size(int fd, size_t *out);

/**
 * shm_map - Map @fd's frames at @vaddr in the current address space
 * @flags: SHM_MAP_WRITABLE for a writable mapping
 *
 * @vaddr must be page aligned and every page must be unmapped.  Mapping
 * READ needs OBJECT_ACCESS_READ; a writable mapping needs WRITE too.
 * Takes one reference on the object, recorded in the task's VMA list.
 * Returns 0 or -1.
 */
int shm_map(int fd, uintptr_t vaddr, uint32_t flags);

/**
 * shm_adopt - Wrap an existing physical run in a shm object (internal)
 * @first_frame: page-aligned physical address of the first frame
 * @size:        bytes, rounded up to a page; no SHM_MAX_SIZE cap
 *
 * The returned object references frames it does not own: its destroy
 * callback never pmm_free()s them.  Used by the display object to expose
 * the framebuffer through the ordinary shm mapping machinery.
 * Returns a referenced object, or NULL on a bad argument or OOM.
 */
struct object_header *shm_adopt(phys_addr_t first_frame, size_t size);

/**
 * shm_map_object - Map @object's frames at @vaddr (the shm_map core)
 *
 * Same validation, page-table work and VMA bookkeeping as shm_map(), but
 * for an object the caller already resolved (e.g. the adopted framebuffer
 * behind a display capability).  @object must be a shm object.
 * Returns 0 or -1.
 */
int shm_map_object(struct object_header *object, uintptr_t vaddr,
                   uint32_t flags);

/**
 * shm_unmap - Remove this task's mapping at @vaddr
 *
 * Clears the PTEs, drops the mapping's object reference and frees the
 * node.  The frames are not freed here; the object's destroy callback
 * frees them once nothing references it.  Returns 0 or -1 if this task
 * has no mapping at @vaddr (a second unmap fails).
 */
int shm_unmap(uintptr_t vaddr);

struct object_header;

/**
 * shm_kernel_create - Allocate a shm object without installing a descriptor
 * @size: bytes, rounded up to a page; 0 or more than SHM_MAX_SIZE fails
 * @out:  receives a REFERENCED object (release with object_dereference)
 *
 * The object is owned by the kernel (uid 0, mode 0600).  Its frames can be
 * accessed through shm_kernel_addr() and it can be handed to a server with
 * ipc_kernel_call_cap().  Used by the userfs provider.
 *
 * Returns 0 or a negative errno.
 */
int shm_kernel_create(size_t size, struct object_header **out);

/**
 * shm_kernel_addr - Kernel virtual address of a shm object's frames
 *
 * The frames are contiguous, so the direct map gives a linear view.  Only
 * valid while the caller holds a reference to @object.  Returns NULL for a
 * non-shm object.
 */
void *shm_kernel_addr(struct object_header *object);

/**
 * shm_mapping_release - Drop one mapping reference on a shm object
 * @object: object referenced by a VMA_KIND_SHM node
 *
 * Decrements the object's mapping count (when it is a shm object) and
 * dereferences it.  Used by munmap and by process_release_mappings().
 */
void shm_mapping_release(struct object_header *object);

/**
 * process_release_mappings - Drop every mapping of @proc before its
 *                            address space @dir_phys is destroyed
 *
 * Must run BEFORE paging_destroy_dir(): otherwise the directory teardown
 * would pmm_free the shm frames through their still-present user PTEs and
 * corrupt the shared object.  Clears the shm PTEs in @dir_phys (which need
 * not be the active directory), dereferences each shm object and frees all
 * VMA nodes.  Anonymous/heap/stack PTEs are left in place so that
 * paging_destroy_dir() frees their frames.  Called from exec (old
 * directory) and from the reaper (zombie directory).
 */
void process_release_mappings(struct process *proc, phys_addr_t dir_phys);

#endif /* KERNEL_SHMEM_H */
