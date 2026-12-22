// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libblock/partition.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * Partition-table scanner (MBR, extended MBR and GPT).
 *
 * Everything on disk is read as bytes and assembled with explicit
 * little-endian helpers; no packed struct is cast.  One stack sector
 * buffer is used for every read, and the GPT entries array is streamed a
 * sector at a time so its size never reaches the stack.
 */

/* Largest sector size a driver can hand us here (matches the FAT32 cap). */
#define PART_MAX_SECTOR 4096u

/* CHS is ignored, but an entry needs a plausible status byte. */
#define MBR_STATUS_EMPTY 0x00u
#define MBR_STATUS_BOOT  0x80u

/* Bounds for the extended-partition chain. */
#define EBR_MAX_LOGICAL 8u
#define EBR_MAX_HOPS    16u

/* Sanity cap for the GPT entries array (bytes) before it is streamed. */
#define GPT_MAX_ENTRIES_BYTES (4u * 1024u * 1024u)

/* GPT header field offsets. */
#define GPT_SIGNATURE     "EFI PART"
#define GPT_SIGNATURE_LEN 8u
#define GPT_REVISION      8u
#define GPT_HEADER_SIZE   12u
#define GPT_HEADER_CRC    16u
#define GPT_CURRENT_LBA   24u
#define GPT_DISK_GUID     56u
#define GPT_ENTRIES_LBA   72u
#define GPT_ENTRY_COUNT   80u
#define GPT_ENTRY_SIZE    84u
#define GPT_ENTRIES_CRC   88u
#define GPT_HEADER_MIN    92u

/* GPT entry field offsets (the first 128 bytes of an entry are enough). */
#define GPT_ENTRY_TYPE    0u
#define GPT_ENTRY_UNIQUE  16u
#define GPT_ENTRY_FIRST   32u
#define GPT_ENTRY_LAST    40u
#define GPT_ENTRY_NAME    56u
#define GPT_ENTRY_NAME_LEN 72u

/* MBR disk signature offset (the four bytes before the partition table). */
#define MBR_DISK_SIGNATURE 0x1B8u

/* On-disk GUID byte order (mixed endian, as stored in the entry). */
static const uint8_t gpt_esp_guid[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
};
static const uint8_t gpt_basic_guid[16] = {
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7,
};

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* ------------------------------------------------------------------ */
/* CRC32 (IEEE 802.3, the GPT polynomial)                              */
/* ------------------------------------------------------------------ */

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static uint32_t crc32(const uint8_t *data, size_t len)
{
    return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/* A sector size the scanner can work with: 512..4096, power of two. */
static bool geometry_ok(const block_device_t *dev)
{
    const uint32_t size = dev->sector_size;

    return size >= 512 && size <= PART_MAX_SECTOR &&
           (size & (size - 1)) == 0;
}

/* Does [@lba, @count) fit inside @dev?  Subtraction form: no overflow. */
static bool range_ok(const block_device_t *dev, uint64_t lba, uint64_t count)
{
    return count > 0 && lba < dev->sector_count &&
           count <= dev->sector_count - lba;
}

/* Does this sector carry a FAT BPB (cheap pre-filter, not a mount)? */
static bool bpb_looks_valid(const uint8_t *sector, uint32_t sector_size)
{
    uint32_t bytes_per_sector;
    uint8_t sectors_per_cluster;

    if (sector_size < 512)
        return false;
    if (sector[0] != 0xEB && sector[0] != 0xE9)
        return false;

    bytes_per_sector = le16(sector + 11);
    if (bytes_per_sector != 512 && bytes_per_sector != 1024 &&
        bytes_per_sector != 2048 && bytes_per_sector != 4096)
        return false;

    sectors_per_cluster = sector[13];
    if (sectors_per_cluster == 0 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0)
        return false;

    return true;
}

/*
 * Read @len bytes at byte offset @off of the area starting at @base_lba.
 * @off is 32-bit on purpose: the only caller is the GPT entries walker,
 * whose array is capped at GPT_MAX_ENTRIES_BYTES, and a 64-bit division
 * would pull in __udivdi3 on i386.
 */
static int read_bytes(block_device_t *dev, uint8_t *sector, uint64_t base_lba,
                      uint32_t off, void *buf, size_t len)
{
    uint8_t *out = buf;

    while (len > 0)
    {
        const uint64_t lba = base_lba + off / dev->sector_size;
        const uint32_t within = off % dev->sector_size;
        size_t chunk = dev->sector_size - within;

        if (chunk > len)
            chunk = len;
        if (block_read(dev, lba, 1, sector) < 0)
            return PARTITION_ERR_IO;
        memcpy(out, sector + within, chunk);
        out += chunk;
        off += (uint32_t)chunk;
        len -= chunk;
    }

    return PARTITION_OK;
}

static bool guid_is(const uint8_t *entry, const uint8_t *guid)
{
    return memcmp(entry + GPT_ENTRY_TYPE, guid, 16) == 0;
}

static bool guid_is_zero(const uint8_t *entry)
{
    for (int i = 0; i < 16; i++)
        if (entry[GPT_ENTRY_TYPE + (uint32_t)i] != 0)
            return false;
    return true;
}

/* GPT names are UTF-16LE; keep printable ASCII and replace the rest. */
static void gpt_name(const uint8_t *entry, char *label)
{
    size_t i;

    for (i = 0; i + 1 < PARTITION_LABEL_MAX; i++)
    {
        const uint16_t unit = le16(entry + GPT_ENTRY_NAME + i * 2);

        if (unit == 0)
            break;
        label[i] = (unit >= 0x20 && unit < 0x7F) ? (char)unit : '?';
    }
    label[i] = '\0';
}

/* Append one partition if the table entry is inside the device. */
static void add_partition(block_device_t *dev, partition_t *out, size_t max,
                          size_t *count, uint64_t start, uint64_t sectors,
                          uint8_t type, bool is_gpt, const char *label,
                          uint8_t part_index, uint32_t disk_signature,
                          const uint8_t part_guid[16],
                          const uint8_t disk_guid[16])
{
    partition_t *part;

    if (*count >= max)
        return;
    /* LBA 0 holds the table itself: never a real partition. */
    if (start == 0)
        return;
    if (!range_ok(dev, start, sectors))
        return;

    part = &out[*count];
    memset(part, 0, sizeof(*part));
    part->start_lba = start;
    part->sector_count = sectors;
    part->type = type;
    part->is_gpt = is_gpt ? 1 : 0;
    part->part_index = part_index;
    part->disk_signature = disk_signature;
    if (part_guid)
        memcpy(part->part_guid, part_guid, 16);
    if (disk_guid)
        memcpy(part->disk_guid, disk_guid, 16);
    if (label)
    {
        size_t i = 0;

        while (label[i] && i + 1 < PARTITION_LABEL_MAX)
        {
            part->label[i] = label[i];
            i++;
        }
        part->label[i] = '\0';
    }
    (*count)++;
}

/* ------------------------------------------------------------------ */
/* Extended MBR chain                                                 */
/* ------------------------------------------------------------------ */

static int scan_extended(block_device_t *dev, uint8_t *sector,
                         uint64_t extended_start, partition_t *out,
                         size_t max, size_t *count)
{
    uint64_t visited[EBR_MAX_HOPS];
    size_t visited_count = 0;
    uint64_t ebr = extended_start;
    uint32_t logicals = 0;

    for (uint32_t hop = 0; hop < EBR_MAX_HOPS && ebr != 0;
         hop++)
    {
        const uint8_t *entry0;
        const uint8_t *entry1;
        uint64_t next;
        bool seen = false;

        if (!range_ok(dev, ebr, 1))
            break;

        /* Loop protection: never visit the same EBR twice. */
        for (size_t i = 0; i < visited_count; i++)
            if (visited[i] == ebr)
                seen = true;
        if (seen)
            break;
        visited[visited_count++] = ebr;

        if (block_read(dev, ebr, 1, sector) < 0)
            return PARTITION_ERR_IO;
        if (sector[510] != 0x55 || sector[511] != 0xAA)
            break;

        entry0 = sector + 446;
        entry1 = sector + 462;

        if (entry0[4] != 0 && le32(entry0 + 12) != 0)
        {
            /* The first EBR entry is relative to the EBR itself. */
            const uint64_t start = ebr + le32(entry0 + 8);
            const uint64_t sectors = le32(entry0 + 12);

            if (start >= ebr) /* 64-bit addition did not wrap */
            {
                /* Logical partitions have no stable PARTUUID. */
                add_partition(dev, out, max, count, start, sectors,
                              entry0[4], false, NULL, 0, 0, NULL, NULL);
                logicals++;
            }
        }

        /* The second entry links to the next EBR, relative to the base. */
        next = 0;
        if (entry1[4] != 0 && le32(entry1 + 12) != 0)
        {
            const uint64_t rel = le32(entry1 + 8);

            if (extended_start <= ~(uint64_t)0 - rel)
                next = extended_start + rel;
        }
        ebr = next;

        if (logicals >= EBR_MAX_LOGICAL)
            break;
    }

    return PARTITION_OK;
}

/* ------------------------------------------------------------------ */
/* MBR                                                                */
/* ------------------------------------------------------------------ */

static int scan_mbr(block_device_t *dev, const uint8_t mbr_entries[64],
                    uint32_t disk_signature, uint8_t *scratch,
                    partition_t *out, size_t max, size_t *count)
{
    bool has_extended = false;
    bool has_protective = false;
    uint64_t extended_start = 0;

    for (int i = 0; i < 4; i++)
    {
        const uint8_t *entry = mbr_entries + i * 16;
        const uint8_t status = entry[0];
        const uint8_t type = entry[4];
        const uint64_t start = le32(entry + 8);
        const uint64_t sectors = le32(entry + 12);

        /* An empty entry is all zeros; anything else needs a sane status. */
        if (type == PARTITION_TYPE_EMPTY || sectors == 0)
            continue;
        if (status != MBR_STATUS_EMPTY && status != MBR_STATUS_BOOT)
            continue;

        if (type == PARTITION_TYPE_EXTENDED ||
            type == PARTITION_TYPE_EXTENDED_LBA)
        {
            if (!has_extended && range_ok(dev, start, sectors))
            {
                has_extended = true;
                extended_start = start;
            }
            continue;
        }

        /* A protective MBR entry is not a partition of its own. */
        if (type == PARTITION_TYPE_GPT_PROTECTIVE)
        {
            has_protective = true;
            continue;
        }

        add_partition(dev, out, max, count, start, sectors, type, false,
                      NULL, (uint8_t)(i + 1), disk_signature, NULL, NULL);
    }

    if (has_extended)
        return scan_extended(dev, scratch, extended_start, out, max, count);

    /* Protective MBR without a valid GPT signature at LBA 1 is corrupt. */
    if (has_protective && *count == 0)
        return PARTITION_ERR_CORRUPT;

    return PARTITION_OK;
}

/* ------------------------------------------------------------------ */
/* GPT                                                                */
/* ------------------------------------------------------------------ */

static int scan_gpt(block_device_t *dev, uint8_t *sector, partition_t *out,
                    size_t max, size_t *count)
{
    uint32_t header_size;
    uint32_t entry_count;
    uint32_t entry_size;
    uint64_t entries_lba;
    uint64_t entries_bytes;
    uint32_t stored_crc;
    uint32_t expected_entries_crc;
    uint32_t crc;
    uint8_t disk_guid[16];

    if (dev->sector_count < 2)
        return PARTITION_ERR_CORRUPT;

    /* Caller already read LBA 1 into @sector and verified GPT_SIGNATURE. */
    if (memcmp(sector, GPT_SIGNATURE, GPT_SIGNATURE_LEN) != 0)
        return PARTITION_ERR_CORRUPT;

    header_size = le32(sector + GPT_HEADER_SIZE);
    if (header_size < GPT_HEADER_MIN || header_size > dev->sector_size ||
        header_size > PART_MAX_SECTOR)
        return PARTITION_ERR_CORRUPT;

    /* Keep the disk GUID before the CRC field is zeroed below. */
    memcpy(disk_guid, sector + GPT_DISK_GUID, sizeof(disk_guid));

    /* Verify the header CRC in-place with the CRC field itself zeroed. */
    stored_crc = le32(sector + GPT_HEADER_CRC);
    sector[GPT_HEADER_CRC + 0] = 0;
    sector[GPT_HEADER_CRC + 1] = 0;
    sector[GPT_HEADER_CRC + 2] = 0;
    sector[GPT_HEADER_CRC + 3] = 0;
    if (crc32(sector, header_size) != stored_crc)
        return PARTITION_ERR_CORRUPT;

    /* The primary header must describe itself at LBA 1. */
    if (le64(sector + GPT_CURRENT_LBA) != 1)
        return PARTITION_ERR_CORRUPT;

    entries_lba = le64(sector + GPT_ENTRIES_LBA);
    entry_count = le32(sector + GPT_ENTRY_COUNT);
    entry_size = le32(sector + GPT_ENTRY_SIZE);
    expected_entries_crc = le32(sector + GPT_ENTRIES_CRC);

    if (entry_count == 0 || entry_size < 128 || entry_size > PART_MAX_SECTOR ||
        (entry_size & 7u) != 0)
        return PARTITION_ERR_CORRUPT;

    entries_bytes = (uint64_t)entry_count * entry_size;
    if (entries_bytes > GPT_MAX_ENTRIES_BYTES)
        return PARTITION_ERR_CORRUPT;

    /* Every entry sector must be inside the device. */
    {
        /*
         * entries_bytes is capped at 4 MiB, so the 32-bit form is exact
         * and i386 needs no 64-bit division helper.
         */
        const uint32_t bytes32 = (uint32_t)entries_bytes;
        const uint32_t entries_sectors =
            (bytes32 + dev->sector_size - 1) / dev->sector_size;

        if (!range_ok(dev, entries_lba, entries_sectors))
            return PARTITION_ERR_CORRUPT;
    }

    /* Verify the entries array CRC by streaming it sector by sector. */
    crc = 0xFFFFFFFFu;
    {
        uint64_t remaining = entries_bytes;
        uint64_t lba = entries_lba;

        while (remaining > 0)
        {
            size_t chunk = dev->sector_size;

            if (chunk > remaining)
                chunk = (size_t)remaining;
            if (block_read(dev, lba, 1, sector) < 0)
                return PARTITION_ERR_IO;
            crc = crc32_update(crc, sector, chunk);
            remaining -= chunk;
            lba++;
        }
    }
    crc ^= 0xFFFFFFFFu;
    if (crc != expected_entries_crc)
        return PARTITION_ERR_CORRUPT;

    /* Walk the entries. */
    for (uint32_t i = 0; i < entry_count; i++)
    {
        uint8_t entry[128];
        uint64_t first;
        uint64_t last;
        uint8_t type;
        char label[PARTITION_LABEL_MAX];
        int rc;

        rc = read_bytes(dev, sector, entries_lba, i * entry_size, entry,
                        sizeof(entry));
        if (rc != PARTITION_OK)
            return rc;

        if (guid_is_zero(entry))
            continue;

        first = le64(entry + GPT_ENTRY_FIRST);
        last = le64(entry + GPT_ENTRY_LAST);
        if (last < first)
            continue;

        gpt_name(entry, label);

        if (guid_is(entry, gpt_esp_guid))
            type = PARTITION_TYPE_GPT_ESP;
        else if (guid_is(entry, gpt_basic_guid))
            type = PARTITION_TYPE_GPT_BASIC;
        else
            type = PARTITION_TYPE_GPT_UNKNOWN;

        /*
         * Every non-empty entry is reported; the GUID only selects the
         * type hint.  The caller accepts a partition with an unknown
         * GUID when a FAT BPB is found at its first sector.
         */
        add_partition(dev, out, max, count, first, last - first + 1, type,
                      true, label, (uint8_t)(i + 1), 0,
                      entry + GPT_ENTRY_UNIQUE, disk_guid);
    }

    return PARTITION_OK;
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

int partition_scan_ex(block_device_t *dev, partition_t *out, size_t max,
                      size_t *count, partition_disk_t *disk)
{
    uint8_t sector[PART_MAX_SECTOR];
    uint8_t mbr_entries[64];
    uint32_t mbr_signature = 0;
    int rc;

    if (disk)
        memset(disk, 0, sizeof(*disk));
    if (!dev || !dev->read || !out || !count || max == 0)
        return PARTITION_ERR_INVALID;
    if (!geometry_ok(dev))
        return PARTITION_ERR_INVALID;

    *count = 0;

    if (block_read(dev, 0, 1, sector) < 0)
        return PARTITION_ERR_IO;

    /*
     * A BPB at LBA 0 is a whole-disk volume (superfloppy), not a partition
     * table.  Report no partitions; the caller keeps mounting it directly.
     */
    if (bpb_looks_valid(sector, dev->sector_size))
        return PARTITION_OK;

    if (sector[510] != 0x55 || sector[511] != 0xAA)
        return PARTITION_OK;

    mbr_signature = le32(sector + MBR_DISK_SIGNATURE);
    if (disk)
        disk->mbr_signature = mbr_signature;

    /* Save the 64-byte MBR table so @sector can be reused for LBA 1. */
    memcpy(mbr_entries, sector + 446, sizeof(mbr_entries));

    /*
     * GPT when LBA 1 carries the signature (a protective MBR is the usual
     * marker, but the signature is what decides), MBR otherwise.
     */
    if (dev->sector_count >= 2)
    {
        if (block_read(dev, 1, 1, sector) < 0)
            return PARTITION_ERR_IO;
        if (memcmp(sector, GPT_SIGNATURE, GPT_SIGNATURE_LEN) == 0)
        {
            if (disk)
            {
                disk->is_gpt = 1;
                disk->mbr_signature = 0;
                memcpy(disk->gpt_disk_guid, sector + GPT_DISK_GUID, 16);
            }
            rc = scan_gpt(dev, sector, out, max, count);
            return rc;
        }
    }

    return scan_mbr(dev, mbr_entries, mbr_signature, sector, out, max, count);
}

int partition_scan(block_device_t *dev, partition_t *out, size_t max,
                   size_t *count)
{
    return partition_scan_ex(dev, out, max, count, NULL);
}

/* One hex nibble, lowercase. */
static char hex_digit(uint8_t v)
{
    return (char)(v < 10 ? '0' + v : 'a' + (v - 10));
}

int partition_guid_to_string(const uint8_t guid[16], char *out, size_t cap)
{
    /*
     * GUID text: the first three fields are little-endian on disk (a1),
     * the last two big-endian (a2).  Canonical form is
     * "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x" in lowercase.
     */
    static const uint8_t order[16] = {
        3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15,
    };
    /* A dash after the 4th, 6th, 8th and 10th byte. */
    static const uint8_t dash_after[16] = {
        0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0,
    };
    size_t pos = 0;

    if (!guid || !out || cap < 37)
        return -1;

    for (size_t i = 0; i < 16; i++)
    {
        const uint8_t byte = guid[order[i]];

        out[pos++] = hex_digit((uint8_t)(byte >> 4));
        out[pos++] = hex_digit((uint8_t)(byte & 0x0F));
        if (dash_after[i])
            out[pos++] = '-';
    }
    out[pos] = '\0';
    return (int)pos;
}

int partition_partuuid(const partition_t *part, char *out, size_t cap)
{
    if (!part || !out)
        return -1;

    if (part->is_gpt)
        return partition_guid_to_string(part->part_guid, out, cap);

    /* MBR: <disk signature 8 hex>-<partition slot 2 hex>, Linux form. */
    if (part->part_index < 1 || part->part_index > 4 || cap < 12)
        return -1;

    static const char hex[] = "0123456789abcdef";
    const uint32_t sig = part->disk_signature;

    for (int i = 0; i < 8; i++)
        out[i] = hex[(sig >> (28 - i * 4)) & 0xFu];
    out[8] = '-';
    out[9] = hex[(part->part_index >> 4) & 0xFu];
    out[10] = hex[part->part_index & 0xFu];
    out[11] = '\0';
    return 11;
}

bool partition_type_is_fat(uint8_t type)
{
    switch (type)
    {
    case PARTITION_TYPE_FAT12:
    case PARTITION_TYPE_FAT16_SMALL:
    case PARTITION_TYPE_FAT16:
    case PARTITION_TYPE_FAT32:
    case PARTITION_TYPE_FAT32_LBA:
    case PARTITION_TYPE_FAT16_LBA:
        return true;
    default:
        return false;
    }
}

bool partition_type_is_fat32(uint8_t type)
{
    return type == PARTITION_TYPE_FAT32 || type == PARTITION_TYPE_FAT32_LBA;
}

bool partition_bpb_at(block_device_t *dev, uint64_t lba)
{
    uint8_t sector[PART_MAX_SECTOR];

    if (!dev || !dev->read || !geometry_ok(dev))
        return false;
    if (lba >= dev->sector_count)
        return false;
    if (block_read(dev, lba, 1, sector) < 0)
        return false;

    return bpb_looks_valid(sector, dev->sector_size);
}

/* ------------------------------------------------------------------ */
/* Sub-device                                                         */
/* ------------------------------------------------------------------ */

static int subdev_read(block_device_t *dev, uint64_t lba, uint32_t count,
                       void *buf)
{
    partition_subdev_t *sub = dev->driver_data;

    /* The block layer already checked lba + count against the window. */
    if (lba > ~(uint64_t)0 - sub->start_lba)
        return BLOCK_ERR_RANGE;

    return block_read(sub->parent, sub->start_lba + lba, count, buf);
}

static int subdev_write(block_device_t *dev, uint64_t lba, uint32_t count,
                        const void *buf)
{
    partition_subdev_t *sub = dev->driver_data;

    if (!sub->parent->write)
        return BLOCK_ERR_INVALID;
    if (lba > ~(uint64_t)0 - sub->start_lba)
        return BLOCK_ERR_RANGE;

    return block_write(sub->parent, sub->start_lba + lba, count, buf);
}

int partition_subdev_init(partition_subdev_t *sub, block_device_t *parent,
                          const partition_t *part)
{
    if (!sub || !parent || !parent->read || !part)
        return PARTITION_ERR_INVALID;
    if (!range_ok(parent, part->start_lba, part->sector_count))
        return PARTITION_ERR_INVALID;

    memset(sub, 0, sizeof(*sub));
    sub->parent = parent;
    sub->start_lba = part->start_lba;

    sub->block.name = parent->name;
    sub->block.sector_size = parent->sector_size;
    sub->block.sector_count = part->sector_count;
    sub->block.read = subdev_read;
    sub->block.write = parent->write ? subdev_write : NULL;
    sub->block.driver_data = sub;
    sub->block.next = NULL;
    return PARTITION_OK;
}
