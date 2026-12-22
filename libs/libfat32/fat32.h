// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_FAT32_H
#define MUPIX_FAT32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libblock/block.h>

/**
 * FAT32 driver core (read and write).
 *
 * The driver speaks to a generic block_device_t and parses everything from
 * bytes: no packed on-disk struct is ever cast.  The block device's sector
 * size and the BPB's bytes-per-sector are independent (4Kn devices with a
 * 512-byte BPB, and the reverse, both work); all I/O goes through one
 * byte-addressed helper.
 *
 * The volume is statically sized: mount() fills caller-owned storage and
 * the read/write paths use stack sector buffers.  Nothing here allocates.
 */

/* Longest single name (long name or 8.3) accepted, in bytes. */
#define FAT32_MAX_NAME 255

/* Maximum number of path components accepted by the resolver. */
#define FAT32_MAX_COMPONENTS 32

/* Built-in write-through sector cache geometry (embedded in volume). */
#define FAT32_CACHE_SLOTS 8
#define FAT32_MAX_SECTOR  4096

typedef struct fat32_cache_slot {
    uint64_t lba;
    uint32_t lru;
    bool valid;
    uint8_t data[FAT32_MAX_SECTOR];
} fat32_cache_slot_t;

/* Status codes (all errors are negative). */
#define FAT32_OK              0   /* success */
#define FAT32_ERR_INVALID   (-1)  /* bad argument / unusable device */
#define FAT32_ERR_NOT_FAT32 (-2)  /* BPB does not describe a FAT32 volume */
#define FAT32_ERR_IO        (-3)  /* block device read or write failed */
#define FAT32_ERR_NOT_FOUND (-4)  /* path component does not exist */
#define FAT32_ERR_NOT_DIR   (-5)  /* a non-directory was used as a directory */
#define FAT32_ERR_IS_DIR    (-6)  /* tried to open a directory as a file */
#define FAT32_ERR_CORRUPT   (-7)  /* bad chain, entry or file geometry */
#define FAT32_ERR_CLUSTER   (-8)  /* cluster number outside the volume */
#define FAT32_ERR_TOO_DEEP  (-9)  /* more than FAT32_MAX_COMPONENTS */
#define FAT32_ERR_NAME     (-10)  /* path component longer than 255 */
#define FAT32_ERR_NO_MEMORY (-11) /* reserved; the core does not allocate */
#define FAT32_ERR_NO_SPACE (-12)  /* the volume has no free cluster left */
#define FAT32_ERR_EXISTS   (-13)  /* create: the name already exists */

/** Parsed geometry and state of one mounted FAT32 volume. */
typedef struct fat32_volume {
    block_device_t *dev;

    uint32_t bytes_per_sector;    /* BPB */
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;      /* bytes_per_sector * sectors_per_cluster */
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t fat_size;           /* sectors per FAT */
    uint32_t active_fat;
    uint32_t total_sectors;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint8_t media;               /* BPB media descriptor */
    uint32_t volume_id;          /* BS_VolID (offset 0x43), "XXXX-XXXX" */

    bool dirty;                  /* FAT[1] ClnShut bit clear */
    bool hard_error;             /* FAT[1] HrdErr bit set */
    bool media_mismatch;         /* FAT[0] media != BPB media (warning) */
    bool fat_mirroring;          /* every FAT copy is kept in sync */
    bool fsinfo_present;         /* FSInfo sector has a valid signature */

    uint32_t fsinfo_sector;      /* BPB FSInfo sector number (if present) */

    uint64_t fat_byte_offset;    /* byte offset of the active FAT */
    uint64_t data_byte_offset;   /* byte offset of cluster 2 */

    /* FSInfo values are hints only; never used for correctness. */
    bool fsinfo_free_valid;
    uint32_t fsinfo_free;
    bool fsinfo_next_valid;
    uint32_t fsinfo_next;

    /*
     * Write-through device-sector cache: eliminates stack bounce buffers
     * and avoids re-reading hot FAT and directory sectors on every 4-byte
     * FAT entry or 32-byte dirent access.
     */
    int cache_lock;
    uint32_t cache_clock;
    fat32_cache_slot_t cache[FAT32_CACHE_SLOTS];
} fat32_volume_t;

/**
 * One directory entry.  @name is the long name when a valid LFN sequence
 * precedes the short entry, otherwise the 8.3 name.  @short_name always
 * holds the 8.3 name (NUL terminated) so lookups can match either form, as
 * FAT semantics require.  @dir_cluster and @entry_offset locate the 32-byte
 * short entry on disk (byte offset within the directory's cluster chain),
 * so a writable file can update its own entry.
 */
typedef struct fat32_dir_entry {
    char name[FAT32_MAX_NAME + 1];
    char short_name[13];
    uint8_t attributes;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t dir_cluster;   /* first cluster of the containing directory */
    uint32_t entry_offset;  /* byte offset of the short entry in its chain */
} fat32_dir_entry_t;

/**
 * Open file cursor.  Tracks the current cluster so reads never re-walk.
 * @dir_cluster/@entry_offset locate the on-disk short entry; @entry_dirty
 * records that the entry still needs to be written back.
 */
typedef struct fat32_file {
    fat32_volume_t *volume;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t cluster;        /* cluster containing pos */
    uint32_t cluster_index;  /* 0-based index of cluster in the chain */
    uint32_t dir_cluster;    /* directory holding the short entry */
    uint32_t entry_offset;   /* byte offset of the short entry in its chain */
    bool entry_dirty;        /* the short entry differs from the disk */
} fat32_file_t;

/**
 * fat32_mount - Parse the BPB and fast-check the FAT
 * @vol: caller-owned storage
 * @dev: block device holding the volume
 *
 * Validation order: device sector size, BPB geometry, cluster count (the
 * ONLY type decision), root cluster, active FAT, FAT[0], FAT[1] and finally
 * the optional FSInfo.  Returns FAT32_OK or a negative FAT32_* status.
 */
int fat32_mount(fat32_volume_t *vol, block_device_t *dev);

/* What a boot-sector probe learned about a volume (no mount). */
typedef struct fat32_probe {
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t fat_size;
    uint32_t total_sectors;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint32_t volume_id;   /* BS_VolID at offset 0x43 */
    uint8_t  media;
} fat32_probe_t;

/**
 * fat32_probe_bpb - Validate a boot sector without mounting it
 *
 * @bpb: the first 512 bytes of the volume's boot sector
 * @dev_sector_size: the device's logical sector size (512..4096, pow2)
 * @out: filled on success
 *
 * Applies the FAT32 classification rules of fat32_mount(): boot signature
 * 0x55AA, a valid bytes-per-sector, a power-of-two sectors-per-cluster,
 * at least one FAT, a non-zero total and FAT size, root cluster >= 2 and a
 * cluster count >= 65525 (the only FAT32/FAT16 decision).  Returns
 * FAT32_OK or FAT32_ERR_NOT_FAT32 / FAT32_ERR_INVALID.
 */
int fat32_probe_bpb(const uint8_t *bpb, uint32_t dev_sector_size,
                    fat32_probe_t *out);

/**
 * fat32_cache_invalidate - Drop all cached device sectors for @vol.
 *
 * Needed only if the backing storage is modified outside the FAT32 driver.
 */
void fat32_cache_invalidate(fat32_volume_t *vol);

/** fat32_lookup - Resolve an absolute path to a directory entry. */
int fat32_lookup(fat32_volume_t *vol, const char *path,
                 fat32_dir_entry_t *out);

/** fat32_open - Resolve a path and initialise a read cursor. */
int fat32_open(fat32_volume_t *vol, const char *path, fat32_file_t *file);

/** fat32_read - Read at most @len bytes; @out_read may be short at EOF. */
int fat32_read(fat32_file_t *file, void *buf, size_t len, size_t *out_read);

/**
 * fat32_readdir - List a directory, skipping "." and "..".
 * @out_count receives the number of entries written (at most @max).
 */
int fat32_readdir(fat32_volume_t *vol, const char *path,
                  fat32_dir_entry_t *entries, size_t max, size_t *out_count);

/*
 * Cluster-level entry points used by the VFS adapter.  The adapter keeps
 * a directory's first cluster in its inode data, so it never needs the
 * path-based resolver.
 */

/**
 * fat32_chain_next - Next cluster of a chain
 *
 * Exposed for the VFS adapter's read-cursor hint: after a read ends on a
 * cluster boundary the adapter must know the next cluster without
 * re-walking the chain from the start.  @end is set at the end-of-chain
 * marker; returns FAT32_OK or a negative status.
 */
int fat32_chain_next(fat32_volume_t *vol, uint32_t cluster, uint32_t *next,
                     bool *end);

/** fat32_lookup_in - Look up @name inside the directory at @dir_cluster. */
int fat32_lookup_in(fat32_volume_t *vol, uint32_t dir_cluster,
                    const char *name, fat32_dir_entry_t *out);

/**
 * fat32_readdir_in - Entry @index of a directory, skipping "." and "..".
 * Returns FAT32_ERR_NOT_FOUND past the last entry.
 */
int fat32_readdir_in(fat32_volume_t *vol, uint32_t dir_cluster,
                     uint32_t index, fat32_dir_entry_t *out);

/**
 * fat32_entry_at - Re-read the short entry at @entry_offset in directory
 * @dir_cluster.
 *
 * Fills the same fields a directory scan produces (short name in both name
 * fields, attributes, first cluster, size and location).  A server uses it
 * to refresh an open file's on-disk size before an O_APPEND write, so two
 * handles on one file cannot overwrite each other.
 */
int fat32_entry_at(fat32_volume_t *vol, uint32_t dir_cluster,
                   uint32_t entry_offset, fat32_dir_entry_t *out);

/**
 * fat32_open_at - Position a read cursor on an existing file
 * @vol: volume, @first_cluster: first cluster, @size: file size
 * @pos: initial offset, @file: cursor to fill
 *
 * Walks the cluster chain to the cluster containing @pos so
 * fat32_read() can continue from an arbitrary offset (the VFS read
 * operation receives a position, not a persistent cursor).
 */
int fat32_open_at(fat32_volume_t *vol, uint32_t first_cluster, uint32_t size,
                  uint32_t pos, fat32_file_t *file);

/*
 * Writable core.  All mutation goes through the byte-addressed write
 * helper and follows a write-through policy: the FAT[1] clean-shutdown bit
 * is cleared before the first metadata/data write of an operation and set
 * again only when the operation succeeds (the hard-error bit is preserved).
 * There is no unmount or shutdown path yet, so a failed operation leaves
 * the volume marked dirty.
 */

/**
 * fat32_open_entry - Open an existing directory entry for reading/writing
 *
 * Copies the entry's location into the cursor so fat32_write() can update
 * the short entry.  Directories are rejected with FAT32_ERR_IS_DIR.
 */
int fat32_open_entry(fat32_volume_t *vol, const fat32_dir_entry_t *entry,
                     fat32_file_t *file);

/**
 * fat32_create - Create a file or directory in @dir_cluster
 * @attributes: regular file (0x20), directory (0x10), or a combination
 *              without the LFN (0x0F) or volume-label (0x08) bits
 * @out: receives the created entry including its on-disk location
 *
 * Long names get LFN entries plus a generated "NAME~N.EXT" short name;
 * plain upper-case 8.3 names are stored directly.  Returns
 * FAT32_ERR_EXISTS for a duplicate name and FAT32_ERR_NO_SPACE when the
 * volume or directory cannot grow.
 */
int fat32_create(fat32_volume_t *vol, uint32_t dir_cluster, const char *name,
                 uint8_t attributes, fat32_dir_entry_t *out);

/** fat32_mkdir - fat32_create() with the directory attribute. */
int fat32_mkdir(fat32_volume_t *vol, uint32_t dir_cluster, const char *name,
                fat32_dir_entry_t *out);

/**
 * fat32_write - Write at the cursor position
 *
 * May append (pos == size) or overwrite (pos < size); pos > size is
 * FAT32_ERR_INVALID (no sparse files).  The chain is extended before any
 * byte is written; if that allocation fails the new clusters are released
 * and the file is unchanged (FAT32_ERR_NO_SPACE).  On success the short
 * entry is flushed with the new size and first cluster.
 */
int fat32_write(fat32_file_t *file, const void *buf, size_t len,
                size_t *done);

/** fat32_flush_entry - Write the cursor's size/first cluster back to disk. */
int fat32_flush_entry(fat32_file_t *file);

/**
 * fat32_truncate - Free the entry's chain and zero its size/first cluster
 *
 * The on-disk short entry is updated too; @entry is updated in place.
 */
int fat32_truncate(fat32_volume_t *vol, fat32_dir_entry_t *entry);

/**
 * fat32_unlink - Remove @name from @dir_cluster
 *
 * Frees the file's chain and marks the short entry and its contiguous LFN
 * entries deleted (0xE5).  Directories are rejected with FAT32_ERR_IS_DIR;
 * there is no recursive delete in this task.
 */
int fat32_unlink(fat32_volume_t *vol, uint32_t dir_cluster, const char *name);

/**
 * fat32_rename_in - Move @old_name from @old_dir_cluster to @new_name in
 * @new_dir_cluster
 *
 * Only regular files are moved (FAT32_ERR_IS_DIR otherwise).  The data
 * chain and the short entry's attributes, timestamps and size are kept; a
 * new short/LFN entry is written first and the old entry is marked deleted
 * afterwards, so a failure never loses the data.  @new_out (optional)
 * receives the entry at its new location.  The target name must not exist
 * (FAT32_ERR_EXISTS).
 */
int fat32_rename_in(fat32_volume_t *vol, uint32_t old_dir_cluster,
                    const char *old_name, uint32_t new_dir_cluster,
                    const char *new_name, fat32_dir_entry_t *new_out);

/** fat32_rename - fat32_rename_in() over two absolute volume paths. */
int fat32_rename(fat32_volume_t *vol, const char *old_path,
                 const char *new_path);

#endif /* MUPIX_FAT32_H */
