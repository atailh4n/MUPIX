/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/dev.h - the block-device backend interface of the block server.
 *
 * blksrv.c owns the server loop and the protocol; a backend owns one disk:
 * it opens the device capability, reports the geometry and performs
 * sector-aligned transfers into a buffer the server has already mapped.
 *
 * @pa is the physical address of the data buffer when the server learned
 * one from dma_phys() (a DMA buffer), 0 otherwise.  ATA PIO ignores it;
 * virtio-blk needs it for its descriptors and refuses a request without it.
 */
#ifndef BLKSRV_DEV_H
#define BLKSRV_DEV_H

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct blk_dev blk_dev_t;

struct blk_dev {
    int fd;
    const char *name;
    uint32_t sector_size;
    uint64_t sector_count;
    int (*read)(blk_dev_t *d, uint64_t lba, uint32_t count, uint8_t *buf,
                uintptr_t pa);
    int (*write)(blk_dev_t *d, uint64_t lba, uint32_t count,
                 const uint8_t *buf, uintptr_t pa);
    void *priv;
};

/* Backend results: 0 or a negative errno. */
#define BLKSRV_OK        0
#define BLKSRV_ERR_IO    (-5)   /* EIO */
#define BLKSRV_ERR_NODEV (-19)  /* ENODEV */
#define BLKSRV_ERR_INVAL (-22)  /* EINVAL */

/*
 * Map the shm/DMA object @fd into a free window of @window bytes.
 *
 * shm_map() needs the pages unmapped and outside every VMA, and there is no
 * size query for the object, so the caller reserves the largest possible
 * object (1 MiB, SHM_MAX_SIZE), releases it and maps the object at the
 * start.  Returns the mapping address or NULL.
 */
static inline void *blk_map_object(int fd, size_t window)
{
    void *hint = mmap(0, window, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, window) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

/*
 * The i386 backend drives ATA PIO through the device's port window; the
 * riscv64 backend drives virtio-blk through its MMIO window.  Each arch
 * builds only its own backend (see the Makefile), so the other symbol is
 * never referenced.
 */
#if defined(__i386__) || defined(__x86_64__)
int ata_open(blk_dev_t *dev, const char *name);
#else
int virtio_blk_open(blk_dev_t *dev, const char *name);
#endif

#endif /* BLKSRV_DEV_H */
