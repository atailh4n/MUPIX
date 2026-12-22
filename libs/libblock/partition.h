// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_PARTITION_H
#define MUPIX_PARTITION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libblock/block.h>

/**
 * Partition-table scanner (MBR with extended partitions, and GPT).
 *
 * The scanner never trusts the table: every sector read goes through
 * block_read() (which validates the range against the device) and every
 * entry is checked against the device geometry before it is reported --
 * start < sector_count and sector_count <= device sectors - start, with
 * 64-bit arithmetic that cannot overflow.  An entry that points outside
 * the device is skipped, not reported.
 *
 * A disk without an MBR signature is not an error: the scan returns zero
 * partitions.  A superfloppy (a FAT BPB at LBA 0, no partition table) is
 * left to the caller, which can test it with partition_bpb_at(); the scan
 * also reports zero partitions for it so boot code can keep the old
 * whole-disk behaviour.
 *
 * partition_t::type is the MBR partition type for MBR entries.  GPT has no
 * 8-bit type, so a GPT entry gets an MBR-style hint instead (is_gpt tells
 * the schemes apart): PARTITION_TYPE_GPT_ESP for the EFI System Partition,
 * PARTITION_TYPE_GPT_BASIC for Microsoft Basic Data and
 * PARTITION_TYPE_GPT_UNKNOWN otherwise.  label is the GPT partition name
 * converted to printable ASCII (empty for MBR).
 */

/* Longest GPT partition name kept, in bytes including the NUL. */
#define PARTITION_LABEL_MAX 36

/* Default capacity for a scan: 4 MBR primaries + 8 logicals + GPT. */
#define PARTITION_MAX 16

/* MBR partition types the scanner and its callers care about. */
#define PARTITION_TYPE_EMPTY          0x00
#define PARTITION_TYPE_FAT12          0x01
#define PARTITION_TYPE_FAT16_SMALL    0x04
#define PARTITION_TYPE_EXTENDED       0x05
#define PARTITION_TYPE_FAT16          0x06
#define PARTITION_TYPE_FAT32          0x0B
#define PARTITION_TYPE_FAT32_LBA      0x0C
#define PARTITION_TYPE_FAT16_LBA      0x0E
#define PARTITION_TYPE_EXTENDED_LBA   0x0F
#define PARTITION_TYPE_GPT_PROTECTIVE 0xEE

/* GPT hints stored in partition_t::type; only meaningful with is_gpt. */
#define PARTITION_TYPE_GPT_UNKNOWN    0x00
#define PARTITION_TYPE_GPT_ESP        0xEF
#define PARTITION_TYPE_GPT_BASIC      0x0C

/* Status codes: 0 on success, negative on error. */
#define PARTITION_OK           0
#define PARTITION_ERR_INVALID (-1)  /* bad argument or unsupported geometry */
#define PARTITION_ERR_IO      (-2)  /* a block read failed */
#define PARTITION_ERR_CORRUPT (-3)  /* GPT signature/CRC/geometry is broken */

/** One partition found on a device. */
typedef struct partition {
    uint64_t start_lba;     /* first sector of the partition */
    uint64_t sector_count;  /* number of sectors */
    uint8_t type;           /* MBR type, or the GPT hint above */
    uint8_t is_gpt;         /* non-zero when the entry came from GPT */
    /*
     * Identity for PARTUUID matching.  MBR: part_index is the 1-based
     * primary slot (1..4; 0 for logical partitions, which have no
     * stable PARTUUID) and disk_signature is the 32-bit signature at
     * offset 0x1B8.  GPT: part_index is the 1-based GPT entry number,
     * the raw on-disk (mixed-endian) GUIDs are in part_guid and
     * disk_guid, and disk_signature is 0.
     */
    uint8_t part_index;
    uint32_t disk_signature;
    uint8_t part_guid[16];   /* GPT unique partition GUID (raw bytes) */
    uint8_t disk_guid[16];   /* GPT disk GUID from the header (raw bytes) */
    char label[PARTITION_LABEL_MAX]; /* GPT name (ASCII), empty for MBR */
} partition_t;

/** Disk-level identity gathered by a scan (MBR signature or GPT GUIDs). */
typedef struct partition_disk {
    uint8_t is_gpt;
    uint32_t mbr_signature;  /* offset 0x1B8 (0 on GPT) */
    uint8_t gpt_disk_guid[16]; /* GPT header GUID (raw, 0 on MBR) */
} partition_disk_t;

/**
 * partition_scan - Fill @out with the partitions of @dev
 *
 * Understands a classic MBR (four primary entries plus an EBR chain for
 * logical partitions, at most 8 logicals and 16 EBR hops) and GPT
 * (protective MBR, header CRC and entries CRC verified).  At most @max
 * partitions are stored; @count receives how many were stored.
 *
 * Returns PARTITION_OK on a completed scan (even with zero partitions),
 * PARTITION_ERR_INVALID for bad arguments or a sector size the scanner
 * cannot handle (512..4096), PARTITION_ERR_IO when a read fails and
 * PARTITION_ERR_CORRUPT when GPT is present but inconsistent.
 */
int partition_scan(block_device_t *dev, partition_t *out, size_t max,
                   size_t *count);

/**
 * partition_scan_ex - partition_scan() plus disk-level identity
 *
 * @disk may be NULL.  On PARTITION_OK it receives the MBR signature or the
 * GPT disk GUID.  A read error leaves the partitions found so far in @out.
 */
int partition_scan_ex(block_device_t *dev, partition_t *out, size_t max,
                      size_t *count, partition_disk_t *disk);

/**
 * partition_partuuid - Render the PARTUUID text of @part
 *
 * GPT: the canonical lowercase GUID text of the unique partition GUID
 * ("a1b2c3d4-...", mixed-endian fields converted).  MBR: the Linux form
 * "<disk signature 8 hex>-<partition slot 2 hex>".  Returns the text
 * length, or -1 when the partition has no stable PARTUUID or the buffer
 * is too small (needs at least 37 bytes for GPT).
 */
int partition_partuuid(const partition_t *part, char *out, size_t cap);

/** partition_guid_to_string - Raw GPT GUID bytes to canonical text. */
int partition_guid_to_string(const uint8_t guid[16], char *out, size_t cap);

/** partition_type_is_fat - Type is a FAT12/16/32 MBR type (0x01..0x0E). */
bool partition_type_is_fat(uint8_t type);

/** partition_type_is_fat32 - Type is FAT32 (0x0B or 0x0C). */
bool partition_type_is_fat32(uint8_t type);

/**
 * partition_bpb_at - Does the sector at @lba look like a FAT boot sector?
 *
 * Checks the jump instruction (0xEB or 0xE9), a plausible bytes-per-sector
 * (512, 1024, 2048 or 4096) and a non-zero power-of-two sectors-per-cluster.
 * This is only a cheap pre-filter: fat32_mount() has the final word.
 */
bool partition_bpb_at(block_device_t *dev, uint64_t lba);

/**
 * A block device that is a window into another one.
 *
 * Presents [start_lba, start_lba + sector_count) of the parent as a
 * device whose own sector 0 is the partition's first sector, so a
 * filesystem driver needs no partition support at all.  It is not
 * registered with the block layer; the caller owns the storage and keeps
 * it alive for as long as the filesystem is mounted.
 */
typedef struct partition_subdev {
    block_device_t block;   /* the window device */
    block_device_t *parent; /* underlying device */
    uint64_t start_lba;     /* first sector of the window */
} partition_subdev_t;

/**
 * partition_subdev_init - Set @sub up as a window over @part of @parent
 *
 * The parent must have a read operation and the partition must lie inside
 * it; the window inherits the parent's sector size and write operation.
 * Returns PARTITION_OK or PARTITION_ERR_INVALID.
 */
int partition_subdev_init(partition_subdev_t *sub, block_device_t *parent,
                          const partition_t *part);

#endif /* MUPIX_PARTITION_H */
