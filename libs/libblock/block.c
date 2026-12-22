// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libblock/block.h>

#include <stdbool.h>
#include <string.h>

/**
 * Generic block-device layer.
 *
 * Registration is a static list: drivers own their descriptors and the
 * layer never allocates.  I/O is validated here and handed to the driver.
 */

static block_device_t *block_devices = NULL;

int block_register(block_device_t *dev)
{
    block_device_t *tail;

    if (!dev || !dev->name || !dev->read)
        return BLOCK_ERR_INVALID;

    if (dev->sector_size == 0 ||
        (dev->sector_size & (dev->sector_size - 1)) != 0)
        return BLOCK_ERR_INVALID;

    for (block_device_t *it = block_devices; it; it = it->next)
    {
        if (strcmp(it->name, dev->name) == 0)
            return BLOCK_ERR_DUPLICATE;
    }

    /* Append so enumeration follows probe order. */
    dev->next = NULL;
    if (!block_devices)
    {
        block_devices = dev;
    }
    else
    {
        tail = block_devices;
        while (tail->next)
            tail = tail->next;
        tail->next = dev;
    }

    return BLOCK_OK;
}

block_device_t *block_find(const char *name)
{
    if (!name)
        return NULL;

    for (block_device_t *it = block_devices; it; it = it->next)
    {
        if (strcmp(it->name, name) == 0)
            return it;
    }

    return NULL;
}

block_device_t *block_first(void)
{
    return block_devices;
}

static int block_io(block_device_t *dev, uint64_t lba, uint32_t count,
                    void *buf, bool is_write)
{
    if (!dev || !buf)
        return BLOCK_ERR_INVALID;

    if (is_write ? !dev->write : !dev->read)
        return BLOCK_ERR_INVALID;

    /*
     * Subtraction form: lba + count is never computed, so it cannot
     * overflow.  lba == sector_count is only valid for a zero-length
     * request.
     */
    if (lba > dev->sector_count || (uint64_t)count > dev->sector_count - lba)
        return BLOCK_ERR_RANGE;

    /* The byte length must be addressable by a 32-bit pointer/buffer. */
    if ((uint64_t)count * dev->sector_size > 0xFFFFFFFFu)
        return BLOCK_ERR_RANGE;

    if (count == 0)
        return BLOCK_OK;

    return is_write ? dev->write(dev, lba, count, buf)
                    : dev->read(dev, lba, count, buf);
}

int block_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buf)
{
    return block_io(dev, lba, count, buf, false);
}

int block_write(block_device_t *dev, uint64_t lba, uint32_t count,
                const void *buf)
{
    return block_io(dev, lba, count, (void *)buf, true);
}
