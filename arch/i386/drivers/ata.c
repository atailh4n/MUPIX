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

/**
 * ATA PIO driver.
 *
 * Polled programming-I/O only: the drive is selected, IDENTIFY DEVICE is
 * issued at probe time, and reads/writes program the LBA registers and
 * move data through the 16-bit data port with rep insw/outsw.  Every wait
 * is bounded, so an absent or wedged drive can never hang the boot.
 */

/* Channel I/O bases.  The control register is the alternate status port. */
#define ATA_PRIMARY_IO      0x1F0
#define ATA_PRIMARY_CTRL    0x3F6
#define ATA_SECONDARY_IO    0x170
#define ATA_SECONDARY_CTRL  0x376

/* Register offsets from the I/O base. */
#define ATA_REG_DATA        0
#define ATA_REG_ERROR       1
#define ATA_REG_FEATURES    1
#define ATA_REG_SECCOUNT    2
#define ATA_REG_LBA0        3
#define ATA_REG_LBA1        4
#define ATA_REG_LBA2        5
#define ATA_REG_DRIVE       6
#define ATA_REG_STATUS      7
#define ATA_REG_COMMAND     7

/* Status register bits. */
#define ATA_SR_ERR          0x01
#define ATA_SR_DRQ          0x08
#define ATA_SR_DF           0x20
#define ATA_SR_DRDY         0x40
#define ATA_SR_BSY          0x80

/* Commands. */
#define ATA_CMD_READ_PIO       0x20
#define ATA_CMD_WRITE_PIO      0x30
#define ATA_CMD_READ_PIO_EXT   0x24
#define ATA_CMD_WRITE_PIO_EXT  0x34
#define ATA_CMD_CACHE_FLUSH    0xE7
#define ATA_CMD_IDENTIFY       0xEC

/* Drive/head select values used for IDENTIFY. */
#define ATA_DRIVE_MASTER    0xA0
#define ATA_DRIVE_SLAVE     0xB0

/* Bounded polling: a stuck bus is reported as an error, never waited on. */
#define ATA_POLL_LIMIT      100000

/* One PIO command can move at most 255 sectors (8-bit count register). */
#define ATA_MAX_SECTORS     255

typedef struct ata_device
{
    block_device_t block;
    uint16_t io_base;
    uint16_t ctrl_base;
    uint8_t drive;      /* ATA_DRIVE_MASTER or ATA_DRIVE_SLAVE */
    bool lba48;
} ata_device_t;

static ata_device_t ata_devices[4];
static const char *const ata_names[4] = { "hda", "hdb", "hdc", "hdd" };

/*
 * The PIO register set (LBA/count/command/data ports and the drive select)
 * is one shared resource: two CPUs programming a transfer at the same time
 * would interleave commands and data.  Every transfer holds this lock for
 * its whole command; it is the innermost lock of the filesystem order
 * (file -> inode -> super -> ATA) and is never held while acquiring another.
 */
static spinlock_t ata_lock = SPINLOCK_INIT;

static void ata_delay_400ns(uint16_t ctrl_base)
{
    /* Four reads of the alternate status register ~= 400 ns. */
    for (int i = 0; i < 4; i++)
        (void)inb(ctrl_base);
}

/* Wait until BSY clears.  Returns the status, or -1 on timeout/floating bus. */
static int ata_wait_not_busy(uint16_t io_base)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++)
    {
        const uint8_t status = inb(io_base + ATA_REG_STATUS);

        if (status == 0xFF)
            return -1;              /* floating bus: no controller */
        if (!(status & ATA_SR_BSY))
            return status;
    }

    return -1;
}

/* Wait until the drive is ready to transfer a sector. */
static int ata_wait_drq(uint16_t io_base)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++)
    {
        const uint8_t status = inb(io_base + ATA_REG_STATUS);

        if (status == 0xFF)
            return -1;
        if (status & (ATA_SR_ERR | ATA_SR_DF))
            return -1;
        if (!(status & ATA_SR_BSY) && (status & ATA_SR_DRQ))
            return 0;
    }

    return -1;
}

/* IDENTIFY DEVICE into id[256].  Returns 0 only for a responding ATA disk. */
static int ata_identify(uint16_t io_base, uint16_t ctrl_base, uint8_t drive,
                        uint16_t *id)
{
    outb(io_base + ATA_REG_DRIVE, drive);
    ata_delay_400ns(ctrl_base);

    outb(io_base + ATA_REG_SECCOUNT, 0);
    outb(io_base + ATA_REG_LBA0, 0);
    outb(io_base + ATA_REG_LBA1, 0);
    outb(io_base + ATA_REG_LBA2, 0);
    outb(io_base + ATA_REG_COMMAND, ATA_CMD_IDENTIFY);

    uint8_t status = inb(io_base + ATA_REG_STATUS);
    if (status == 0)
        return -1;                  /* no device on this drive select */
    if (status == 0xFF)
        return -1;                  /* floating bus */

    if (ata_wait_not_busy(io_base) < 0)
        return -1;

    /*
     * After IDENTIFY an ATAPI/SATA device leaves a signature in the LBA
     * mid/high registers (e.g. 0x14/0xEB for PATAPI); a plain ATA disk
     * leaves them zero.
     */
    if (inb(io_base + ATA_REG_LBA1) != 0 || inb(io_base + ATA_REG_LBA2) != 0)
        return -1;

    if (ata_wait_drq(io_base) < 0)
        return -1;

    insw(io_base + ATA_REG_DATA, id, 256);
    return 0;
}

static void ata_put_u64(uint64_t value)
{
    char buf[21];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }

    while (value && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + value % 10);
        value /= 10;
    }

    while (i > 0)
        console_putc(buf[--i]);
}

static void ata_print_device(const ata_device_t *dev)
{
    const uint64_t bytes = dev->block.sector_count * dev->block.sector_size;

    console_puts("[OK] ata: ");
    console_puts(dev->block.name);
    console_puts(" ");
    ata_put_u64(bytes / (1024 * 1024));
    console_puts(" MiB (");
    ata_put_u64(dev->block.sector_count);
    console_puts(" sectors, ");
    ata_put_u64(dev->block.sector_size);
    console_puts(" B)\n");
}

/* Program LBA/count registers and issue a PIO read or write command. */
static int ata_issue(ata_device_t *dev, uint64_t lba, uint32_t count,
                     bool write)
{
    const uint16_t io = dev->io_base;
    const uint8_t slave = (uint8_t)(dev->drive & 0x10);
    uint8_t command;

    if (ata_wait_not_busy(io) < 0)
        return -1;

    outb(io + ATA_REG_DRIVE, dev->drive);
    ata_delay_400ns(dev->ctrl_base);

    if (dev->lba48)
    {
        command = write ? ATA_CMD_WRITE_PIO_EXT : ATA_CMD_READ_PIO_EXT;

        /* High half of the LBA and count first, then the low half. */
        outb(io + ATA_REG_SECCOUNT, (uint8_t)(count >> 8));
        outb(io + ATA_REG_LBA0, (uint8_t)(lba >> 24));
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 32));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 40));

        outb(io + ATA_REG_SECCOUNT, (uint8_t)count);
        outb(io + ATA_REG_LBA0, (uint8_t)lba);
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 16));

        outb(io + ATA_REG_DRIVE, (uint8_t)(0x40 | slave));
    }
    else
    {
        command = write ? ATA_CMD_WRITE_PIO : ATA_CMD_READ_PIO;

        outb(io + ATA_REG_SECCOUNT, (uint8_t)count);
        outb(io + ATA_REG_LBA0, (uint8_t)lba);
        outb(io + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        outb(io + ATA_REG_LBA2, (uint8_t)(lba >> 16));
        outb(io + ATA_REG_DRIVE,
             (uint8_t)(0xE0 | slave | ((lba >> 24) & 0x0F)));
    }

    ata_delay_400ns(dev->ctrl_base);
    outb(io + ATA_REG_COMMAND, command);
    return 0;
}

static int ata_read_locked(block_device_t *block, uint64_t lba, uint32_t count,
                           void *buf)
{
    ata_device_t *dev = block->driver_data;
    uint8_t *dst = buf;
    const uint32_t words = block->sector_size / 2;

    while (count > 0)
    {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;

        if (ata_issue(dev, lba, chunk, false) < 0)
            return -1;

        for (uint32_t sector = 0; sector < chunk; sector++)
        {
            if (ata_wait_drq(dev->io_base) < 0)
                return -1;
            insw(dev->io_base + ATA_REG_DATA, dst, words);
            dst += block->sector_size;
        }

        lba += chunk;
        count -= chunk;
    }

    return 0;
}

static int ata_write_locked(block_device_t *block, uint64_t lba, uint32_t count,
                            const void *buf)
{
    ata_device_t *dev = block->driver_data;
    const uint8_t *src = buf;
    const uint32_t words = block->sector_size / 2;

    while (count > 0)
    {
        const uint32_t chunk = count > ATA_MAX_SECTORS ? ATA_MAX_SECTORS : count;

        if (ata_issue(dev, lba, chunk, true) < 0)
            return -1;

        for (uint32_t sector = 0; sector < chunk; sector++)
        {
            if (ata_wait_drq(dev->io_base) < 0)
                return -1;
            outsw(dev->io_base + ATA_REG_DATA, src, words);
            src += block->sector_size;
        }

        /* Let the drive finish the chunk before reusing the registers. */
        int status = ata_wait_not_busy(dev->io_base);
        if (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF)))
            return -1;

        lba += chunk;
        count -= chunk;
    }

    /* Flush the drive's write cache once the whole request is queued. */
    if (ata_wait_not_busy(dev->io_base) < 0)
        return -1;
    outb(dev->io_base + ATA_REG_COMMAND, ATA_CMD_CACHE_FLUSH);

    const int status = ata_wait_not_busy(dev->io_base);
    return (status < 0 || (status & (ATA_SR_ERR | ATA_SR_DF))) ? -1 : 0;
}

/* Serialize whole PIO transfers: one command owns the register set. */
static int ata_read(block_device_t *block, uint64_t lba, uint32_t count,
                    void *buf)
{
    uint32_t irq;
    int rc;

    spin_lock_irqsave(&ata_lock, &irq);
    rc = ata_read_locked(block, lba, count, buf);
    spin_unlock_irqrestore(&ata_lock, irq);
    return rc;
}

static int ata_write(block_device_t *block, uint64_t lba, uint32_t count,
                     const void *buf)
{
    uint32_t irq;
    int rc;

    spin_lock_irqsave(&ata_lock, &irq);
    rc = ata_write_locked(block, lba, count, buf);
    spin_unlock_irqrestore(&ata_lock, irq);
    return rc;
}

/* Probe one drive select; register it on success.  Returns 1 if found. */
static int ata_probe(int slot, uint16_t io_base, uint16_t ctrl_base,
                     uint8_t drive)
{
    uint16_t id[256];
    uint64_t lba28;
    uint64_t lba48 = 0;
    uint64_t sector_count;
    uint32_t sector_size = 512;
    bool use_lba48;
    ata_device_t *dev;

    if (ata_identify(io_base, ctrl_base, drive, id) < 0)
        return 0;

    /* Word 0 bit 15: ATAPI, not a plain ATA disk. */
    if (id[0] & 0x8000)
        return 0;

    /* Word 49 bit 9: LBA addressing supported (we do not do CHS). */
    if (!(id[49] & (1 << 9)))
        return 0;

    lba28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);

    if (id[83] & (1 << 10))
    {
        lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    }

    use_lba48 = (lba48 != 0);
    sector_count = use_lba48 ? lba48 : lba28;

    /*
     * Word 106 bit 12: logical sector longer than 256 words => 4Kn.
     * Bit 13 (512e) means a 4096-byte physical sector with a 512-byte
     * logical sector, so the logical size stays 512.
     */
    if (id[106] & (1 << 12))
        sector_size = 4096;

    dev = &ata_devices[slot];
    dev->block.name = ata_names[slot];
    dev->block.sector_size = sector_size;
    dev->block.sector_count = sector_count;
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

    /*
     * Publish the drive's command-block window as a device capability
     * (/devices/hda ...).  The 8 ports 0x1F0..0x1F7 (or 0x170..0x177)
     * cover data, error/features, the LBA/count registers, drive select,
     * status and command.  The control register (alternate status) is a
     * separate 1-port window and is not exposed.  ATA is polled, so the
     * IRQ is informational only.
     */
    {
        device_desc_t desc = {
            .name = dev->block.name,
            .kind = DEVICE_KIND_BLOCK,
            .io_base = io_base,
            .io_size = 8,
            .irq = (io_base == ATA_PRIMARY_IO) ? 14u : 15u,
        };

        (void)device_register(&desc);
    }

    ata_print_device(dev);
    return 1;
}

void ata_init(void)
{
    int found = 0;

    found += ata_probe(0, ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, ATA_DRIVE_MASTER);
    found += ata_probe(1, ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, ATA_DRIVE_SLAVE);
    found += ata_probe(2, ATA_SECONDARY_IO, ATA_SECONDARY_CTRL,
                       ATA_DRIVE_MASTER);
    found += ata_probe(3, ATA_SECONDARY_IO, ATA_SECONDARY_CTRL,
                       ATA_DRIVE_SLAVE);

    if (found == 0)
        console_puts("[--] ata: no devices\n");
}
