// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/ata.h>
#include <arch/io.h>
#include <arch/spinlock.h>
#include <kernel/block.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <stdbool.h>
#include <stdint.h>

#define ATA_PRIMARY_IO      0x1F0
#define ATA_PRIMARY_CTRL    0x3F6
#define ATA_SECONDARY_IO    0x170
#define ATA_SECONDARY_CTRL  0x376

#define ATA_REG_DATA        0
#define ATA_REG_SECCOUNT    2
#define ATA_REG_LBA0        3
#define ATA_REG_LBA1        4
#define ATA_REG_LBA2        5
#define ATA_REG_DRIVE       6
#define ATA_REG_STATUS      7
#define ATA_REG_COMMAND     7

#define ATA_SR_ERR          0x01
#define ATA_SR_DRQ          0x08
#define ATA_SR_DF           0x20
#define ATA_SR_BSY          0x80

#define ATA_CMD_READ_PIO       0x20
#define ATA_CMD_WRITE_PIO      0x30
#define ATA_CMD_READ_PIO_EXT   0x24
#define ATA_CMD_WRITE_PIO_EXT  0x34
#define ATA_CMD_CACHE_FLUSH    0xE7
#define ATA_CMD_IDENTIFY       0xEC

#define ATA_DRIVE_MASTER    0xA0
#define ATA_DRIVE_SLAVE     0xB0

#define ATA_POLL_LIMIT      100000
#define ATA_MAX_SECTORS     255

typedef struct ata_device
{
    block_device_t block;
    uint16_t io_base;
    uint16_t ctrl_base;
    uint8_t drive;
    bool lba48;
} ata_device_t;

static ata_device_t ata_devices[4];
static const char *const ata_names[4] = { "hda", "hdb", "hdc", "hdd" };
static spinlock_t ata_lock = SPINLOCK_INIT;

static void ata_delay_400ns(uint16_t ctrl_base)
{
    for (int i = 0; i < 4; i++)
        (void)inb(ctrl_base);
}

static int ata_wait_not_busy(uint16_t io_base)
{
    for (int i = 0; i < ATA_POLL_LIMIT; i++)
    {
        uint8_t status = inb(io_base + ATA_REG_STATUS);
        if (status == 0xFF)
            return -1;
        if (!(status & ATA_SR_BSY))
            return (int)status;
    }
    return -1;
}

static int ata_wait_drq(uint16_t io_base)
{
    for (int i = 0; i < ATA_POLL_LIMIT; i++)
    {
        uint8_t status = inb(io_base + ATA_REG_STATUS);
        if (status == 0xFF)
            return -1;
        if (status & (ATA_SR_ERR | ATA_SR_DF))
            return -1;
        if (!(status & ATA_SR_BSY) && (status & ATA_SR_DRQ))
            return 0;
    }
    return -1;
}

static int ata_identify(uint16_t io_base, uint16_t ctrl_base, uint8_t drive,
                        uint16_t out[256])
{
    if (inb(io_base + ATA_REG_STATUS) == 0xFF)
        return -1; /* floating bus: no legacy ATA controller */

    outb(io_base + ATA_REG_DRIVE, drive);
    ata_delay_400ns(ctrl_base);
    outb(io_base + ATA_REG_SECCOUNT, 0);
    outb(io_base + ATA_REG_LBA0, 0);
    outb(io_base + ATA_REG_LBA1, 0);
    outb(io_base + ATA_REG_LBA2, 0);
    outb(io_base + ATA_REG_COMMAND, ATA_CMD_IDENTIFY);
    ata_delay_400ns(ctrl_base);

    uint8_t status = inb(io_base + ATA_REG_STATUS);
    if (status == 0 || status == 0xFF)
        return -1;

    if (ata_wait_not_busy(io_base) < 0)
        return -1;
    if (inb(io_base + ATA_REG_LBA1) != 0 || inb(io_base + ATA_REG_LBA2) != 0)
        return -1; /* ATAPI / SATA bridge */
    if (ata_wait_drq(io_base) < 0)
        return -1;

    insw(io_base + ATA_REG_DATA, out, 256);
    return 0;
}

static int ata_issue(ata_device_t *dev, uint64_t lba, uint32_t count, bool write)
{
    const uint16_t io = dev->io_base;

    if (ata_wait_not_busy(io) < 0)
        return -1;

    if (dev->lba48)
    {
        outb(io + ATA_REG_DRIVE, (uint8_t)((dev->drive & 0x10) | 0x40));
        ata_delay_400ns(dev->ctrl_base);
        outb(io + ATA_REG_SECCOUNT, (uint8_t)(count >> 8));
        outb(io + ATA_REG_LBA0, (uint8_t)(lba >> 24));
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 32));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 40));
        outb(io + ATA_REG_SECCOUNT, (uint8_t)count);
        outb(io + ATA_REG_LBA0, (uint8_t)lba);
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 16));
        outb(io + ATA_REG_COMMAND, write ? ATA_CMD_WRITE_PIO_EXT : ATA_CMD_READ_PIO_EXT);
    }
    else
    {
        outb(io + ATA_REG_DRIVE,
             (uint8_t)(0xE0 | (dev->drive & 0x10) | ((lba >> 24) & 0x0F)));
        ata_delay_400ns(dev->ctrl_base);
        outb(io + ATA_REG_SECCOUNT, (uint8_t)count);
        outb(io + ATA_REG_LBA0, (uint8_t)lba);
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 16));
        outb(io + ATA_REG_COMMAND, write ? ATA_CMD_WRITE_PIO : ATA_CMD_READ_PIO);
    }

    ata_delay_400ns(dev->ctrl_base);
    return 0;
}

static int ata_read(block_device_t *block, uint64_t lba, uint32_t count, void *buf)
{
    ata_device_t *dev = block->driver_data;
    uint8_t *dst = buf;
    const uint32_t words = block->sector_size / 2;

    spin_lock(&ata_lock);
    while (count > 0)
    {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;
        if (ata_issue(dev, lba, chunk, false) < 0)
        {
            spin_unlock(&ata_lock);
            return -1;
        }
        for (uint32_t s = 0; s < chunk; s++)
        {
            if (ata_wait_drq(dev->io_base) < 0)
            {
                spin_unlock(&ata_lock);
                return -1;
            }
            insw(dev->io_base + ATA_REG_DATA, dst, words);
            dst += block->sector_size;
        }
        lba += chunk;
        count -= chunk;
    }
    spin_unlock(&ata_lock);
    return 0;
}

static int ata_write(block_device_t *block, uint64_t lba, uint32_t count,
                     const void *buf)
{
    ata_device_t *dev = block->driver_data;
    const uint8_t *src = buf;
    const uint32_t words = block->sector_size / 2;

    spin_lock(&ata_lock);
    while (count > 0)
    {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;
        if (ata_issue(dev, lba, chunk, true) < 0)
        {
            spin_unlock(&ata_lock);
            return -1;
        }
        for (uint32_t s = 0; s < chunk; s++)
        {
            if (ata_wait_drq(dev->io_base) < 0)
            {
                spin_unlock(&ata_lock);
                return -1;
            }
            outsw(dev->io_base + ATA_REG_DATA, src, words);
            src += block->sector_size;
        }
        int status = ata_wait_not_busy(dev->io_base);
        if (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF)))
        {
            spin_unlock(&ata_lock);
            return -1;
        }
        lba += chunk;
        count -= chunk;
    }

    if (ata_wait_not_busy(dev->io_base) < 0)
    {
        spin_unlock(&ata_lock);
        return -1;
    }
    outb(dev->io_base + ATA_REG_COMMAND, ATA_CMD_CACHE_FLUSH);
    int status = ata_wait_not_busy(dev->io_base);
    spin_unlock(&ata_lock);
    return (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF))) ? -1 : 0;
}

static int ata_probe(int slot, uint16_t io_base, uint16_t ctrl_base,
                     uint8_t drive)
{
    uint16_t id[256];
    if (ata_identify(io_base, ctrl_base, drive, id) < 0)
        return 0;
    if ((id[0] & 0x8000) || !(id[49] & (1 << 9)))
        return 0;

    uint64_t lba28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    uint64_t lba48 = 0;
    if (id[83] & (1 << 10))
    {
        lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    }

    bool use_lba48 = lba48 != 0;
    uint64_t sectors = use_lba48 ? lba48 : lba28;
    uint32_t sector_size = (id[106] & (1 << 12)) ? 4096u : 512u;

    ata_device_t *dev = &ata_devices[slot];
    dev->block.name = ata_names[slot];
    dev->block.sector_size = sector_size;
    dev->block.sector_count = sectors;
    dev->block.read = ata_read;
    dev->block.write = ata_write;
    dev->block.driver_data = dev;
    dev->block.next = NULL;
    dev->io_base = io_base;
    dev->ctrl_base = ctrl_base;
    dev->drive = drive;
    dev->lba48 = use_lba48;

    if (block_register(&dev->block) < 0)
        return 0;

    device_desc_t desc = {
        .name = dev->block.name,
        .kind = DEVICE_KIND_BLOCK,
        .io_base = io_base,
        .io_size = 8,
        .irq = (io_base == ATA_PRIMARY_IO) ? 14u : 15u,
    };
    (void)device_register(&desc);

    console_puts("[OK] ata: ");
    console_puts(dev->block.name);
    console_puts(" (");
    console_putdec((uint32_t)((sectors * sector_size) >> 20));
    console_puts(" MiB)\n");
    return 1;
}

void ata_init(void)
{
    int found = 0;
    found += ata_probe(0, ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, ATA_DRIVE_MASTER);
    found += ata_probe(1, ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, ATA_DRIVE_SLAVE);
    found += ata_probe(2, ATA_SECONDARY_IO, ATA_SECONDARY_CTRL, ATA_DRIVE_MASTER);
    found += ata_probe(3, ATA_SECONDARY_IO, ATA_SECONDARY_CTRL, ATA_DRIVE_SLAVE);
    if (found == 0)
        console_puts("[--] ata: no legacy IDE devices\n");
}
