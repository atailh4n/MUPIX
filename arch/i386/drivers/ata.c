// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/ata.h>

#include <arch/io.h>
#include <kernel/console.h>
#include <kernel/device.h>

#include <stdbool.h>
#include <stdint.h>

/*
 * Legacy ISA ATA discovery (i386).
 *
 * Probes the four legacy IDE slots (hda..hdd) with IDENTIFY DEVICE and
 * registers each detected ATA disk as an UNBOUND device capability in the
 * Device Manager (/devices/hda ...).  All block I/O and filesystem mounting
 * live in userspace (blksrv + fssrv).
 */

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

#define ATA_CMD_IDENTIFY    0xEC

#define ATA_DRIVE_MASTER    0xA0
#define ATA_DRIVE_SLAVE     0xB0

#define ATA_POLL_LIMIT      100000u

static const char *const ata_names[4] = { "hda", "hdb", "hdc", "hdd" };

static void ata_delay_400ns(uint16_t ctrl_base)
{
    for (int i = 0; i < 4; i++)
        (void)inb(ctrl_base);
}

static int ata_wait_not_busy(uint16_t io_base)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++)
    {
        const uint8_t status = inb(io_base + ATA_REG_STATUS);

        if (status == 0xFF)
            return -1;
        if (!(status & ATA_SR_BSY))
            return status;
    }
    return -1;
}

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

    const uint8_t status = inb(io_base + ATA_REG_STATUS);
    if (status == 0 || status == 0xFF)
        return -1;

    if (ata_wait_not_busy(io_base) < 0)
        return -1;
    if (inb(io_base + ATA_REG_LBA1) != 0 || inb(io_base + ATA_REG_LBA2) != 0)
        return -1;
    if (ata_wait_drq(io_base) < 0)
        return -1;

    insw(io_base + ATA_REG_DATA, id, 256);
    return 0;
}

static int ata_probe(int slot, uint16_t io_base, uint16_t ctrl_base,
                     uint8_t drive)
{
    uint16_t id[256];
    uint64_t lba28;
    uint64_t lba48 = 0;
    uint64_t sector_count;
    uint32_t sector_size = 512;

    if (ata_identify(io_base, ctrl_base, drive, id) < 0)
        return 0;

    /* Reject ATAPI and CHS-only devices. */
    if ((id[0] & 0x8000u) || !(id[49] & (1u << 9)))
        return 0;

    lba28 = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    if (id[83] & (1u << 10))
    {
        lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    }

    sector_count = (lba48 != 0) ? lba48 : lba28;
    if (id[106] & (1u << 12))
        sector_size = 4096;

    /*
     * Publish the command-block I/O ports (0x1F0..0x1F7 / 0x170..0x177) as
     * an UNBOUND device capability so userspace blksrv can claim it.
     */
    device_desc_t desc = {
        .name = ata_names[slot],
        .kind = DEVICE_KIND_BLOCK,
        .bus_type = DEVICE_BUS_ISA,
        .class_code = 0x010100u,
        .bus_addr = ((uint64_t)io_base << 8) | (uint64_t)drive,
        .io_base = io_base,
        .io_size = 8,
        .irq = (io_base == ATA_PRIMARY_IO) ? 14u : 15u,
    };

    if (device_register(&desc) < 0)
        return 0;

    const uint32_t mib = (uint32_t)((sector_count * (uint64_t)sector_size) >> 20);
    console_puts("[OK] ata: ");
    console_puts(ata_names[slot]);
    console_puts(" ");
    console_putdec(mib);
    console_puts(" MiB (");
    console_putdec((uint32_t)sector_count);
    console_puts(" sectors, ");
    console_putdec(sector_size);
    console_puts(" B)\n");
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
