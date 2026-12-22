// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_BLOCK_H
#define MUPIX_BLOCK_H

#include <stdint.h>

/**
 * Generic block-device layer.
 *
 * A driver fills a block_device_t (usually embedded in its own per-device
 * state), points driver_data at that state and calls block_register().
 * The layer keeps a singly linked list of registered devices, validates
 * every I/O request against the device geometry and forwards it to the
 * driver.  It knows nothing about filesystems or on-disk formats.
 *
 * The caller supplies a buffer in its own address space. The driver
 * handles any mapping or IPC required to reach the device.
 */

typedef struct block_device block_device_t;

struct block_device {
    const char *name;          /* "hda", "hdb", ... */
    uint32_t sector_size;      /* from the device: 512 or 4096 */
    uint64_t sector_count;     /* 64-bit even if a driver is LBA28 today */
    int (*read)(block_device_t *dev, uint64_t lba, uint32_t count, void *buf);
    int (*write)(block_device_t *dev, uint64_t lba, uint32_t count,
                 const void *buf);
    void *driver_data;
    block_device_t *next;
};

/* Status codes: 0 on success, negative on error. */
#define BLOCK_OK             0
#define BLOCK_ERR_INVALID  (-1)   /* bad argument or missing operation */
#define BLOCK_ERR_RANGE    (-2)   /* request outside the device geometry */
#define BLOCK_ERR_DUPLICATE (-3)  /* a device with this name is registered */
#define BLOCK_ERR_IO       (-4)   /* the driver or the device failed */

/**
 * block_register - Add a device to the list
 * @dev: descriptor with name, sector_size, sector_count and read set
 *
 * Rejects NULL, a NULL name, a zero or non-power-of-two sector size, a
 * missing read operation and a duplicate name.  The descriptor must stay
 * alive as long as the device is registered; the layer copies nothing.
 *
 * Returns BLOCK_OK, BLOCK_ERR_INVALID or BLOCK_ERR_DUPLICATE.
 */
int block_register(block_device_t *dev);

/** block_find - Look up a device by exact name; NULL if absent. */
block_device_t *block_find(const char *name);

/** block_first - First registered device, for enumeration; NULL if none. */
block_device_t *block_first(void);

/**
 * block_read - Read @count sectors starting at @lba into @buf
 *
 * Validates the device, its read operation, @buf, the 64-bit range
 * (lba + count must not overflow or pass sector_count, checked with the
 * subtraction form) and that count * sector_size fits in a uint32_t.  A zero-length request inside the
 * device is a successful no-op.  Returns 0 on success, a negative value
 * on error (the driver's own negative code is passed through).
 */
int block_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buf);

/**
 * block_write - Write @count sectors starting at @lba from @buf
 *
 * Same validation as block_read(), but requires a write operation.
 */
int block_write(block_device_t *dev, uint64_t lba, uint32_t count,
                const void *buf);

#endif /* MUPIX_BLOCK_H */
