#ifndef KERNEL_FAT32_H
#define KERNEL_FAT32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <kernel/block.h>
#include <kernel/vfs.h>

/**
 * Read-only FAT32 driver core.
 *
 * The driver speaks to a generic block_device_t and parses everything from
 * bytes: no packed on-disk struct is ever cast.  The block device's sector
 * size and the BPB's bytes-per-sector are independent (4Kn devices with a
 * 512-byte BPB, and the reverse, both work); all I/O goes through one
 * byte-addressed helper.
 *
 * The volume is statically sized: mount() fills caller-owned storage and
 * the read paths use stack sector buffers.  Nothing here allocates.
 */

/* Longest single name (long name or 8.3) accepted, in bytes. */
#define FAT32_MAX_NAME 255

/* Maximum number of path components accepted by the resolver. */
#define FAT32_MAX_COMPONENTS 32

/* Status codes (all errors are negative). */
#define FAT32_OK              0   /* success */
#define FAT32_ERR_INVALID   (-1)  /* bad argument / unusable device */
#define FAT32_ERR_NOT_FAT32 (-2)  /* BPB does not describe a FAT32 volume */
#define FAT32_ERR_IO        (-3)  /* block device read failed */
#define FAT32_ERR_NOT_FOUND (-4)  /* path component does not exist */
#define FAT32_ERR_NOT_DIR   (-5)  /* a non-directory was used as a directory */
#define FAT32_ERR_IS_DIR    (-6)  /* tried to open a directory as a file */
#define FAT32_ERR_CORRUPT   (-7)  /* bad chain, entry or file geometry */
#define FAT32_ERR_CLUSTER   (-8)  /* cluster number outside the volume */
#define FAT32_ERR_TOO_DEEP  (-9)  /* more than FAT32_MAX_COMPONENTS */
#define FAT32_ERR_NAME     (-10)  /* path component longer than 255 */
#define FAT32_ERR_NO_MEMORY (-11) /* reserved; the core does not allocate */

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

    bool dirty;                  /* FAT[1] ClnShut bit clear */
    bool hard_error;             /* FAT[1] HrdErr bit set */
    bool media_mismatch;         /* FAT[0] media != BPB media (warning) */

    uint64_t fat_byte_offset;    /* byte offset of the active FAT */
    uint64_t data_byte_offset;   /* byte offset of cluster 2 */

    /* FSInfo values are hints only; never used for correctness. */
    bool fsinfo_free_valid;
    uint32_t fsinfo_free;
    bool fsinfo_next_valid;
    uint32_t fsinfo_next;
} fat32_volume_t;

/**
 * One directory entry.  @name is the long name when a valid LFN sequence
 * precedes the short entry, otherwise the 8.3 name.  @short_name always
 * holds the 8.3 name (NUL terminated) so lookups can match either form, as
 * FAT semantics require.
 */
typedef struct fat32_dir_entry {
    char name[FAT32_MAX_NAME + 1];
    char short_name[13];
    uint8_t attributes;
    uint32_t first_cluster;
    uint32_t size;
} fat32_dir_entry_t;

/** Open file cursor.  Tracks the current cluster so reads never re-walk. */
typedef struct fat32_file {
    fat32_volume_t *volume;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t cluster;        /* cluster containing pos */
    uint32_t cluster_index;  /* 0-based index of cluster in the chain */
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
 * VFS adapter for FAT32.  It lives in kernel/fs/fat32_vfs.c, a companion
 * file, so the on-disk core above stays free of VFS types; the adapter is
 * built on the public cluster-level API and fat32_read().
 */
extern const vfs_fs_type_t fat32_fs_type;

#endif /* KERNEL_FAT32_H */
