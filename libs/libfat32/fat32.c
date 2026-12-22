// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <libfat32/fat32.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * FAT32 core (read and write).
 *
 * Everything on disk is read as bytes and assembled with explicit
 * little-endian helpers; no packed struct is cast.  I/O goes through
 * vol_read()/vol_write(), which bridge the block device's sector size and
 * the BPB's bytes-per-sector by moving whole device sectors through a
 * stack bounce buffer and copying the overlapping bytes.
 *
 * The driver never allocates: one stack bounce buffer (at most 4096 B) and
 * one directory-entry buffer per scan are all the temporary storage used.
 */

#define FAT32_MAX_DEVICE_SECTOR FAT32_MAX_SECTOR
#define FAT32_EOC              0x0FFFFFF8u
#define FAT32_BAD              0x0FFFFFF7u
#define FAT32_CLUSTER_MASK     0x0FFFFFFFu
#define FAT32_MIN_CLUSTERS     65525u
#define FAT32_MAX_CLUSTERS     0x0FFFFFF5u
#define FAT32_CLN_SHUT_BIT     0x08000000u
#define FAT32_HRD_ERR_BIT      0x04000000u

/* ------------------------------------------------------------------ */
/* Little-endian field helpers                                         */
/* ------------------------------------------------------------------ */

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* ------------------------------------------------------------------ */
/* Byte-addressed I/O                                                  */
/* ------------------------------------------------------------------ */

/* log2 of a validated power of two (1 -> 0, 512 -> 9). */
static uint32_t pow2_shift(uint32_t value)
{
    uint32_t shift = 0;

    while ((1u << shift) < value)
        shift++;
    return shift;
}

static void cache_acquire(fat32_volume_t *vol)
{
    while (__atomic_exchange_n(&vol->cache_lock, 1, __ATOMIC_ACQUIRE) != 0)
    {
        while (__atomic_load_n(&vol->cache_lock, __ATOMIC_RELAXED) != 0)
        {
#if defined(__i386__) || defined(__x86_64__)
            __asm__ volatile("pause");
#endif
        }
    }
}

static void cache_release(fat32_volume_t *vol)
{
    __atomic_store_n(&vol->cache_lock, 0, __ATOMIC_RELEASE);
}

void fat32_cache_invalidate(fat32_volume_t *vol)
{
    if (!vol)
        return;
    cache_acquire(vol);
    for (uint32_t i = 0; i < FAT32_CACHE_SLOTS; i++)
        vol->cache[i].valid = false;
    cache_release(vol);
}

/* Caller holds vol->cache_lock. */
static fat32_cache_slot_t *cache_find_or_victim(fat32_volume_t *vol,
                                                uint64_t lba, bool *hit)
{
    fat32_cache_slot_t *victim = &vol->cache[0];
    fat32_cache_slot_t *empty = NULL;

    for (uint32_t i = 0; i < FAT32_CACHE_SLOTS; i++)
    {
        fat32_cache_slot_t *s = &vol->cache[i];

        if (s->valid && s->lba == lba)
        {
            *hit = true;
            return s;
        }
        if (!s->valid)
        {
            /* A failed I/O can leave a hole before an existing hit. */
            if (!empty)
                empty = s;
            continue;
        }
        if ((int32_t)(s->lru - victim->lru) < 0)
            victim = s;
    }

    *hit = false;
    return empty ? empty : victim;
}

/*
 * Read @len bytes at @off regardless of the device's sector size.  Uses
 * the volume's write-through sector cache instead of a 4 KiB stack bounce
 * buffer so hot FAT/directory sectors stay resident without blowing stacks.
 */
static int vol_read(fat32_volume_t *vol, uint64_t off, void *buf, size_t len)
{
    uint8_t *out = buf;
    uint32_t sector_size;
    uint32_t shift;

    if (!vol || !vol->dev || !buf)
        return FAT32_ERR_INVALID;

    sector_size = vol->dev->sector_size;
    if (sector_size == 0 || sector_size > FAT32_MAX_DEVICE_SECTOR ||
        (sector_size & (sector_size - 1)) != 0)
        return FAT32_ERR_INVALID;

    if (len == 0)
        return FAT32_OK;

    /* 64-bit arithmetic: off + len must not wrap. */
    if (off > ~(uint64_t)0 - (uint64_t)len)
        return FAT32_ERR_INVALID;

    /* The sector size is a power of two: shift/mask, never 64-bit div. */
    shift = pow2_shift(sector_size);

    while (len > 0)
    {
        const uint64_t lba = off >> shift;
        const uint32_t within = (uint32_t)(off & (sector_size - 1));
        size_t chunk = (size_t)(sector_size - within);
        fat32_cache_slot_t *slot;
        bool hit = false;

        if (chunk > len)
            chunk = len;

        cache_acquire(vol);
        slot = cache_find_or_victim(vol, lba, &hit);
        if (!hit)
        {
            if (block_read(vol->dev, lba, 1, slot->data) < 0)
            {
                slot->valid = false;
                cache_release(vol);
                return FAT32_ERR_IO;
            }
            slot->lba = lba;
            slot->valid = true;
        }
        slot->lru = ++vol->cache_clock;
        memcpy(out, slot->data + within, chunk);
        cache_release(vol);

        out += chunk;
        off += chunk;
        len -= chunk;
    }

    return FAT32_OK;
}

/*
 * Write @len bytes at @off regardless of the device's sector size.  Each
 * device sector is write-through via the volume's sector cache: partial
 * sectors load the cached/on-disk contents first, modify, and immediately
 * flush through block_write().
 */
static int vol_write(fat32_volume_t *vol, uint64_t off, const void *buf,
                     size_t len)
{
    const uint8_t *in = buf;
    uint32_t sector_size;
    uint32_t shift;

    if (!vol || !vol->dev || !vol->dev->write || !buf)
        return FAT32_ERR_INVALID;

    sector_size = vol->dev->sector_size;
    if (sector_size == 0 || sector_size > FAT32_MAX_DEVICE_SECTOR ||
        (sector_size & (sector_size - 1)) != 0)
        return FAT32_ERR_INVALID;

    if (len == 0)
        return FAT32_OK;

    if (off > ~(uint64_t)0 - (uint64_t)len)
        return FAT32_ERR_INVALID;

    shift = pow2_shift(sector_size);

    while (len > 0)
    {
        const uint64_t lba = off >> shift;
        const uint32_t within = (uint32_t)(off & (sector_size - 1));
        size_t chunk = (size_t)(sector_size - within);
        fat32_cache_slot_t *slot;
        bool hit = false;

        if (chunk > len)
            chunk = len;

        cache_acquire(vol);
        slot = cache_find_or_victim(vol, lba, &hit);

        /* A partial sector must keep the bytes around the request. */
        if (!hit && (within != 0 || chunk != sector_size))
        {
            if (block_read(vol->dev, lba, 1, slot->data) < 0)
            {
                slot->valid = false;
                cache_release(vol);
                return FAT32_ERR_IO;
            }
        }

        memcpy(slot->data + within, in, chunk);

        if (block_write(vol->dev, lba, 1, slot->data) < 0)
        {
            /* Never leave failed unwritten data resident in cache. */
            slot->valid = false;
            cache_release(vol);
            return FAT32_ERR_IO;
        }

        slot->lba = lba;
        slot->valid = true;
        slot->lru = ++vol->cache_clock;
        cache_release(vol);

        in += chunk;
        off += chunk;
        len -= chunk;
    }

    return FAT32_OK;
}
static int cluster_offset(fat32_volume_t *vol, uint32_t cluster,
                          uint64_t *out)
{
    uint64_t index;
    uint64_t off;

    if (cluster < 2 || cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    index = (uint64_t)(cluster - 2);
    off = vol->data_byte_offset + index * vol->cluster_bytes;
    if (off < vol->data_byte_offset) /* multiplication wrapped */
        return FAT32_ERR_INVALID;

    *out = off;
    return FAT32_OK;
}

/* Unmasked 32-bit FAT entry for @cluster from the active FAT. */
static int fat_entry_read32(fat32_volume_t *vol, uint32_t cluster,
                            uint32_t *value)
{
    uint64_t off;
    uint8_t raw[4];
    int rc;

    if (cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    /* The entry must live inside this FAT copy, not spill into the data. */
    if ((uint64_t)cluster * 4 + 4 > (uint64_t)vol->fat_size * vol->bytes_per_sector)
        return FAT32_ERR_CORRUPT;

    off = vol->fat_byte_offset + (uint64_t)cluster * 4;
    rc = vol_read(vol, off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;

    *value = le32(raw);
    return FAT32_OK;
}

/* Masked 28-bit FAT entry for @cluster from the active FAT. */
static int fat_entry_raw(fat32_volume_t *vol, uint32_t cluster,
                         uint32_t *value)
{
    uint32_t full;
    int rc = fat_entry_read32(vol, cluster, &full);

    if (rc != FAT32_OK)
        return rc;

    *value = full & FAT32_CLUSTER_MASK;
    return FAT32_OK;
}

/*
 * Write a 32-bit FAT entry, preserving the reserved top 4 bits.  The
 * active FAT is the source of those bits; every mirrored copy is updated
 * unless the BPB ext_flags mirroring bit disabled mirroring.  The entry
 * must lie inside the FAT area (checked before any I/O).
 */
static int fat_set_entry(fat32_volume_t *vol, uint32_t cluster,
                         uint32_t value)
{
    uint32_t old;
    uint32_t merged;
    uint8_t raw[4];
    uint32_t copies;
    int rc;

    if (!vol)
        return FAT32_ERR_INVALID;
    if (cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    if ((uint64_t)cluster * 4 + 4 >
        (uint64_t)vol->fat_size * vol->bytes_per_sector)
        return FAT32_ERR_CORRUPT;

    rc = fat_entry_read32(vol, cluster, &old);
    if (rc != FAT32_OK)
        return rc;

    merged = (old & ~FAT32_CLUSTER_MASK) | (value & FAT32_CLUSTER_MASK);
    raw[0] = (uint8_t)merged;
    raw[1] = (uint8_t)(merged >> 8);
    raw[2] = (uint8_t)(merged >> 16);
    raw[3] = (uint8_t)(merged >> 24);

    copies = vol->fat_mirroring ? vol->num_fats : 1;
    for (uint32_t i = 0; i < copies; i++)
    {
        const uint32_t fat_index = vol->fat_mirroring ? i : vol->active_fat;
        const uint64_t off = (uint64_t)vol->reserved_sectors *
                                 vol->bytes_per_sector +
                             (uint64_t)fat_index * vol->fat_size *
                                 vol->bytes_per_sector +
                             (uint64_t)cluster * 4;

        rc = vol_write(vol, off, raw, sizeof(raw));
        if (rc != FAT32_OK)
            return rc;
    }

    return FAT32_OK;
}

/*
 * Dirty-bit policy: every mutating operation clears the clean-shutdown
 * bit before its first write and restores it after the last successful
 * write.  The hard-error bit is never touched.
 */
static int mark_dirty(fat32_volume_t *vol)
{
    uint32_t value;
    int rc;

    rc = fat_entry_raw(vol, 1, &value);
    if (rc != FAT32_OK)
        return rc;

    if (!(value & FAT32_CLN_SHUT_BIT))
    {
        vol->dirty = true;
        return FAT32_OK;
    }

    rc = fat_set_entry(vol, 1, value & ~FAT32_CLN_SHUT_BIT);
    if (rc != FAT32_OK)
        return rc;

    vol->dirty = true;
    return FAT32_OK;
}

static int mark_clean(fat32_volume_t *vol)
{
    uint32_t value;
    int rc;

    rc = fat_entry_raw(vol, 1, &value);
    if (rc != FAT32_OK)
        return rc;

    rc = fat_set_entry(vol, 1, value | FAT32_CLN_SHUT_BIT);
    if (rc != FAT32_OK)
        return rc;

    vol->dirty = false;
    return FAT32_OK;
}

/* Begin/end an operation; @rc is the operation's status. */
static int op_begin(fat32_volume_t *vol)
{
    return mark_dirty(vol);
}

static int op_end(fat32_volume_t *vol, int rc)
{
    if (rc != FAT32_OK)
        return rc; /* leave the volume dirty: it may be inconsistent */

    return mark_clean(vol);
}

/*
 * FSInfo is a hint, never a source of truth.  Updates are best effort:
 * a read or write failure here must not fail an allocation that already
 * succeeded on the FAT itself.
 */
static void fsinfo_store(fat32_volume_t *vol, uint32_t free_count,
                         uint32_t next_free)
{
    vol->fsinfo_free_valid = free_count != 0xFFFFFFFF;
    vol->fsinfo_free = free_count;
    vol->fsinfo_next_valid = next_free != 0xFFFFFFFF &&
                             next_free >= 2 &&
                             next_free < vol->cluster_count + 2;
    vol->fsinfo_next = next_free;
}

static void fsinfo_update(fat32_volume_t *vol, int alloc_delta,
                          uint32_t next_free)
{
    uint8_t sector[512];
    const uint64_t off = (uint64_t)vol->fsinfo_sector *
                         vol->bytes_per_sector;
    uint32_t free_count;
    uint32_t next;

    if (!vol->fsinfo_present || vol->fsinfo_sector == 0 ||
        vol->fsinfo_sector >= vol->reserved_sectors ||
        vol->bytes_per_sector < sizeof(sector) ||
        vol->bytes_per_sector > FAT32_MAX_DEVICE_SECTOR)
        return;

    if (vol_read(vol, off, sector, sizeof(sector)) != FAT32_OK)
        return;
    if (le32(sector) != 0x41615252 || le32(sector + 484) != 0x61417272 ||
        le32(sector + 508) != 0xAA550000)
        return;

    free_count = le32(sector + 488);
    if (alloc_delta < 0)
    {
        if (free_count != 0xFFFFFFFF)
            free_count = free_count > 0 ? free_count - 1 : 0xFFFFFFFF;
    }
    else if (alloc_delta > 0)
    {
        const uint32_t add = (uint32_t)alloc_delta;

        if (free_count != 0xFFFFFFFF)
        {
            if (free_count > vol->cluster_count - add)
                free_count = 0xFFFFFFFF; /* bogus hint: invalidate */
            else
                free_count += add;
        }
    }

    next = next_free;
    if (next < 2 || next >= vol->cluster_count + 2)
        next = 0xFFFFFFFF;

    put32(sector + 488, free_count);
    put32(sector + 492, next);

    if (vol_write(vol, off + 488, sector + 488, 8) != FAT32_OK)
        return;

    fsinfo_store(vol, free_count, next);
}

/*
 * Allocate one free cluster.  The FSInfo next-free hint is used only when
 * it is marked valid AND the hinted entry is actually free; otherwise the
 * scan starts at cluster 2.  A stale, full or corrupt FSInfo can therefore
 * never break allocation -- it only loses the shortcut.
 */
static int fat_alloc_cluster(fat32_volume_t *vol, uint32_t *out)
{
    uint32_t start = 2;
    uint32_t found = 0;

    if (!vol || !out)
        return FAT32_ERR_INVALID;

    if (vol->fsinfo_next_valid && vol->fsinfo_next >= 2 &&
        vol->fsinfo_next < vol->cluster_count + 2)
    {
        uint32_t value;

        if (fat_entry_raw(vol, vol->fsinfo_next, &value) == FAT32_OK &&
            value == 0)
        {
            start = vol->fsinfo_next;
        }
    }

    for (uint32_t c = start; c < vol->cluster_count + 2; c++)
    {
        uint32_t value;
        int rc = fat_entry_raw(vol, c, &value);

        if (rc != FAT32_OK)
            return rc;
        if (value == 0)
        {
            found = c;
            break;
        }
    }

    /* Wrap around when the hint started past a free cluster below it. */
    if (found == 0 && start != 2)
    {
        for (uint32_t c = 2; c < start; c++)
        {
            uint32_t value;
            int rc = fat_entry_raw(vol, c, &value);

            if (rc != FAT32_OK)
                return rc;
            if (value == 0)
            {
                found = c;
                break;
            }
        }
    }

    if (found == 0)
        return FAT32_ERR_NO_SPACE;

    {
        const uint32_t next_hint = found + 1 < vol->cluster_count + 2
                                       ? found + 1
                                       : 0xFFFFFFFF;
        int rc = fat_set_entry(vol, found, FAT32_EOC);

        if (rc != FAT32_OK)
            return rc;
        fsinfo_update(vol, -1, next_hint);
    }

    *out = found;
    return FAT32_OK;
}

/*
 * Free a whole chain.  The walk is bounded by the cluster count, so a
 * looping or out-of-range link can never spin.  A corrupt link stops the
 * walk after the clusters seen so far have been freed.
 */
static int fat_free_chain(fat32_volume_t *vol, uint32_t cluster)
{
    uint32_t current = cluster;
    uint32_t freed = 0;
    uint32_t steps = 0;

    if (!vol)
        return FAT32_ERR_INVALID;
    if (cluster == 0)
        return FAT32_OK;
    if (cluster < 2 || cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    while (current >= 2 && current < vol->cluster_count + 2 &&
           steps < vol->cluster_count)
    {
        uint32_t value;
        int rc = fat_entry_raw(vol, current, &value);

        if (rc != FAT32_OK)
            return rc;

        if (value == 0)
            break; /* already free: a looping/corrupt chain revisited it */

        rc = fat_set_entry(vol, current, 0);
        if (rc != FAT32_OK)
            return rc;

        freed++;
        steps++;

        if (value >= FAT32_EOC)
            break;
        if (value == FAT32_BAD || value < 2 ||
            value >= vol->cluster_count + 2)
            break; /* corrupt link: stop, but the clusters seen are freed */

        current = value;
    }

    if (freed > 0)
        fsinfo_update(vol, (int)freed, cluster);

    return FAT32_OK;
}

/*
 * Next cluster of a chain.  @end is set for an end-of-chain marker.
 * Free, bad and reserved entries are corruption; out-of-range links are
 * rejected so a chain can never leave the volume.
 */
static int chain_next(fat32_volume_t *vol, uint32_t cluster, uint32_t *next,
                      bool *end)
{
    uint32_t value;
    int rc = fat_entry_raw(vol, cluster, &value);

    if (rc != FAT32_OK)
        return rc;

    *end = false;
    if (value >= FAT32_EOC)
    {
        *end = true;
        return FAT32_OK;
    }
    if (value == FAT32_BAD || value == 0 || value >= 0x0FFFFFF0)
        return FAT32_ERR_CORRUPT;
    if (value == cluster)
        return FAT32_ERR_CORRUPT; /* self-loop */
    if (value < 2 || value >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    *next = value;
    return FAT32_OK;
}

/* ------------------------------------------------------------------ */
/* Names                                                              */
/* ------------------------------------------------------------------ */

static char ascii_upper(char c)
{
    if (c >= 'a' && c <= 'z')
        return (char)(c - 'a' + 'A');
    return c;
}

static bool name_equal(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (ascii_upper(*a) != ascii_upper(*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* The LFN checksum over the 11-byte short name. */
static uint8_t short_checksum(const uint8_t name[11])
{
    uint8_t sum = 0;

    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + name[i]);

    return sum;
}

/* Build the display form of an 8.3 name.  NT lowercase flags are applied
 * only when no long name is available. */
static void build_short_name(const uint8_t raw[32], bool apply_nt,
                             char out[13])
{
    uint8_t name[11];
    bool lower_base;
    bool lower_ext;
    int base_len;
    int ext_len;
    int o = 0;

    memcpy(name, raw, 11);
    if (name[0] == 0x05)
        name[0] = 0xE5;

    if (name[0] == '.')
    {
        out[o++] = '.';
        if (name[1] == '.')
            out[o++] = '.';
        out[o] = '\0';
        return;
    }

    lower_base = apply_nt && (raw[12] & 0x08) != 0;
    lower_ext = apply_nt && (raw[12] & 0x10) != 0;

    base_len = 8;
    while (base_len > 0 && name[base_len - 1] == ' ')
        base_len--;
    ext_len = 3;
    while (ext_len > 0 && name[8 + ext_len - 1] == ' ')
        ext_len--;

    for (int i = 0; i < base_len; i++)
        out[o++] = lower_base ? (char)(name[i] | 0x20) : (char)name[i];
    if (ext_len > 0)
    {
        out[o++] = '.';
        for (int i = 0; i < ext_len; i++)
            out[o++] = lower_ext ? (char)(name[8 + i] | 0x20) : (char)name[8 + i];
    }
    out[o] = '\0';
}

/* ------------------------------------------------------------------ */
/* Long file names                                                    */
/* ------------------------------------------------------------------ */

typedef struct lfn_state {
    uint16_t units[FAT32_MAX_NAME]; /* UTF-16 payload, index = char */
    int expected;                   /* next ordinal expected (descending) */
    uint8_t checksum;
    bool active;
    bool overflow;
} lfn_state_t;

static void lfn_reset(lfn_state_t *lfn)
{
    memset(lfn, 0, sizeof(*lfn));
    lfn->expected = -1;
}

static void lfn_feed(lfn_state_t *lfn, const uint8_t raw[32])
{
    static const uint8_t offsets[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    const uint8_t seq = raw[0];
    const uint8_t ord = seq & 0x3F;
    size_t base;

    if (seq & 0x40)
    {
        /* Last (highest) ordinal starts a new sequence. */
        if (ord == 0 || ord > 20)
        {
            lfn->active = false;
            return;
        }
        for (size_t i = 0; i < FAT32_MAX_NAME; i++)
            lfn->units[i] = 0xFFFF;
        lfn->active = true;
        lfn->overflow = false;
        lfn->expected = ord;
        lfn->checksum = raw[13];
    }
    else if (!lfn->active || ord != lfn->expected)
    {
        /* Out of order or a fragment without a start: discard entirely. */
        lfn->active = false;
        return;
    }

    base = (size_t)(ord - 1) * 13;
    for (size_t i = 0; i < 13; i++)
    {
        const uint16_t unit = le16(raw + offsets[i]);

        if (base + i >= FAT32_MAX_NAME)
        {
            /* The terminator (or padding) may sit exactly at index 255. */
            if (unit != 0xFFFF && unit != 0x0000)
                lfn->overflow = true;
        }
        else
        {
            lfn->units[base + i] = unit;
        }
    }

    lfn->expected--;
}

static bool lfn_complete(const lfn_state_t *lfn, uint8_t checksum)
{
    return lfn->active && lfn->expected == 0 && !lfn->overflow &&
           lfn->checksum == checksum;
}

/* Convert the collected UTF-16 units to UTF-8.  Returns false on overflow. */
static bool lfn_name(const lfn_state_t *lfn, char out[FAT32_MAX_NAME + 1])
{
    size_t n = 0;

    for (size_t i = 0; i < FAT32_MAX_NAME; i++)
    {
        uint16_t unit = lfn->units[i];
        uint8_t enc[3];
        size_t enc_len;

        if (unit == 0x0000 || unit == 0xFFFF)
            break;

        if (unit < 0x80)
        {
            enc[0] = (uint8_t)unit;
            enc_len = 1;
        }
        else if (unit < 0x800)
        {
            enc[0] = (uint8_t)(0xC0 | (unit >> 6));
            enc[1] = (uint8_t)(0x80 | (unit & 0x3F));
            enc_len = 2;
        }
        else
        {
            enc[0] = (uint8_t)(0xE0 | (unit >> 12));
            enc[1] = (uint8_t)(0x80 | ((unit >> 6) & 0x3F));
            enc[2] = (uint8_t)(0x80 | (unit & 0x3F));
            enc_len = 3;
        }

        if (n + enc_len > FAT32_MAX_NAME)
            return false;
        memcpy(out + n, enc, enc_len);
        n += enc_len;
    }

    out[n] = '\0';
    return n > 0;
}

/* ------------------------------------------------------------------ */
/* Directory scanning                                                 */
/* ------------------------------------------------------------------ */

/* Callback: 0 continues, >0 stops successfully, <0 aborts with an error. */
typedef int (*fat32_dir_cb)(void *ctx, const fat32_dir_entry_t *entry);

static int dir_scan(fat32_volume_t *vol, uint32_t start, fat32_dir_cb cb,
                    void *ctx)
{
    lfn_state_t lfn;
    uint32_t cluster = start;
    uint32_t steps = 0;
    uint32_t cluster_index = 0;

    if (start < 2 || start >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    lfn_reset(&lfn);

    for (;;)
    {
        uint64_t base;
        int rc = cluster_offset(vol, cluster, &base);

        if (rc != FAT32_OK)
            return rc;

        for (uint32_t off = 0; off < vol->cluster_bytes; off += 32)
        {
            uint8_t raw[32];
            fat32_dir_entry_t entry;
            uint8_t attr;
            bool use_lfn;
            char short_name[13];
            uint64_t linear;

            rc = vol_read(vol, base + off, raw, sizeof(raw));
            if (rc != FAT32_OK)
                return rc;

            if (raw[0] == 0x00) /* name terminator: end of directory */
                return FAT32_OK;
            if (raw[0] == 0xE5) /* deleted */
            {
                lfn_reset(&lfn);
                continue;
            }

            attr = raw[11];
            if (attr == 0x0F) /* long-name fragment */
            {
                lfn_feed(&lfn, raw);
                continue;
            }
            if (attr & 0x08) /* volume label */
            {
                lfn_reset(&lfn);
                continue;
            }

            memset(&entry, 0, sizeof(entry));
            use_lfn = lfn_complete(&lfn, short_checksum(raw));
            build_short_name(raw, !use_lfn, short_name);
            memcpy(entry.short_name, short_name, sizeof(entry.short_name));

            if (!use_lfn || !lfn_name(&lfn, entry.name))
                memcpy(entry.name, short_name, strlen(short_name) + 1);

            entry.attributes = attr;
            entry.first_cluster = ((uint32_t)le16(raw + 20) << 16) |
                                  (uint32_t)le16(raw + 26);
            entry.size = le32(raw + 28);
            entry.dir_cluster = start;
            linear = (uint64_t)cluster_index * vol->cluster_bytes + off;
            if (linear > 0xFFFFFFFFu)
                return FAT32_ERR_CORRUPT;
            entry.entry_offset = (uint32_t)linear;
            lfn_reset(&lfn);

            rc = cb(ctx, &entry);
            if (rc < 0)
                return rc;
            if (rc > 0)
                return FAT32_OK;
        }

        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, cluster, &next, &end);
            if (rc != FAT32_OK)
                return rc;
            if (end)
                return FAT32_OK;
            cluster = next;
        }

        cluster_index++;
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT; /* looping directory chain */
    }
}

typedef struct lookup_ctx {
    const char *name;
    fat32_dir_entry_t *out;
    bool found;
} lookup_ctx_t;

static int lookup_cb(void *ctx, const fat32_dir_entry_t *entry)
{
    lookup_ctx_t *lookup = ctx;

    if (name_equal(entry->name, lookup->name) ||
        name_equal(entry->short_name, lookup->name))
    {
        *lookup->out = *entry;
        lookup->found = true;
        return 1;
    }

    return 0;
}

static int dir_lookup(fat32_volume_t *vol, uint32_t dir_cluster,
                      const char *name, fat32_dir_entry_t *out)
{
    lookup_ctx_t lookup;
    int rc;

    lookup.name = name;
    lookup.out = out;
    lookup.found = false;

    rc = dir_scan(vol, dir_cluster, lookup_cb, &lookup);
    if (rc != FAT32_OK)
        return rc;

    return lookup.found ? FAT32_OK : FAT32_ERR_NOT_FOUND;
}

static void fill_dir_entry(uint32_t cluster, fat32_dir_entry_t *out)
{
    memset(out, 0, sizeof(*out));
    out->attributes = 0x10;
    out->first_cluster = cluster;
}

/* ------------------------------------------------------------------ */
/* Path resolution                                                    */
/* ------------------------------------------------------------------ */

int fat32_lookup(fat32_volume_t *vol, const char *path,
                 fat32_dir_entry_t *out)
{
    uint32_t current;
    int depth = 0;
    const char *p;

    if (!vol || !path || !out)
        return FAT32_ERR_INVALID;

    current = vol->root_cluster;
    p = path;
    while (*p == '/')
        p++;

    if (*p == '\0')
    {
        fill_dir_entry(current, out);
        return FAT32_OK;
    }

    while (*p)
    {
        char component[FAT32_MAX_NAME + 1];
        size_t len = 0;
        bool last;

        while (*p && *p != '/')
        {
            if (len >= FAT32_MAX_NAME)
                return FAT32_ERR_NAME;
            component[len++] = *p++;
        }
        component[len] = '\0';
        while (*p == '/')
            p++;
        last = (*p == '\0');

        if (++depth > FAT32_MAX_COMPONENTS)
            return FAT32_ERR_TOO_DEEP;

        if (strcmp(component, ".") == 0)
        {
            if (last)
                fill_dir_entry(current, out);
            continue;
        }

        if (strcmp(component, "..") == 0)
        {
            if (current != vol->root_cluster)
            {
                fat32_dir_entry_t parent;
                int rc = dir_lookup(vol, current, "..", &parent);

                if (rc != FAT32_OK)
                    return rc;
                current = parent.first_cluster;
                if (current == 0 || current == vol->root_cluster)
                    current = vol->root_cluster;
            }
            if (last)
                fill_dir_entry(current, out);
            continue;
        }

        {
            fat32_dir_entry_t entry;
            int rc = dir_lookup(vol, current, component, &entry);

            if (rc != FAT32_OK)
                return rc;

            if (last)
            {
                *out = entry;
                return FAT32_OK;
            }

            if (!(entry.attributes & 0x10))
                return FAT32_ERR_NOT_DIR;

            current = entry.first_cluster;
            if (current < 2)
                return FAT32_ERR_CORRUPT;
        }
    }

    fill_dir_entry(current, out);
    return FAT32_OK;
}

int fat32_lookup_in(fat32_volume_t *vol, uint32_t dir_cluster,
                    const char *name, fat32_dir_entry_t *out)
{
    if (!vol || !name || !out || name[0] == '\0')
        return FAT32_ERR_INVALID;
    if (dir_cluster < 2 || dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    return dir_lookup(vol, dir_cluster, name, out);
}

/* ------------------------------------------------------------------ */
/* Mount                                                              */
/* ------------------------------------------------------------------ */

static int valid_bytes_per_sector(uint32_t bps)
{
    return bps == 512 || bps == 1024 || bps == 2048 || bps == 4096;
}

int fat32_probe_bpb(const uint8_t *bpb, uint32_t dev_sector_size,
                    fat32_probe_t *out)
{
    uint32_t bytes_per_sector;
    uint32_t total_sectors;
    uint32_t fat_size;
    uint32_t root_cluster;
    uint8_t sectors_per_cluster;
    uint8_t num_fats;
    uint16_t reserved_sectors;
    uint64_t metadata;
    uint64_t clusters;

    if (!bpb || !out)
        return FAT32_ERR_INVALID;
    if (dev_sector_size == 0 || dev_sector_size > FAT32_MAX_DEVICE_SECTOR ||
        (dev_sector_size & (dev_sector_size - 1)) != 0)
        return FAT32_ERR_INVALID;

    /* Boot sector signature: last two bytes of the first 512. */
    if (bpb[510] != 0x55 || bpb[511] != 0xAA)
        return FAT32_ERR_NOT_FAT32;

    bytes_per_sector = le16(bpb + 11);
    if (!valid_bytes_per_sector(bytes_per_sector))
        return FAT32_ERR_NOT_FAT32;

    sectors_per_cluster = bpb[13];
    if (sectors_per_cluster == 0 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0)
        return FAT32_ERR_NOT_FAT32;
    if ((uint64_t)bytes_per_sector * sectors_per_cluster > 65536)
        return FAT32_ERR_NOT_FAT32;

    reserved_sectors = le16(bpb + 14);
    if (reserved_sectors < 1)
        return FAT32_ERR_NOT_FAT32;

    num_fats = bpb[16];
    if (num_fats < 1)
        return FAT32_ERR_NOT_FAT32;

    total_sectors = le16(bpb + 19);
    if (total_sectors == 0)
        total_sectors = le32(bpb + 32);
    if (total_sectors == 0)
        return FAT32_ERR_NOT_FAT32;

    fat_size = le32(bpb + 36);
    if (fat_size < 1)
        return FAT32_ERR_NOT_FAT32;

    root_cluster = le32(bpb + 44);
    if (root_cluster < 2)
        return FAT32_ERR_NOT_FAT32;

    metadata = (uint64_t)reserved_sectors + (uint64_t)num_fats * fat_size;
    if ((uint64_t)total_sectors <= metadata)
        return FAT32_ERR_NOT_FAT32;

    clusters = ((uint64_t)total_sectors - metadata) >>
               pow2_shift(sectors_per_cluster);
    if (clusters < FAT32_MIN_CLUSTERS || clusters > FAT32_MAX_CLUSTERS)
        return FAT32_ERR_NOT_FAT32;

    memset(out, 0, sizeof(*out));
    out->bytes_per_sector = bytes_per_sector;
    out->sectors_per_cluster = sectors_per_cluster;
    out->reserved_sectors = reserved_sectors;
    out->num_fats = num_fats;
    out->fat_size = fat_size;
    out->total_sectors = total_sectors;
    out->cluster_count = (uint32_t)clusters;
    out->root_cluster = root_cluster;
    out->volume_id = le32(bpb + 67); /* BS_VolID */
    out->media = bpb[21];
    return FAT32_OK;
}

int fat32_mount(fat32_volume_t *vol, block_device_t *dev)
{
    uint8_t bpb[512];
    uint8_t fsinfo_sector[512];
    uint32_t bytes_per_sector;
    uint32_t fat_size;
    uint32_t total_sectors;
    uint32_t root_cluster;
    uint32_t active_fat = 0;
    uint32_t fat0;
    uint32_t fat1;
    uint64_t metadata;
    uint64_t clusters;
    uint8_t sectors_per_cluster;
    uint8_t num_fats;
    uint16_t reserved_sectors;
    uint16_t fsinfo_sector_number;
    uint8_t ext_flags;
    int rc;

    if (!vol || !dev)
        return FAT32_ERR_INVALID;

    memset(vol, 0, sizeof(*vol));

    if (dev->sector_size == 0 || dev->sector_size > FAT32_MAX_DEVICE_SECTOR ||
        (dev->sector_size & (dev->sector_size - 1)) != 0)
        return FAT32_ERR_INVALID;

    vol->dev = dev;

    rc = vol_read(vol, 0, bpb, sizeof(bpb));
    if (rc != FAT32_OK)
        return rc;

    /* One shared BPB decision for mount and probe (plan 0.10-03 B5). */
    fat32_probe_t probe;
    rc = fat32_probe_bpb(bpb, dev->sector_size, &probe);
    if (rc != FAT32_OK)
        return rc;

    /* --- BPB geometry ------------------------------------------------ */
    bytes_per_sector = le16(bpb + 11);
    if (!valid_bytes_per_sector(bytes_per_sector))
        return FAT32_ERR_NOT_FAT32;

    sectors_per_cluster = bpb[13];
    if (sectors_per_cluster == 0 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0)
        return FAT32_ERR_NOT_FAT32;
    if ((uint64_t)bytes_per_sector * sectors_per_cluster > 65536)
        return FAT32_ERR_NOT_FAT32;

    reserved_sectors = le16(bpb + 14);
    if (reserved_sectors < 1)
        return FAT32_ERR_NOT_FAT32;

    num_fats = bpb[16];
    if (num_fats < 1)
        return FAT32_ERR_NOT_FAT32;

    total_sectors = le16(bpb + 19);
    if (total_sectors == 0)
        total_sectors = le32(bpb + 32);
    if (total_sectors == 0)
        return FAT32_ERR_NOT_FAT32;

    fat_size = le32(bpb + 36);
    if (fat_size < 1)
        return FAT32_ERR_NOT_FAT32;

    root_cluster = le32(bpb + 44);
    if (root_cluster < 2)
        return FAT32_ERR_NOT_FAT32;

    ext_flags = bpb[40];
    if (ext_flags & 0x80)
    {
        active_fat = ext_flags & 0x0F;
        if (active_fat >= num_fats)
            return FAT32_ERR_NOT_FAT32;
    }

    /* --- Type decision: cluster count only --------------------------- */
    metadata = (uint64_t)reserved_sectors + (uint64_t)num_fats * fat_size;
    if ((uint64_t)total_sectors <= metadata)
        return FAT32_ERR_NOT_FAT32;

    clusters = ((uint64_t)total_sectors - metadata) >>
               pow2_shift(sectors_per_cluster);
    if (clusters < FAT32_MIN_CLUSTERS || clusters > FAT32_MAX_CLUSTERS)
        return FAT32_ERR_NOT_FAT32;
    if (root_cluster >= clusters + 2)
        return FAT32_ERR_NOT_FAT32;

    vol->bytes_per_sector = bytes_per_sector;
    vol->sectors_per_cluster = sectors_per_cluster;
    vol->cluster_bytes = bytes_per_sector * sectors_per_cluster;
    vol->reserved_sectors = reserved_sectors;
    vol->num_fats = num_fats;
    vol->fat_size = fat_size;
    vol->active_fat = active_fat;
    vol->total_sectors = total_sectors;
    vol->cluster_count = (uint32_t)clusters;
    vol->root_cluster = root_cluster;
    vol->media = bpb[21];
    vol->volume_id = probe.volume_id;
    vol->fat_mirroring = (ext_flags & 0x80) == 0;
    vol->fat_byte_offset = (uint64_t)reserved_sectors * bytes_per_sector +
                           (uint64_t)active_fat * fat_size * bytes_per_sector;
    vol->data_byte_offset = metadata * bytes_per_sector;

    /* --- FAT[0]: media descriptor + EOC bits ------------------------- */
    rc = fat_entry_raw(vol, 0, &fat0);
    if (rc != FAT32_OK)
        return rc;
    if (fat0 < FAT32_EOC)
        return FAT32_ERR_NOT_FAT32;
    if ((uint8_t)(fat0 & 0xFF) != vol->media)
        vol->media_mismatch = true; /* warning only */

    /* --- FAT[1]: clean-shutdown and hard-error bits ------------------ */
    rc = fat_entry_raw(vol, 1, &fat1);
    if (rc != FAT32_OK)
        return rc;
    vol->dirty = (fat1 & FAT32_CLN_SHUT_BIT) == 0;
    vol->hard_error = (fat1 & FAT32_HRD_ERR_BIT) != 0;

    /* --- FSInfo: hints only, never a mount failure ------------------- */
    fsinfo_sector_number = le16(bpb + 48);
    if (fsinfo_sector_number != 0 && fsinfo_sector_number != 0xFFFF &&
        fsinfo_sector_number < reserved_sectors)
    {
        vol->fsinfo_sector = fsinfo_sector_number;
        rc = vol_read(vol, (uint64_t)fsinfo_sector_number * bytes_per_sector,
                      fsinfo_sector, sizeof(fsinfo_sector));
        if (rc == FAT32_OK &&
            le32(fsinfo_sector) == 0x41615252 &&
            le32(fsinfo_sector + 484) == 0x61417272 &&
            le32(fsinfo_sector + 508) == 0xAA550000)
        {
            const uint32_t free_count = le32(fsinfo_sector + 488);
            const uint32_t next_free = le32(fsinfo_sector + 492);

            vol->fsinfo_present = true;
            if (free_count != 0xFFFFFFFF && free_count <= vol->cluster_count)
            {
                vol->fsinfo_free_valid = true;
                vol->fsinfo_free = free_count;
            }
            if (next_free != 0xFFFFFFFF && next_free >= 2 &&
                next_free < vol->cluster_count + 2)
            {
                vol->fsinfo_next_valid = true;
                vol->fsinfo_next = next_free;
            }
        }
        /* Any failure or bad signature is ignored: the hints stay invalid. */
    }

    return FAT32_OK;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

int fat32_open(fat32_volume_t *vol, const char *path, fat32_file_t *file)
{
    fat32_dir_entry_t entry;
    int rc;

    if (!vol || !path || !file)
        return FAT32_ERR_INVALID;

    rc = fat32_lookup(vol, path, &entry);
    if (rc != FAT32_OK)
        return rc;

    return fat32_open_entry(vol, &entry, file);
}

int fat32_chain_next(fat32_volume_t *vol, uint32_t cluster, uint32_t *next,
                     bool *end)
{
    if (!vol || !next || !end)
        return FAT32_ERR_INVALID;

    return chain_next(vol, cluster, next, end);
}

int fat32_open_at(fat32_volume_t *vol, uint32_t first_cluster, uint32_t size,
                  uint32_t pos, fat32_file_t *file)
{
    uint32_t cluster;
    uint32_t index;
    uint32_t steps = 0;

    if (!vol || !file)
        return FAT32_ERR_INVALID;
    if (pos > size)
        return FAT32_ERR_INVALID;

    memset(file, 0, sizeof(*file));
    file->volume = vol;
    file->first_cluster = first_cluster;
    file->size = size;
    file->pos = pos;

    if (size == 0 || pos == size)
    {
        file->cluster = first_cluster;
        return FAT32_OK;
    }

    if (first_cluster < 2 || first_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CORRUPT;

    cluster = first_cluster;
    index = pos / vol->cluster_bytes;
    for (uint32_t i = 0; i < index; i++)
    {
        uint32_t next;
        bool end;
        int rc = chain_next(vol, cluster, &next, &end);

        if (rc != FAT32_OK)
            return rc;
        if (end)
            return FAT32_ERR_CORRUPT;
        cluster = next;
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }

    file->cluster = cluster;
    file->cluster_index = index;
    return FAT32_OK;
}

int fat32_read(fat32_file_t *file, void *buf, size_t len, size_t *out_read)
{
    fat32_volume_t *vol;
    size_t want;
    size_t done = 0;

    if (!file || !file->volume || !buf || !out_read)
        return FAT32_ERR_INVALID;

    *out_read = 0;
    vol = file->volume;

    if (file->pos >= file->size || len == 0)
        return FAT32_OK;

    want = (size_t)(file->size - file->pos);
    if (want > len)
        want = len;

    while (done < want)
    {
        const uint32_t within = file->pos % vol->cluster_bytes;
        size_t chunk = (size_t)(vol->cluster_bytes - within);
        uint64_t off;
        int rc;

        if (chunk > want - done)
            chunk = want - done;

        rc = cluster_offset(vol, file->cluster, &off);
        if (rc != FAT32_OK)
            return rc;

        rc = vol_read(vol, off + within, (uint8_t *)buf + done, chunk);
        if (rc != FAT32_OK)
            return rc;

        file->pos += (uint32_t)chunk;
        done += chunk;

        if (done < want)
        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, file->cluster, &next, &end);
            if (rc != FAT32_OK)
                return rc;
            if (end)
                return FAT32_ERR_CORRUPT; /* chain shorter than the size */
            file->cluster = next;
            if (++file->cluster_index >= vol->cluster_count)
                return FAT32_ERR_CORRUPT; /* looping chain */
        }
    }

    *out_read = done;
    return FAT32_OK;
}

/* ------------------------------------------------------------------ */
/* readdir                                                            */
/* ------------------------------------------------------------------ */

typedef struct readdir_ctx {
    fat32_dir_entry_t *entries;
    size_t max;
    size_t count;
} readdir_ctx_t;

static int readdir_cb(void *ctx, const fat32_dir_entry_t *entry)
{
    readdir_ctx_t *list = ctx;

    if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0 ||
        strcmp(entry->short_name, ".") == 0 ||
        strcmp(entry->short_name, "..") == 0)
        return 0;

    if (list->count >= list->max)
        return 1;

    list->entries[list->count++] = *entry;
    return list->count >= list->max ? 1 : 0;
}

int fat32_readdir(fat32_volume_t *vol, const char *path,
                  fat32_dir_entry_t *entries, size_t max, size_t *out_count)
{
    fat32_dir_entry_t dir;
    readdir_ctx_t list;
    int rc;

    if (!vol || !path || (!entries && max != 0) || !out_count)
        return FAT32_ERR_INVALID;

    *out_count = 0;
    if (max == 0)
        return FAT32_OK;

    rc = fat32_lookup(vol, path, &dir);
    if (rc != FAT32_OK)
        return rc;
    if (!(dir.attributes & 0x10))
        return FAT32_ERR_NOT_DIR;

    list.entries = entries;
    list.max = max;
    list.count = 0;

    rc = dir_scan(vol, dir.first_cluster, readdir_cb, &list);
    if (rc != FAT32_OK)
        return rc;

    *out_count = list.count;
    return FAT32_OK;
}

/* ------------------------------------------------------------------ */
/* Cluster-level readdir (VFS adapter)                                 */
/* ------------------------------------------------------------------ */

typedef struct readdir_in_ctx {
    uint32_t index;
    uint32_t seen;
    fat32_dir_entry_t *out;
    bool found;
} readdir_in_ctx_t;

static int readdir_in_cb(void *ctx, const fat32_dir_entry_t *entry)
{
    readdir_in_ctx_t *list = ctx;

    if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0 ||
        strcmp(entry->short_name, ".") == 0 ||
        strcmp(entry->short_name, "..") == 0)
        return 0;

    if (list->seen == list->index)
    {
        *list->out = *entry;
        list->found = true;
        return 1;
    }

    list->seen++;
    return 0;
}

int fat32_readdir_in(fat32_volume_t *vol, uint32_t dir_cluster,
                     uint32_t index, fat32_dir_entry_t *out)
{
    readdir_in_ctx_t list;
    int rc;

    if (!vol || !out)
        return FAT32_ERR_INVALID;
    if (dir_cluster < 2 || dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    list.index = index;
    list.seen = 0;
    list.out = out;
    list.found = false;

    rc = dir_scan(vol, dir_cluster, readdir_in_cb, &list);
    if (rc != FAT32_OK)
        return rc;

    return list.found ? FAT32_OK : FAT32_ERR_NOT_FOUND;
}

/* ------------------------------------------------------------------ */
/* Writable core                                                       */
/* ------------------------------------------------------------------ */

/*
 * Timestamps: there is no clock in the core, so every created entry gets
 * the same compile-time constant (1980-01-01 00:00:00, the FAT epoch is
 * 1980) instead of inventing a time source.  Callers that care can update
 * the fields themselves later.
 */
#define FAT32_FIXED_DATE 0x0021u /* day 1, month 1, year 1980 */
#define FAT32_FIXED_TIME 0x0000u
#define FAT32_MAX_FILE_SIZE 0xFFFFFFFFu

/* Map a linear byte offset in a directory chain to cluster + offset. */
static int dir_locate(fat32_volume_t *vol, uint32_t dir_cluster,
                      uint32_t byte_offset, uint32_t *cluster_out,
                      uint32_t *off_out)
{
    uint32_t cluster = dir_cluster;
    uint32_t index = byte_offset / vol->cluster_bytes;
    uint32_t off = byte_offset % vol->cluster_bytes;
    uint32_t steps = 0;

    if (dir_cluster < 2 || dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    for (uint32_t i = 0; i < index; i++)
    {
        uint32_t next;
        bool end;
        int rc = chain_next(vol, cluster, &next, &end);

        if (rc != FAT32_OK)
            return rc;
        if (end)
            return FAT32_ERR_CORRUPT;
        cluster = next;
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }

    *cluster_out = cluster;
    *off_out = off;
    return FAT32_OK;
}

/*
 * Read the short entry at a known directory offset.  Unlike
 * fat32_readdir_in() this addresses the entry directly (dir_locate), which
 * is what an open file needs: it remembers dir_cluster/entry_offset.
 */
int fat32_entry_at(fat32_volume_t *vol, uint32_t dir_cluster,
                   uint32_t entry_offset, fat32_dir_entry_t *out)
{
    uint32_t cluster;
    uint32_t off;
    uint64_t base;
    uint8_t raw[32];
    char short_name[13];
    int rc;

    if (!vol || !out)
        return FAT32_ERR_INVALID;
    if (entry_offset % 32 != 0)
        return FAT32_ERR_INVALID;

    rc = dir_locate(vol, dir_cluster, entry_offset, &cluster, &off);
    if (rc != FAT32_OK)
        return rc;
    rc = cluster_offset(vol, cluster, &base);
    if (rc != FAT32_OK)
        return rc;
    rc = vol_read(vol, base + off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;
    if (raw[0] == 0x00 || raw[0] == 0xE5 || raw[11] == 0x0F)
        return FAT32_ERR_NOT_FOUND;

    memset(out, 0, sizeof(*out));
    build_short_name(raw, true, short_name);
    memcpy(out->short_name, short_name, sizeof(out->short_name));
    memcpy(out->name, short_name, strlen(short_name) + 1);
    out->attributes = raw[11];
    out->first_cluster = ((uint32_t)le16(raw + 20) << 16) |
                         (uint32_t)le16(raw + 26);
    out->size = le32(raw + 28);
    out->dir_cluster = dir_cluster;
    out->entry_offset = entry_offset;
    return FAT32_OK;
}

/* Zero a whole data cluster through vol_write() in bounded chunks. */
static int zero_cluster(fat32_volume_t *vol, uint32_t cluster)
{
    uint8_t zeros[512];
    uint64_t base;
    int rc = cluster_offset(vol, cluster, &base);

    if (rc != FAT32_OK)
        return rc;

    memset(zeros, 0, sizeof(zeros));
    for (uint32_t done = 0; done < vol->cluster_bytes;)
    {
        size_t chunk = vol->cluster_bytes - done;

        if (chunk > sizeof(zeros))
            chunk = sizeof(zeros);
        rc = vol_write(vol, base + done, zeros, chunk);
        if (rc != FAT32_OK)
            return rc;
        done += (uint32_t)chunk;
    }

    return FAT32_OK;
}

/* Append one zeroed cluster to a directory chain; returns its number. */
static int dir_extend(fat32_volume_t *vol, uint32_t dir_cluster,
                      uint32_t *out)
{
    uint32_t last = dir_cluster;
    uint32_t steps = 0;
    uint32_t fresh;
    int rc;

    for (;;)
    {
        uint32_t next;
        bool end;

        rc = chain_next(vol, last, &next, &end);
        if (rc != FAT32_OK)
            return rc;
        if (end)
            break;
        last = next;
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }

    rc = fat_alloc_cluster(vol, &fresh);
    if (rc != FAT32_OK)
        return rc;

    rc = fat_set_entry(vol, last, fresh);
    if (rc != FAT32_OK)
    {
        fat_free_chain(vol, fresh);
        return rc;
    }

    rc = zero_cluster(vol, fresh);
    if (rc != FAT32_OK)
        return rc;

    *out = fresh;
    return FAT32_OK;
}

/*
 * Find @need consecutive free directory slots (0x00 terminator or 0xE5
 * deleted).  When the terminator is reached and the chain is too short it
 * is extended by whole clusters.  Returns the starting linear slot index.
 */
static int dir_find_run(fat32_volume_t *vol, uint32_t dir_cluster,
                        uint32_t need, uint32_t *start_out)
{
    const uint32_t slots_per_cluster = vol->cluster_bytes / 32;
    uint32_t cluster = dir_cluster;
    uint32_t steps = 0;
    uint32_t chain_len = 0;
    uint32_t linear = 0;
    uint32_t run = 0;
    uint32_t run_start = 0;
    uint32_t terminator = 0xFFFFFFFFu;

    if (need == 0 || slots_per_cluster == 0)
        return FAT32_ERR_INVALID;

    for (;;)
    {
        uint64_t base;
        int rc = cluster_offset(vol, cluster, &base);

        if (rc != FAT32_OK)
            return rc;

        if (terminator == 0xFFFFFFFFu)
        {
            for (uint32_t off = 0; off < vol->cluster_bytes; off += 32)
            {
                uint8_t raw[32];

                rc = vol_read(vol, base + off, raw, sizeof(raw));
                if (rc != FAT32_OK)
                    return rc;

                if (raw[0] == 0x00)
                {
                    terminator = linear;
                    break;
                }
                if (raw[0] == 0xE5)
                {
                    if (run == 0)
                        run_start = linear;
                    run++;
                    if (run >= need)
                    {
                        *start_out = run_start;
                        return FAT32_OK;
                    }
                }
                else
                {
                    run = 0;
                }
                linear++;
            }
        }

        chain_len++;
        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, cluster, &next, &end);
            if (rc != FAT32_OK)
                return rc;
            if (end)
                break;
            cluster = next;
        }
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }

    if (chain_len > 0xFFFFFFFFu / slots_per_cluster)
        return FAT32_ERR_CORRUPT; /* entry_offset could not address it */
    {
        uint32_t total = chain_len * slots_per_cluster;
        uint32_t start = run > 0 ? run_start
                                : (terminator != 0xFFFFFFFFu ? terminator
                                                            : total);

        if (start > total)
            start = total;

        while (total - start < need)
        {
            uint32_t fresh;
            int rc = dir_extend(vol, dir_cluster, &fresh);

            if (rc != FAT32_OK)
                return rc;
            total += slots_per_cluster;
        }

        *start_out = start;
    }
    return FAT32_OK;
}

/* Write @count 32-byte slots starting at linear slot @start_slot. */
static int dir_write_slots(fat32_volume_t *vol, uint32_t dir_cluster,
                           uint32_t start_slot, const uint8_t *slots,
                           uint32_t count)
{
    uint32_t cluster;
    uint32_t off;
    int rc;

    if ((uint64_t)start_slot * 32 > 0xFFFFFFFFu)
        return FAT32_ERR_CORRUPT;

    rc = dir_locate(vol, dir_cluster, start_slot * 32, &cluster, &off);
    if (rc != FAT32_OK)
        return rc;

    for (uint32_t i = 0; i < count; i++)
    {
        uint64_t base;

        rc = cluster_offset(vol, cluster, &base);
        if (rc != FAT32_OK)
            return rc;
        rc = vol_write(vol, base + off, slots + (size_t)i * 32, 32);
        if (rc != FAT32_OK)
            return rc;

        off += 32;
        if (off >= vol->cluster_bytes && i + 1 < count)
        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, cluster, &next, &end);
            if (rc != FAT32_OK)
                return rc;
            if (end)
                return FAT32_ERR_CORRUPT;
            cluster = next;
            off = 0;
        }
    }

    return FAT32_OK;
}

/* 8.3 helpers ------------------------------------------------------- */

/* The freestanding libc exposes only a subset of <string.h>. */
static bool char_in_set(char c, const char *set)
{
    while (*set)
    {
        if (*set == c)
            return true;
        set++;
    }
    return false;
}

static const char *find_last_char(const char *s, char c)
{
    const char *last = NULL;

    while (*s)
    {
        if (*s == c)
            last = s;
        s++;
    }
    return last;
}

static bool span_has_char(const char *s, size_t n, char c)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == c)
            return true;
    return false;
}

static bool valid_83_char(char c)
{
    if (c >= 'A' && c <= 'Z')
        return true;
    if (c >= '0' && c <= '9')
        return true;
    return char_in_set(c, "!#$%&'()-@^_`{}~");
}

/* True when @name is already a valid upper-case 8.3 name; fills @out11. */
static bool direct_83(const char *name, uint8_t out11[11])
{
    const size_t len = strlen(name);
    const char *dot = find_last_char(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : len;
    size_t ext_len = dot ? strlen(dot + 1) : 0;

    if (dot == name)
        return false; /* ".foo" needs the LFN path */
    if (base_len < 1 || base_len > 8 || ext_len > 3)
        return false;
    if (dot && span_has_char(name, base_len, '.'))
        return false;
    if (dot && find_last_char(dot + 1, '.') != NULL)
        return false;

    for (size_t i = 0; i < base_len; i++)
        if (!valid_83_char(name[i]))
            return false;
    for (size_t i = 0; i < ext_len; i++)
        if (!valid_83_char(dot[1 + i]))
            return false;

    memset(out11, ' ', 11);
    memcpy(out11, name, base_len);
    if (ext_len)
        memcpy(out11 + 8, dot + 1, ext_len);
    return true;
}

/* Display form of an 11-byte short name ("NAME.EXT"). */
static void display_83(const uint8_t name11[11], char out[13])
{
    int base_len = 8;
    int ext_len = 3;
    int o = 0;

    while (base_len > 0 && name11[base_len - 1] == ' ')
        base_len--;
    while (ext_len > 0 && name11[8 + ext_len - 1] == ' ')
        ext_len--;

    for (int i = 0; i < base_len; i++)
        out[o++] = (char)name11[i];
    if (ext_len > 0)
    {
        out[o++] = '.';
        for (int i = 0; i < ext_len; i++)
            out[o++] = (char)name11[8 + i];
    }
    out[o] = '\0';
}

static char sanitize_83(char c)
{
    c = ascii_upper(c);
    return valid_83_char(c) ? c : '_';
}

/* "BASE~N" truncated to 8 characters plus the extension. */
static void make_tail(uint8_t out11[11], const char *base, size_t base_len,
                      const char *ext, size_t ext_len, uint32_t n)
{
    char tail[8];
    char digits[10];
    int d = 0;
    int len = 0;
    int keep;
    uint32_t value = n;

    do
    {
        digits[d++] = (char)('0' + value % 10);
        value /= 10;
    } while (value && d < (int)sizeof(digits));

    keep = 8 - d - 1;
    if (keep < 0)
        keep = 0;
    if ((size_t)keep > base_len)
        keep = (int)base_len;

    for (int i = 0; i < keep; i++)
        tail[len++] = base[i];
    tail[len++] = '~';
    while (d > 0)
        tail[len++] = digits[--d];

    memset(out11, ' ', 11);
    for (int i = 0; i < len; i++)
        out11[i] = (uint8_t)tail[i];
    for (size_t i = 0; i < ext_len && i < 3; i++)
        out11[8 + i] = (uint8_t)ext[i];
}

typedef struct short_check {
    const char *display;
    bool found;
} short_check_t;

static int short_check_cb(void *ctx, const fat32_dir_entry_t *entry)
{
    short_check_t *check = ctx;

    if (name_equal(entry->short_name, check->display) ||
        name_equal(entry->name, check->display))
    {
        check->found = true;
        return 1;
    }
    return 0;
}

static int short_exists(fat32_volume_t *vol, uint32_t dir_cluster,
                        const char *display)
{
    short_check_t check;
    int rc;

    check.display = display;
    check.found = false;
    rc = dir_scan(vol, dir_cluster, short_check_cb, &check);
    if (rc != FAT32_OK)
        return rc;
    return check.found ? 1 : 0;
}

/*
 * Pick the short name for @name.  A plain upper-case 8.3 name is stored
 * directly (no LFN, no NT case flags); anything else becomes "NAME~N.EXT"
 * with N increasing until it is unique.  @lfn_count_out is 0 for a direct
 * 8.3 name, otherwise ceil(len/13) (at most 20).
 */
static int short_name_for(fat32_volume_t *vol, uint32_t dir_cluster,
                          const char *name, uint8_t out11[11],
                          char display[13], uint32_t *lfn_count_out)
{
    char base[256];
    char ext[4];
    size_t base_len;
    size_t ext_len = 0;
    const char *dot;

    if (direct_83(name, out11))
    {
        display_83(out11, display);
        *lfn_count_out = 0;
        return FAT32_OK;
    }

    dot = find_last_char(name, '.');
    if (dot && dot != name)
    {
        base_len = (size_t)(dot - name);
        ext_len = strlen(dot + 1);
        if (ext_len > 3)
            ext_len = 3;
        for (size_t i = 0; i < ext_len; i++)
            ext[i] = sanitize_83(dot[1 + i]);
    }
    else
    {
        base_len = strlen(name);
    }
    if (base_len > sizeof(base))
        base_len = sizeof(base);
    for (size_t i = 0; i < base_len; i++)
        base[i] = sanitize_83(name[i]);
    if (base_len == 0)
    {
        base[0] = '_';
        base_len = 1;
    }

    for (uint32_t n = 1; n <= 9999999u; n++)
    {
        int exists;

        make_tail(out11, base, base_len, ext, ext_len, n);
        display_83(out11, display);
        exists = short_exists(vol, dir_cluster, display);
        if (exists < 0)
            return exists;
        if (exists == 0)
        {
            const size_t len = strlen(name);

            *lfn_count_out = (uint32_t)((len + 12) / 13);
            return FAT32_OK;
        }
    }

    return FAT32_ERR_EXISTS;
}

/* Build a 32-byte short directory entry. */
static void build_short_entry(uint8_t raw[32], const uint8_t name11[11],
                              uint8_t attributes, uint32_t first_cluster,
                              uint32_t size)
{
    memset(raw, 0, 32);
    memcpy(raw, name11, 11);
    raw[11] = attributes;
    raw[12] = 0; /* no NT lower-case flags */
    put16(raw + 14, FAT32_FIXED_TIME); /* creation time */
    put16(raw + 16, FAT32_FIXED_DATE); /* creation date */
    put16(raw + 18, FAT32_FIXED_DATE); /* last access date */
    put16(raw + 20, (uint16_t)(first_cluster >> 16));
    put16(raw + 22, FAT32_FIXED_TIME); /* write time */
    put16(raw + 24, FAT32_FIXED_DATE); /* write date */
    put16(raw + 26, (uint16_t)first_cluster);
    put32(raw + 28, size);
}

/* Build one LFN slot.  @ord is 1-based, @last sets the 0x40 flag. */
static void build_lfn_entry(uint8_t raw[32], uint8_t ord, bool last,
                            uint8_t checksum, const char *name, size_t len)
{
    static const uint8_t offsets[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    const size_t base = (size_t)(ord - 1) * 13;

    memset(raw, 0, 32);
    raw[0] = (uint8_t)(ord | (last ? 0x40 : 0));
    raw[11] = 0x0F;
    raw[13] = checksum;

    for (size_t i = 0; i < 13; i++)
    {
        const size_t index = base + i;
        uint16_t unit;

        if (index < len)
            unit = (uint16_t)(uint8_t)name[index]; /* ASCII/Latin-1 */
        else if (index == len)
            unit = 0x0000;
        else
            unit = 0xFFFF;
        put16(raw + offsets[i], unit);
    }
}

/* ------------------------------------------------------------------ */
/* Open / flush                                                        */
/* ------------------------------------------------------------------ */

int fat32_open_entry(fat32_volume_t *vol, const fat32_dir_entry_t *entry,
                     fat32_file_t *file)
{
    if (!vol || !entry || !file)
        return FAT32_ERR_INVALID;

    if (entry->attributes & 0x10)
        return FAT32_ERR_IS_DIR;
    if (entry->first_cluster == 0 && entry->size != 0)
        return FAT32_ERR_CORRUPT;
    if (entry->first_cluster != 0 &&
        (entry->first_cluster < 2 ||
         entry->first_cluster >= vol->cluster_count + 2))
        return FAT32_ERR_CORRUPT;

    memset(file, 0, sizeof(*file));
    file->volume = vol;
    file->first_cluster = entry->first_cluster;
    file->size = entry->size;
    file->cluster = entry->first_cluster;
    file->dir_cluster = entry->dir_cluster;
    file->entry_offset = entry->entry_offset;
    return FAT32_OK;
}

int fat32_flush_entry(fat32_file_t *file)
{
    fat32_volume_t *vol;
    uint32_t cluster;
    uint32_t off;
    uint8_t raw[32];
    uint64_t base;
    int rc;

    if (!file || !file->volume)
        return FAT32_ERR_INVALID;
    if (!file->entry_dirty)
        return FAT32_OK;
    if (file->dir_cluster < 2)
        return FAT32_ERR_INVALID;

    vol = file->volume;
    rc = dir_locate(vol, file->dir_cluster, file->entry_offset, &cluster,
                    &off);
    if (rc != FAT32_OK)
        return rc;
    rc = cluster_offset(vol, cluster, &base);
    if (rc != FAT32_OK)
        return rc;
    rc = vol_read(vol, base + off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;

    put16(raw + 20, (uint16_t)(file->first_cluster >> 16));
    put16(raw + 26, (uint16_t)file->first_cluster);
    put32(raw + 28, file->size);

    rc = vol_write(vol, base + off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;

    file->entry_dirty = false;
    return FAT32_OK;
}

/* ------------------------------------------------------------------ */
/* Create                                                              */
/* ------------------------------------------------------------------ */

int fat32_create(fat32_volume_t *vol, uint32_t dir_cluster, const char *name,
                 uint8_t attributes, fat32_dir_entry_t *out)
{
    uint8_t name11[11];
    char display[13];
    uint32_t lfn_count = 0;
    uint8_t slots[21 * 32];
    uint32_t slot_count;
    uint32_t start_slot = 0;
    uint32_t first = 0;
    uint32_t short_slot;
    uint32_t name_len;
    uint8_t checksum;
    fat32_dir_entry_t existing;
    int rc;

    if (!vol || !name || !out)
        return FAT32_ERR_INVALID;
    name_len = (uint32_t)strlen(name);
    if (name_len == 0 || name_len > FAT32_MAX_NAME)
        return name_len == 0 ? FAT32_ERR_INVALID : FAT32_ERR_NAME;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        span_has_char(name, strlen(name), '/'))
        return FAT32_ERR_INVALID;
    if ((attributes & 0x0F) == 0x0F || (attributes & 0x08) != 0)
        return FAT32_ERR_INVALID; /* LFN or volume-label attribute */
    if (dir_cluster < 2 || dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    rc = dir_lookup(vol, dir_cluster, name, &existing);
    if (rc == FAT32_OK)
        return FAT32_ERR_EXISTS;
    if (rc != FAT32_ERR_NOT_FOUND)
        return rc;

    rc = short_name_for(vol, dir_cluster, name, name11, display, &lfn_count);
    if (rc != FAT32_OK)
        return rc;
    if (lfn_count > 20)
        return FAT32_ERR_NAME;

    rc = op_begin(vol);
    if (rc != FAT32_OK)
        return rc;

    if (attributes & 0x10)
    {
        uint8_t dots[64];
        uint8_t dot11[11];
        uint8_t dotdot11[11];
        uint64_t base;
        uint32_t parent = dir_cluster == vol->root_cluster ? 0 : dir_cluster;

        rc = fat_alloc_cluster(vol, &first);
        if (rc != FAT32_OK)
            return rc;
        rc = zero_cluster(vol, first);
        if (rc == FAT32_OK)
            rc = cluster_offset(vol, first, &base);
        if (rc != FAT32_OK)
            return rc;

        memset(dot11, ' ', sizeof(dot11));
        dot11[0] = '.';
        memset(dotdot11, ' ', sizeof(dotdot11));
        dotdot11[0] = '.';
        dotdot11[1] = '.';
        build_short_entry(dots, dot11, 0x10, first, 0);
        build_short_entry(dots + 32, dotdot11, 0x10, parent, 0);
        rc = vol_write(vol, base, dots, sizeof(dots));
        if (rc != FAT32_OK)
            return rc;
    }

    slot_count = lfn_count + 1;
    rc = dir_find_run(vol, dir_cluster, slot_count, &start_slot);
    if (rc != FAT32_OK)
    {
        if (first != 0)
            fat_free_chain(vol, first);
        return rc;
    }

    checksum = short_checksum(name11);
    for (uint32_t i = 0; i < lfn_count; i++)
    {
        const uint8_t ord = (uint8_t)(lfn_count - i);

        build_lfn_entry(slots + (size_t)i * 32, ord, ord == lfn_count,
                        checksum, name, name_len);
    }
    build_short_entry(slots + (size_t)lfn_count * 32, name11, attributes,
                      first, 0);

    rc = dir_write_slots(vol, dir_cluster, start_slot, slots, slot_count);
    if (rc != FAT32_OK)
        return rc;

    short_slot = start_slot + lfn_count;
    if ((uint64_t)short_slot * 32 > 0xFFFFFFFFu)
        return FAT32_ERR_CORRUPT;

    memset(out, 0, sizeof(*out));
    memcpy(out->name, lfn_count ? name : display,
           strlen(lfn_count ? name : display) + 1);
    memcpy(out->short_name, display, strlen(display) + 1);
    out->attributes = attributes;
    out->first_cluster = first;
    out->size = 0;
    out->dir_cluster = dir_cluster;
    out->entry_offset = short_slot * 32;

    return op_end(vol, FAT32_OK);
}

int fat32_mkdir(fat32_volume_t *vol, uint32_t dir_cluster, const char *name,
                fat32_dir_entry_t *out)
{
    return fat32_create(vol, dir_cluster, name, 0x10, out);
}

/* ------------------------------------------------------------------ */
/* Write                                                               */
/* ------------------------------------------------------------------ */

int fat32_write(fat32_file_t *file, const void *buf, size_t len, size_t *done)
{
    fat32_volume_t *vol;
    const uint8_t *src = buf;
    uint32_t pos;
    uint32_t target_index;
    uint32_t pos_index;
    uint32_t wcur;
    uint32_t widx;
    uint32_t first_new = 0;
    uint32_t prev_link = 0;
    bool head_new = false;
    size_t written = 0;
    int rc;

    if (!file || !file->volume || !buf || !done)
        return FAT32_ERR_INVALID;

    *done = 0;
    vol = file->volume;
    pos = file->pos;

    if (pos > file->size)
        return FAT32_ERR_INVALID;
    if (len == 0)
        return FAT32_OK;
    if ((uint64_t)pos + len > FAT32_MAX_FILE_SIZE)
        return FAT32_ERR_NO_SPACE;

    rc = op_begin(vol);
    if (rc != FAT32_OK)
        return rc;

    target_index = (pos + (uint32_t)len - 1) / vol->cluster_bytes;
    pos_index = pos / vol->cluster_bytes;

    if (file->first_cluster == 0)
    {
        uint32_t fresh;

        if (pos != 0)
            return FAT32_ERR_CORRUPT;
        rc = fat_alloc_cluster(vol, &fresh);
        if (rc != FAT32_OK)
            return rc;
        file->first_cluster = fresh;
        file->cluster = fresh;
        file->cluster_index = 0;
        head_new = true;
    }

    /*
     * Seek to the cluster holding pos.  At pos == size the chain may end
     * exactly on the boundary; that cluster is allocated below.
     *
     * Start from the cursor when it already points at or before pos: a
     * caller writing sequentially (the VFS keeps the fat32_file_t between
     * writes) then pays one step per call instead of re-walking the whole
     * chain - without this, copying an N-cluster file is O(N^2) FAT reads.
     * The cursor is only a hint: a stale one is no worse than starting at
     * the beginning, and every step is still validated by chain_next.
     */
    if (file->cluster >= 2 && file->cluster_index <= pos_index)
    {
        wcur = file->cluster;
        widx = file->cluster_index;
    }
    else
    {
        wcur = file->first_cluster;
        widx = 0;
    }
    while (widx < pos_index)
    {
        uint32_t next;
        bool end;

        rc = chain_next(vol, wcur, &next, &end);
        if (rc != FAT32_OK)
            return rc;
        if (end)
        {
            if (pos == file->size)
                break; /* append at a cluster boundary */
            return FAT32_ERR_CORRUPT;
        }
        wcur = next;
        widx++;
        if (widx >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }
    file->cluster = wcur;
    file->cluster_index = widx;

    /* Extend the chain to cover the whole request before writing data. */
    {
        uint32_t ecur = wcur;
        uint32_t eidx = widx;
        uint32_t esteps = 0;

        while (eidx < target_index)
        {
            uint32_t next;
            bool end;
            uint32_t fresh;

            if (++esteps >= vol->cluster_count)
                return FAT32_ERR_CORRUPT;

            rc = chain_next(vol, ecur, &next, &end);
            if (rc != FAT32_OK)
                return rc;

            if (!end)
            {
                /* The chain already covers this index: reuse it. */
                ecur = next;
                eidx++;
                if (eidx == pos_index)
                    wcur = ecur;
                continue;
            }

            rc = fat_alloc_cluster(vol, &fresh);
            if (rc != FAT32_OK)
            {
                if (head_new)
                {
                    fat_free_chain(vol, file->first_cluster);
                    file->first_cluster = 0;
                    file->cluster = 0;
                    file->cluster_index = 0;
                }
                else if (first_new != 0)
                {
                    fat_free_chain(vol, first_new);
                    fat_set_entry(vol, prev_link, FAT32_EOC);
                }
                return rc;
            }

            if (first_new == 0)
            {
                first_new = fresh;
                prev_link = ecur;
            }

            rc = fat_set_entry(vol, ecur, fresh);
            if (rc != FAT32_OK)
            {
                fat_free_chain(vol, fresh);
                if (head_new)
                {
                    fat_free_chain(vol, file->first_cluster);
                    file->first_cluster = 0;
                    file->cluster = 0;
                    file->cluster_index = 0;
                }
                else if (first_new != 0)
                {
                    fat_free_chain(vol, first_new);
                    fat_set_entry(vol, prev_link, FAT32_EOC);
                }
                return rc;
            }

            ecur = fresh;
            eidx++;
            if (eidx == pos_index)
                wcur = ecur;
        }
    }
    file->cluster = wcur;
    widx = pos_index;

    /* Copy the data. */
    while (written < len)
    {
        const uint32_t within = pos % vol->cluster_bytes;
        size_t chunk = (size_t)(vol->cluster_bytes - within);
        uint64_t off;

        if (chunk > len - written)
            chunk = len - written;

        rc = cluster_offset(vol, wcur, &off);
        if (rc != FAT32_OK)
            break;
        rc = vol_write(vol, off + within, src + written, chunk);
        if (rc != FAT32_OK)
            break;

        pos += (uint32_t)chunk;
        written += chunk;

        if (written < len)
        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, wcur, &next, &end);
            if (rc != FAT32_OK)
                break;
            if (end)
            {
                rc = FAT32_ERR_CORRUPT;
                break;
            }
            wcur = next;
            widx++;
            if (widx >= vol->cluster_count)
            {
                rc = FAT32_ERR_CORRUPT;
                break;
            }
        }
    }

    file->pos = pos;
    if (pos > file->size)
        file->size = pos;
    file->cluster = wcur;
    file->cluster_index = widx;
    file->entry_dirty = true;

    {
        int flush = fat32_flush_entry(file);

        if (rc == FAT32_OK)
            rc = flush;
    }

    *done = written;
    return op_end(vol, rc);
}

/* ------------------------------------------------------------------ */
/* Truncate / unlink                                                   */
/* ------------------------------------------------------------------ */

int fat32_truncate(fat32_volume_t *vol, fat32_dir_entry_t *entry)
{
    uint32_t cluster;
    uint32_t off;
    uint8_t raw[32];
    uint64_t base;
    int rc;

    if (!vol || !entry)
        return FAT32_ERR_INVALID;
    if (entry->attributes & 0x10)
        return FAT32_ERR_IS_DIR;
    if (entry->dir_cluster < 2 || entry->dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;
    if (entry->entry_offset % 32 != 0)
        return FAT32_ERR_INVALID;

    rc = op_begin(vol);
    if (rc != FAT32_OK)
        return rc;

    if (entry->first_cluster != 0)
    {
        rc = fat_free_chain(vol, entry->first_cluster);
        if (rc != FAT32_OK)
            return rc;
    }

    rc = dir_locate(vol, entry->dir_cluster, entry->entry_offset, &cluster,
                    &off);
    if (rc != FAT32_OK)
        return rc;
    rc = cluster_offset(vol, cluster, &base);
    if (rc != FAT32_OK)
        return rc;
    rc = vol_read(vol, base + off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;

    put16(raw + 20, 0);
    put16(raw + 26, 0);
    put32(raw + 28, 0);
    rc = vol_write(vol, base + off, raw, sizeof(raw));
    if (rc != FAT32_OK)
        return rc;

    entry->first_cluster = 0;
    entry->size = 0;

    return op_end(vol, FAT32_OK);
}

typedef struct delete_run {
    uint32_t cluster;
    uint32_t off;
    uint8_t checksum;
} delete_run_t;

/*
 * Mark a short entry and the contiguous LFN entries that belong to it as
 * deleted (0xE5).  The directory is scanned forward so the LFN run is
 * known without walking the chain backwards.
 */
static int dir_delete_entry(fat32_volume_t *vol, uint32_t dir_cluster,
                            uint32_t target)
{
    delete_run_t run[20];
    uint32_t run_count = 0;
    uint32_t cluster = dir_cluster;
    uint32_t steps = 0;
    uint32_t linear = 0;

    for (;;)
    {
        uint64_t base;
        int rc = cluster_offset(vol, cluster, &base);

        if (rc != FAT32_OK)
            return rc;

        for (uint32_t off = 0; off < vol->cluster_bytes; off += 32)
        {
            uint8_t raw[32];

            rc = vol_read(vol, base + off, raw, sizeof(raw));
            if (rc != FAT32_OK)
                return rc;

            if (linear == target)
            {
                const uint8_t checksum = short_checksum(raw);

                raw[0] = 0xE5;
                rc = vol_write(vol, base + off, raw, sizeof(raw));
                if (rc != FAT32_OK)
                    return rc;

                for (uint32_t i = run_count; i > 0; i--)
                {
                    uint8_t lfn[32];
                    uint64_t lfn_base;

                    if (run[i - 1].checksum != checksum)
                        break;
                    rc = cluster_offset(vol, run[i - 1].cluster, &lfn_base);
                    if (rc != FAT32_OK)
                        return rc;
                    rc = vol_read(vol, lfn_base + run[i - 1].off, lfn,
                                  sizeof(lfn));
                    if (rc != FAT32_OK)
                        return rc;
                    lfn[0] = 0xE5;
                    rc = vol_write(vol, lfn_base + run[i - 1].off, lfn,
                                   sizeof(lfn));
                    if (rc != FAT32_OK)
                        return rc;
                }
                return FAT32_OK;
            }

            if (raw[0] == 0x00)
                return FAT32_ERR_NOT_FOUND;
            if (raw[0] == 0xE5)
            {
                run_count = 0;
            }
            else if (raw[11] == 0x0F)
            {
                if (run_count < sizeof(run) / sizeof(run[0]))
                {
                    run[run_count].cluster = cluster;
                    run[run_count].off = off;
                    run[run_count].checksum = raw[13];
                    run_count++;
                }
            }
            else
            {
                run_count = 0;
            }

            linear += 32;
            if (linear == 0)
                return FAT32_ERR_CORRUPT; /* directory exceeds 4 GiB */
        }

        {
            uint32_t next;
            bool end;

            rc = chain_next(vol, cluster, &next, &end);
            if (rc != FAT32_OK)
                return rc;
            if (end)
                return FAT32_ERR_NOT_FOUND;
            cluster = next;
        }
        if (++steps >= vol->cluster_count)
            return FAT32_ERR_CORRUPT;
    }
}

int fat32_unlink(fat32_volume_t *vol, uint32_t dir_cluster, const char *name)
{
    fat32_dir_entry_t entry;
    int rc;

    if (!vol || !name || name[0] == '\0')
        return FAT32_ERR_INVALID;
    if (dir_cluster < 2 || dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    rc = dir_lookup(vol, dir_cluster, name, &entry);
    if (rc != FAT32_OK)
        return rc;
    if (entry.attributes & 0x10)
        return FAT32_ERR_IS_DIR;

    rc = op_begin(vol);
    if (rc != FAT32_OK)
        return rc;

    /* Unlink directory entry FIRST so an I/O error never leaves a live
     * entry pointing to freed/reallocated clusters. */
    rc = dir_delete_entry(vol, dir_cluster, entry.entry_offset);
    if (rc != FAT32_OK)
        return rc;

    if (entry.first_cluster != 0)
    {
        rc = fat_free_chain(vol, entry.first_cluster);
        if (rc != FAT32_OK)
            return rc;
    }

    return op_end(vol, FAT32_OK);
}

/* ------------------------------------------------------------------ */
/* Rename                                                              */
/* ------------------------------------------------------------------ */

/* Split an absolute volume path into its parent ("/" for a root child). */
static int split_parent(const char *path, char *parent, size_t parent_cap,
                        const char **name_out)
{
    size_t len;
    size_t slash;

    if (!path || path[0] != '/' || !parent || !name_out)
        return FAT32_ERR_INVALID;
    len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        len--;
    slash = len;
    while (slash > 0 && path[slash - 1] != '/')
        slash--;
    if (slash >= len)
        return FAT32_ERR_INVALID;
    if (slash == 0)
    {
        if (parent_cap < 2)
            return FAT32_ERR_INVALID;
        parent[0] = '/';
        parent[1] = '\0';
    }
    else
    {
        if (slash + 1 > parent_cap)
            return FAT32_ERR_INVALID;
        memcpy(parent, path, slash);
        parent[slash] = '\0';
    }
    *name_out = path + slash;
    return FAT32_OK;
}

int fat32_rename_in(fat32_volume_t *vol, uint32_t old_dir_cluster,
                    const char *old_name, uint32_t new_dir_cluster,
                    const char *new_name, fat32_dir_entry_t *new_out)
{
    fat32_dir_entry_t old;
    fat32_dir_entry_t existing;
    uint8_t old_raw[32];
    uint8_t name11[11];
    char display[13];
    uint32_t lfn_count = 0;
    uint8_t slots[21 * 32];
    uint32_t slot_count;
    uint32_t start_slot;
    uint32_t cluster;
    uint32_t off;
    uint64_t base;
    uint8_t checksum;
    const uint32_t name_len = new_name ? (uint32_t)strlen(new_name) : 0;
    int rc;

    if (!vol || !old_name || !new_name || old_name[0] == '\0' ||
        name_len == 0 || name_len > FAT32_MAX_NAME)
        return FAT32_ERR_INVALID;
    if (old_dir_cluster < 2 || old_dir_cluster >= vol->cluster_count + 2 ||
        new_dir_cluster < 2 || new_dir_cluster >= vol->cluster_count + 2)
        return FAT32_ERR_CLUSTER;

    rc = dir_lookup(vol, old_dir_cluster, old_name, &old);
    if (rc != FAT32_OK)
        return rc;
    if (old.attributes & 0x10)
        return FAT32_ERR_IS_DIR;

    rc = dir_lookup(vol, new_dir_cluster, new_name, &existing);
    if (rc == FAT32_OK)
        return FAT32_ERR_EXISTS;
    if (rc != FAT32_ERR_NOT_FOUND)
        return rc;

    /* Keep the old short entry verbatim (attributes, dates, cluster, size);
     * only its 8.3 name field is replaced. */
    rc = dir_locate(vol, old.dir_cluster, old.entry_offset, &cluster, &off);
    if (rc != FAT32_OK)
        return rc;
    rc = cluster_offset(vol, cluster, &base);
    if (rc != FAT32_OK)
        return rc;
    rc = vol_read(vol, base + off, old_raw, sizeof(old_raw));
    if (rc != FAT32_OK)
        return rc;

    rc = short_name_for(vol, new_dir_cluster, new_name, name11, display,
                        &lfn_count);
    if (rc != FAT32_OK)
        return rc;
    if (lfn_count > 20)
        return FAT32_ERR_NAME;

    checksum = short_checksum(name11);
    for (uint32_t i = 0; i < lfn_count; i++)
    {
        const uint8_t ord = (uint8_t)(lfn_count - i);

        build_lfn_entry(slots + (size_t)i * 32, ord, ord == lfn_count,
                        checksum, new_name, name_len);
    }
    memcpy(slots + (size_t)lfn_count * 32, old_raw, 32);
    memcpy(slots + (size_t)lfn_count * 32, name11, 11);
    slot_count = lfn_count + 1;

    rc = op_begin(vol);
    if (rc != FAT32_OK)
        return rc;

    rc = dir_find_run(vol, new_dir_cluster, slot_count, &start_slot);
    if (rc != FAT32_OK)
        return op_end(vol, rc);
    rc = dir_write_slots(vol, new_dir_cluster, start_slot, slots, slot_count);
    if (rc != FAT32_OK)
        return op_end(vol, rc);
    /* The data chain now has two names; drop the old one. */
    rc = dir_delete_entry(vol, old.dir_cluster, old.entry_offset);
    if (rc != FAT32_OK)
        return op_end(vol, rc);

    if (new_out)
    {
        memset(new_out, 0, sizeof(*new_out));
        memcpy(new_out->name, new_name, name_len + 1);
        memcpy(new_out->short_name, display, strlen(display) + 1);
        new_out->attributes = old.attributes;
        new_out->first_cluster = old.first_cluster;
        new_out->size = old.size;
        new_out->dir_cluster = new_dir_cluster;
        new_out->entry_offset = (start_slot + lfn_count) * 32;
    }

    return op_end(vol, FAT32_OK);
}

#define FAT32_RENAME_PATH_MAX 1024

int fat32_rename(fat32_volume_t *vol, const char *old_path,
                 const char *new_path)
{
    char parent_path[FAT32_RENAME_PATH_MAX];
    const char *new_name = 0;
    fat32_dir_entry_t old;
    fat32_dir_entry_t parent;
    int rc;

    if (!vol || !old_path || !new_path)
        return FAT32_ERR_INVALID;

    rc = fat32_lookup(vol, old_path, &old);
    if (rc != FAT32_OK)
        return rc;

    rc = split_parent(new_path, parent_path, sizeof(parent_path), &new_name);
    if (rc != FAT32_OK)
        return rc;
    rc = fat32_lookup(vol, parent_path, &parent);
    if (rc != FAT32_OK)
        return rc;
    if (!(parent.attributes & 0x10))
        return FAT32_ERR_NOT_DIR;

    return fat32_rename_in(vol, old.dir_cluster, old.name,
                           parent.first_cluster, new_name, 0);
}
