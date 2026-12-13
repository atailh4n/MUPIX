#include <kernel/fat32.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * Read-only FAT32 core.
 *
 * Everything on disk is read as bytes and assembled with explicit
 * little-endian helpers; no packed struct is cast.  I/O goes through
 * vol_read(), which bridges the block device's sector size and the BPB's
 * bytes-per-sector by reading whole device sectors into a stack bounce
 * buffer and copying the overlapping bytes.
 *
 * The driver never allocates: one stack bounce buffer (at most 4096 B) and
 * one directory-entry buffer per scan are all the temporary storage used.
 */

#define FAT32_MAX_DEVICE_SECTOR 4096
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

/*
 * Read @len bytes at @off regardless of the device's sector size.  Each
 * iteration reads one whole device sector into a stack bounce buffer and
 * copies the overlap; the device sector size is capped at 4096.
 */
static int vol_read(fat32_volume_t *vol, uint64_t off, void *buf, size_t len)
{
    uint8_t bounce[FAT32_MAX_DEVICE_SECTOR];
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

        if (chunk > len)
            chunk = len;

        if (block_read(vol->dev, lba, 1, bounce) < 0)
            return FAT32_ERR_IO;

        memcpy(out, bounce + within, chunk);
        out += chunk;
        off += chunk;
        len -= chunk;
    }

    return FAT32_OK;
}

/* Byte offset of a data cluster; rejects out-of-range cluster numbers. */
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

/* Raw 32-bit FAT entry for @cluster from the active FAT. */
static int fat_entry_raw(fat32_volume_t *vol, uint32_t cluster,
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

    *value = le32(raw) & FAT32_CLUSTER_MASK;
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

int fat32_mount(fat32_volume_t *vol, block_device_t *dev)
{
    uint8_t bpb[512];
    uint8_t fsinfo_sector[FAT32_MAX_DEVICE_SECTOR];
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
    if (fsinfo_sector_number != 0 && fsinfo_sector_number != 0xFFFF)
    {
        rc = vol_read(vol, (uint64_t)fsinfo_sector_number * bytes_per_sector,
                      fsinfo_sector, bytes_per_sector);
        if (rc == FAT32_OK &&
            le32(fsinfo_sector) == 0x41615252 &&
            le32(fsinfo_sector + 484) == 0x61417272 &&
            le32(fsinfo_sector + 508) == 0xAA550000)
        {
            const uint32_t free_count = le32(fsinfo_sector + 488);
            const uint32_t next_free = le32(fsinfo_sector + 492);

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

    if (entry.attributes & 0x10)
        return FAT32_ERR_IS_DIR;
    if (entry.first_cluster == 0 && entry.size != 0)
        return FAT32_ERR_CORRUPT;

    memset(file, 0, sizeof(*file));
    file->volume = vol;
    file->first_cluster = entry.first_cluster;
    file->size = entry.size;
    file->cluster = entry.first_cluster;
    return FAT32_OK;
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
