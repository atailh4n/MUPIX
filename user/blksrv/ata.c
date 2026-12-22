// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/ata.c - ATA PIO backend of the block server (i386).
 *
 * The ATA command block is an 8-port I/O window (0x1F0 or 0x170) exposed as
 * a device capability.  Every register access is an io_in/io_out syscall,
 * so a 512-byte sector costs 256 traps for the data port alone (plus the
 * status polls).  That is deliberately slow but correct: this is the
 * reference "move the driver out of ring 0" server, not a throughput
 * driver.  The kernel's own ATA driver stays in place for /disk.
 *
 * The control register (alternate status, the classic 400 ns delay) is not
 * part of the device window, so the delay is four reads of the status port
 * instead - the same read timing, at the cost of clearing a pending IRQ
 * (the device is polled anyway).
 */
#include "dev.h"

#include <device.h>
#include <stdint.h>

/* Register offsets from the command-block base. */
#define ATA_REG_DATA     0
#define ATA_REG_ERROR    1
#define ATA_REG_FEATURES 1
#define ATA_REG_SECCOUNT 2
#define ATA_REG_LBA0     3
#define ATA_REG_LBA1     4
#define ATA_REG_LBA2     5
#define ATA_REG_DRIVE    6
#define ATA_REG_STATUS   7
#define ATA_REG_COMMAND  7

/* Status bits. */
#define ATA_SR_ERR  0x01
#define ATA_SR_DRQ  0x08
#define ATA_SR_DF   0x20
#define ATA_SR_BSY  0x80

/* Commands. */
#define ATA_CMD_READ_PIO      0x20
#define ATA_CMD_WRITE_PIO     0x30
#define ATA_CMD_READ_PIO_EXT  0x24
#define ATA_CMD_WRITE_PIO_EXT 0x34
#define ATA_CMD_CACHE_FLUSH   0xE7
#define ATA_CMD_IDENTIFY     0xEC

/* Bounded polling: an absent or wedged drive is an error, never a hang. */
#define ATA_POLL_LIMIT  100000

/* One PIO command moves at most 255 sectors (8-bit count register). */
#define ATA_MAX_SECTORS 255

typedef struct ata_priv {
    uint32_t io_base;
    uint8_t drive;  /* 0xA0 master, 0xB0 slave */
    int lba48;
} ata_priv_t;

static int reg_in(blk_dev_t *dev, uint32_t reg, uint32_t width)
{
    return io_in(dev->fd, ((ata_priv_t *)dev->priv)->io_base + reg, width);
}

static int reg_out(blk_dev_t *dev, uint32_t reg, uint32_t value, uint32_t width)
{
    return io_out(dev->fd, ((ata_priv_t *)dev->priv)->io_base + reg, value,
                  width);
}

static void delay_400ns(blk_dev_t *dev)
{
    for (int i = 0; i < 4; i++)
        (void)reg_in(dev, ATA_REG_STATUS, 1);
}

/* Wait until BSY clears.  Returns the status, or -1 on timeout/floating bus. */
static int wait_not_busy(blk_dev_t *dev)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++) {
        const int status = reg_in(dev, ATA_REG_STATUS, 1);

        if (status < 0)
            return -1;
        if (status == 0xFF)
            return -1; /* floating bus: no controller */
        if (!(status & ATA_SR_BSY))
            return status;
    }
    return -1;
}

/* Wait until the drive is ready to transfer a sector. */
static int wait_drq(blk_dev_t *dev)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++) {
        const int status = reg_in(dev, ATA_REG_STATUS, 1);

        if (status < 0)
            return -1;
        if (status == 0xFF)
            return -1;
        if (status & (ATA_SR_ERR | ATA_SR_DF))
            return -1;
        if (!(status & ATA_SR_BSY) && (status & ATA_SR_DRQ))
            return 0;
    }
    return -1;
}

/* IDENTIFY DEVICE into id[256]; 0 only for a responding ATA disk. */
static int identify(blk_dev_t *dev, uint16_t *id)
{
    const uint8_t drive = ((ata_priv_t *)dev->priv)->drive;

    if (reg_out(dev, ATA_REG_DRIVE, drive, 1) < 0)
        return -1;
    delay_400ns(dev);

    (void)reg_out(dev, ATA_REG_SECCOUNT, 0, 1);
    (void)reg_out(dev, ATA_REG_LBA0, 0, 1);
    (void)reg_out(dev, ATA_REG_LBA1, 0, 1);
    (void)reg_out(dev, ATA_REG_LBA2, 0, 1);
    if (reg_out(dev, ATA_REG_COMMAND, ATA_CMD_IDENTIFY, 1) < 0)
        return -1;

    int status = reg_in(dev, ATA_REG_STATUS, 1);
    if (status <= 0 || status == 0xFF)
        return -1; /* no device on this drive select / floating bus */
    if (wait_not_busy(dev) < 0)
        return -1;

    /* ATAPI/SATA leave a signature in the LBA mid/high registers. */
    if (reg_in(dev, ATA_REG_LBA1, 1) != 0 ||
        reg_in(dev, ATA_REG_LBA2, 1) != 0)
        return -1;
    if (wait_drq(dev) < 0)
        return -1;

    for (int i = 0; i < 256; i++) {
        const int w = reg_in(dev, ATA_REG_DATA, 2);

        if (w < 0)
            return -1;
        id[i] = (uint16_t)w;
    }
    return 0;
}

/* Program LBA/count registers and issue a PIO read or write command. */
static int issue(blk_dev_t *dev, uint64_t lba, uint32_t count, int write)
{
    ata_priv_t *p = dev->priv;
    const uint8_t slave = (uint8_t)(p->drive & 0x10);

    if (wait_not_busy(dev) < 0)
        return -1;

    if (reg_out(dev, ATA_REG_DRIVE, p->drive, 1) < 0)
        return -1;
    delay_400ns(dev);

    if (p->lba48) {
        const uint8_t command = write ? ATA_CMD_WRITE_PIO_EXT : ATA_CMD_READ_PIO_EXT;

        (void)reg_out(dev, ATA_REG_SECCOUNT, (count >> 8) & 0xFF, 1);
        (void)reg_out(dev, ATA_REG_LBA0, (uint32_t)(lba >> 24), 1);
        (void)reg_out(dev, ATA_REG_LBA1, (uint32_t)(lba >> 32), 1);
        (void)reg_out(dev, ATA_REG_LBA2, (uint32_t)(lba >> 40), 1);

        (void)reg_out(dev, ATA_REG_SECCOUNT, count & 0xFF, 1);
        (void)reg_out(dev, ATA_REG_LBA0, (uint32_t)lba, 1);
        (void)reg_out(dev, ATA_REG_LBA1, (uint32_t)(lba >> 8), 1);
        (void)reg_out(dev, ATA_REG_LBA2, (uint32_t)(lba >> 16), 1);

        (void)reg_out(dev, ATA_REG_DRIVE, 0x40 | slave, 1);
        delay_400ns(dev);
        return reg_out(dev, ATA_REG_COMMAND, command, 1);
    }

    const uint8_t command = write ? ATA_CMD_WRITE_PIO : ATA_CMD_READ_PIO;

    (void)reg_out(dev, ATA_REG_SECCOUNT, count & 0xFF, 1);
    (void)reg_out(dev, ATA_REG_LBA0, (uint32_t)lba, 1);
    (void)reg_out(dev, ATA_REG_LBA1, (uint32_t)(lba >> 8), 1);
    (void)reg_out(dev, ATA_REG_LBA2, (uint32_t)(lba >> 16), 1);
    (void)reg_out(dev, ATA_REG_DRIVE,
                  0xE0 | slave | (uint32_t)((lba >> 24) & 0x0F), 1);

    delay_400ns(dev);
    return reg_out(dev, ATA_REG_COMMAND, command, 1);
}

/* One sector through the 16-bit data port, word by word (see the top). */
static int read_sector(blk_dev_t *dev, uint8_t *buf)
{
    const uint32_t words = dev->sector_size / 2;

    for (uint32_t w = 0; w < words; w++) {
        const int v = reg_in(dev, ATA_REG_DATA, 2);

        if (v < 0)
            return BLKSRV_ERR_IO;
        buf[2 * w] = (uint8_t)v;
        buf[2 * w + 1] = (uint8_t)(v >> 8);
    }
    return BLKSRV_OK;
}

static int write_sector(blk_dev_t *dev, const uint8_t *buf)
{
    const uint32_t words = dev->sector_size / 2;

    for (uint32_t w = 0; w < words; w++) {
        const uint16_t v = (uint16_t)(buf[2 * w] | (buf[2 * w + 1] << 8));

        if (reg_out(dev, ATA_REG_DATA, v, 2) < 0)
            return BLKSRV_ERR_IO;
    }
    return BLKSRV_OK;
}

static int ata_read(blk_dev_t *dev, uint64_t lba, uint32_t count, uint8_t *buf,
                    uintptr_t pa)
{
    (void)pa;

    while (count > 0) {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;

        if (issue(dev, lba, chunk, 0) < 0)
            return BLKSRV_ERR_IO;

        for (uint32_t s = 0; s < chunk; s++) {
            if (wait_drq(dev) < 0)
                return BLKSRV_ERR_IO;
            if (read_sector(dev, buf) < 0)
                return BLKSRV_ERR_IO;
            buf += dev->sector_size;
        }

        lba += chunk;
        count -= chunk;
    }
    return BLKSRV_OK;
}

static int ata_write(blk_dev_t *dev, uint64_t lba, uint32_t count,
                     const uint8_t *buf, uintptr_t pa)
{
    (void)pa;

    while (count > 0) {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;

        if (issue(dev, lba, chunk, 1) < 0)
            return BLKSRV_ERR_IO;

        for (uint32_t s = 0; s < chunk; s++) {
            if (wait_drq(dev) < 0)
                return BLKSRV_ERR_IO;
            if (write_sector(dev, buf) < 0)
                return BLKSRV_ERR_IO;
            buf += dev->sector_size;
        }

        /* Let the drive finish the chunk before reusing the registers. */
        const int status = wait_not_busy(dev);

        if (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF)))
            return BLKSRV_ERR_IO;

        lba += chunk;
        count -= chunk;
    }

    /* Flush the drive's write cache once the request is queued. */
    if (wait_not_busy(dev) < 0)
        return BLKSRV_ERR_IO;
    if (reg_out(dev, ATA_REG_COMMAND, ATA_CMD_CACHE_FLUSH, 1) < 0)
        return BLKSRV_ERR_IO;

    const int status = wait_not_busy(dev);

    return (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF))) ? BLKSRV_ERR_IO
                                                             : BLKSRV_OK;
}

int ata_open(blk_dev_t *dev, const mupix_device_info_t *info)
{
    static ata_priv_t priv;
    uint16_t id[256];
    uint64_t lba28, lba48 = 0;
    int fd;

    uint32_t owner_gen = 0;

    const uint8_t drive = (uint8_t)info->bus_addr;
    if (info->bus_type != DEVICE_BUS_ISA || info->class_code != 0x010100u ||
        info->io_size < 8 || (drive != 0xA0u && drive != 0xB0u))
        return BLKSRV_ERR_NODEV;

    fd = device_claim(info->dev_id, info->dev_gen,
                      DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &owner_gen);
    if (fd < 0)
        return BLKSRV_ERR_NODEV;

    priv.io_base = info->io_base;
    priv.drive = drive;
    priv.lba48 = 0;

    dev->fd = fd;
    dev->name = info->name;
    dev->dev_id = info->dev_id;
    dev->dev_gen = info->dev_gen;
    dev->owner_gen = owner_gen ? owner_gen : 1u;
    dev->flags = BLOCK_V2_FLAG_FLUSH;
    dev->priv = &priv;

    if (identify(dev, id) < 0) {
        close(fd);
        return BLKSRV_ERR_IO;
    }

    /* ATAPI, or no LBA addressing: not a disk this backend can drive. */
    if ((id[0] & 0x8000) || !(id[49] & (1 << 9))) {
        close(fd);
        return BLKSRV_ERR_NODEV;
    }

    lba28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    if (id[83] & (1 << 10))
        lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);

    priv.lba48 = lba48 != 0;
    dev->sector_count = priv.lba48 ? lba48 : lba28;
    dev->sector_size = (id[106] & (1 << 12)) ? 4096u : 512u;
    dev->read = ata_read;
    dev->write = ata_write;
    dev->flush = 0;
    return BLKSRV_OK;
}
