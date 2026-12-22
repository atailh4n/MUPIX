// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/dev.h - the block-device backend interface of the block server.
 *
 * blksrv.c owns the IPC v2 server loop and the block.v2 protocol; a backend
 * owns one disk: it claims the device capability, reports geometry and
 * generation identity (dev_id, dev_gen, owner_gen), and performs
 * sector-aligned transfers into a buffer the server has mapped.
 *
 * @pa is the physical address of the data buffer when the server learned
 * one from dma_phys() (a DMA buffer), 0 otherwise.  ATA PIO ignores it;
 * virtio-blk uses zero-copy DMA when pa != 0 and bounces plain SHM buffers
 * through its own DMA buffer when pa == 0.
 */
#ifndef BLKSRV_DEV_H
#define BLKSRV_DEV_H

#include <block_ipc.h>
#include <device.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct blk_dev blk_dev_t;

struct blk_dev {
    int fd;
    const char *name;
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t owner_gen;
    uint32_t flags;        /* BLOCK_V2_FLAG_* */
    uint32_t sector_size;
    uint64_t sector_count;
    int (*read)(blk_dev_t *d, uint64_t lba, uint32_t count, uint8_t *buf,
                uintptr_t pa);
    int (*write)(blk_dev_t *d, uint64_t lba, uint32_t count,
                 const uint8_t *buf, uintptr_t pa);
    int (*flush)(blk_dev_t *d);
    void *priv;
};

/* Backend results: 0 or a negative errno. */
#define BLKSRV_OK        0
#define BLKSRV_ERR_IO    (-5)   /* EIO */
#define BLKSRV_ERR_NODEV (-19)  /* ENODEV */
#define BLKSRV_ERR_INVAL (-22)  /* EINVAL */
#define BLKSRV_ERR_ROFS  (-30)  /* EROFS */

/*
 * Map the shm/DMA object @fd into a free window of @window bytes.
 */
static inline void *blk_map_object_flags(int fd, size_t window, unsigned int flags)
{
    void *hint = mmap(0, window, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, window) < 0)
        return 0;
    if (shm_map(fd, hint, flags) < 0)
        return 0;
    return hint;
}

static inline void *blk_map_object(int fd, size_t window)
{
    return blk_map_object_flags(fd, window, SHM_WRITABLE);
}

#if defined(__i386__) || defined(__x86_64__)
int ata_open(blk_dev_t *dev, const mupix_device_info_t *info);
#else
int virtio_blk_open(blk_dev_t *dev, const mupix_device_info_t *info);
#endif

#endif /* BLKSRV_DEV_H */
