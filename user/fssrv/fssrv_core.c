// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fssrv/fssrv_core.c - Portable userspace FAT32 filesystem server core.
 */
#include "fssrv_core.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#define FAT_ATTR_READ_ONLY 0x01u
#define FAT_ATTR_DIRECTORY 0x10u
#define FAT_ATTR_ARCHIVE   0x20u

/* ------------------------------------------------------------------ */
/* Small freestanding helpers                                          */
/* ------------------------------------------------------------------ */

/* libc has no strchr(); names are short so a scan is fine. */
static int name_has_slash(const char *name)
{
    if (!name)
        return 0;
    for (; *name; name++)
        if (*name == '/')
            return 1;
    return 0;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    if (!dst || cap == 0)
        return;
    if (src)
    {
        while (i + 1 < cap && src[i] != '\0')
        {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void append_str(char *dst, size_t cap, const char *src)
{
    size_t len = 0;

    if (!dst || !src || cap == 0)
        return;
    while (len + 1 < cap && dst[len] != '\0')
        len++;
    while (len + 1 < cap && *src != '\0')
        dst[len++] = *src++;
    dst[len] = '\0';
}

static void append_u32(char *dst, size_t cap, uint32_t val)
{
    char tmp[16];
    int n = 0;

    if (val == 0)
    {
        append_str(dst, cap, "0");
        return;
    }
    while (val > 0 && n < 15)
    {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    char rev[16];
    for (int i = 0; i < n; i++)
        rev[i] = tmp[n - 1 - i];
    rev[n] = '\0';
    append_str(dst, cap, rev);
}

static uint64_t next_secret(fssrv_state_t *st)
{
    uint64_t s = 0;

    if (st->ops && st->ops->rand64)
        s = st->ops->rand64(st->ops_ctx);
    if (s == 0)
    {
        /* Deterministic fallback only if caller provides no RNG. */
        static uint64_t seq = 0x517CC1B727220A95ULL;
        seq = seq * 6364136223846793005ULL + 1442695040888963407ULL;
        s = seq ? seq : 1ULL;
    }
    return s;
}

static uint32_t next_file_gen(fssrv_state_t *st)
{
    st->next_file_gen++;
    if (st->next_file_gen == 0)
        st->next_file_gen = 1;
    return st->next_file_gen;
}

static int take_blk_err(fssrv_state_t *st)
{
    if (st->ops && st->ops->take_block_errno)
        return st->ops->take_block_errno(
            (st->cur && st->cur->backend) ? st->cur->backend : st->ops_ctx);
    return 0;
}

static int flush_blk(fssrv_state_t *st)
{
    if (st->ops && st->ops->flush)
        return st->ops->flush(
            (st->cur && st->cur->backend) ? st->cur->backend : st->ops_ctx);
    return 0;
}

static int map_fat_status(fssrv_state_t *st, int rc)
{
    const int blk_err = take_blk_err(st);

    if (rc == FAT32_OK)
        return 0;

    if (rc == FAT32_ERR_IO && blk_err < 0)
    {
        if (blk_err == -EPIPE || blk_err == -ENODEV)
            fssrv_core_detach(st);
        return blk_err;
    }

    switch (rc)
    {
    case FAT32_ERR_INVALID:   return -EINVAL;
    case FAT32_ERR_NOT_FAT32: return -ENODEV;
    case FAT32_ERR_IO:        return -EIO;
    case FAT32_ERR_NOT_FOUND: return -ENOENT;
    case FAT32_ERR_NOT_DIR:   return -ENOTDIR;
    case FAT32_ERR_IS_DIR:    return -EISDIR;
    case FAT32_ERR_CORRUPT:
    case FAT32_ERR_CLUSTER:   return -EIO;
    case FAT32_ERR_TOO_DEEP:  return -ELOOP;
    case FAT32_ERR_NAME:      return -ENAMETOOLONG;
    case FAT32_ERR_NO_MEMORY: return -ENOMEM;
    case FAT32_ERR_NO_SPACE:  return -ENOSPC;
    case FAT32_ERR_EXISTS:    return -EEXIST;
    default:                  return -EIO;
    }
}

/* ------------------------------------------------------------------ */
/* Mount path normalization & lifecycle                                */
/* ------------------------------------------------------------------ */

int fssrv_normalize_mount_path(const char *in, char *out, size_t cap)
{
    size_t i = 0;
    size_t o = 0;

    if (!in || !out || cap < 3 || in[0] != '/')
        return -EINVAL;

    while (in[i] != '\0')
    {
        while (in[i] == '/')
            i++;
        if (in[i] == '\0')
            break;

        const size_t start = i;
        while (in[i] != '\0' && in[i] != '/')
            i++;
        const size_t n = i - start;

        if ((n == 1 && in[start] == '.') ||
            (n == 2 && in[start] == '.' && in[start + 1] == '.'))
            return -EINVAL;
        if (o + 1 + n + 1 > cap)
            return -ENAMETOOLONG;

        out[o++] = '/';
        memcpy(out + o, in + start, n);
        o += n;
    }

    if (o == 0)
        return -EINVAL; /* cannot shadow "/" */

    out[o] = '\0';
    return 0;
}

int fssrv_core_init(fssrv_state_t *st, const char *mount_path,
                    const fssrv_ops_t *ops, void *ops_ctx)
{
    if (!st)
        return -EINVAL;

    memset(st, 0, sizeof(*st));
    st->ops = ops;
    st->ops_ctx = ops_ctx;

    const char *mp = (mount_path && mount_path[0]) ? mount_path : "/disk";
    const int rc = fssrv_normalize_mount_path(mp, st->mount_path,
                                              sizeof(st->mount_path));
    if (rc < 0)
        return rc;

    uint32_t sgen = (uint32_t)next_secret(st);
    if (sgen == 0)
        sgen = 1;
    st->server_gen = sgen;
    st->next_vol_id = 1;
    st->next_file_gen = 1;
    return 0;
}

fssrv_volume_t *fssrv_core_select(fssrv_state_t *st, uint32_t volume_id)
{
    if (!st)
        return NULL;
    for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES; i++)
    {
        fssrv_volume_t *v = &st->volumes[i];

        if (!v->used)
            continue;
        if (volume_id == 0 || v->id == volume_id)
            return v;
    }
    return NULL;
}

fssrv_volume_t *fssrv_core_current(fssrv_state_t *st)
{
    return st ? st->cur : NULL;
}

/* Drop one volume and the file handles that lived on it.  Volume ids are
 * never reused, so a stale token can never name the next volume. */
static void volume_release(fssrv_state_t *st, fssrv_volume_t *v)
{
    uint32_t id;

    if (!v || !v->used)
        return;
    id = v->id;
    if (v->mounted)
        fat32_cache_invalidate(&v->fat);
    if (v->backend && st->ops && st->ops->release_backend)
        st->ops->release_backend(st->ops_ctx, v->backend);
    memset(v, 0, sizeof(*v));
    for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
    {
        if (st->files[i].used && st->files[i].volume_id == id)
            memset(&st->files[i], 0, sizeof(st->files[i]));
    }
    if (st->cur == v)
        st->cur = NULL;
}

void fssrv_core_detach(fssrv_state_t *st)
{
    if (!st)
        return;
    volume_release(st, st->cur);
}

int fssrv_core_close_volume(fssrv_state_t *st, uint32_t volume_id)
{
    fssrv_volume_t *v;

    if (!st)
        return -EINVAL;
    v = fssrv_core_select(st, volume_id);
    if (!v)
        return -ENODEV;
    if (v->refcount > 1)
    {
        v->refcount--;
        return 0;
    }
    volume_release(st, v);
    return 0;
}

/* Open file handles on @id: every dup/fork reference counts. */
static uint32_t volume_open_handles(const fssrv_state_t *st, uint32_t id)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
    {
        const fssrv_file_t *f = &st->files[i];

        if (f->used && f->volume_id == id)
            n += f->refcount;
    }
    return n;
}

int fssrv_core_unmount(fssrv_state_t *st, uint32_t volume_id,
                       uint32_t *open_handles)
{
    fssrv_volume_t *v;
    uint32_t handles;

    if (open_handles)
        *open_handles = 0;
    if (!st)
        return -EINVAL;

    v = fssrv_core_select(st, volume_id);
    if (!v || !v->mounted)
        return -ENODEV;
    st->cur = v;

    /* Refuse new opens from now on, even if the unmount fails below. */
    v->unmounting = 1;
    (void)fssrv_core_sweep_dead(st);
    handles = volume_open_handles(st, v->id);
    if (open_handles)
        *open_handles = handles;
    if (handles > 0)
        return -EBUSY;

    /*
     * The caller syncs first (B13).  Detach regardless of the mount
     * reference count: UNMOUNT is the administrative last call, and every
     * token of this volume becomes invalid with it.
     */
    st->cur = v;
    volume_release(st, v);
    return 0;
}

static void describe_part(char *dst, size_t cap, const partition_t *p,
                          size_t idx)
{
    dst[0] = '\0';
    if (p->is_gpt)
    {
        append_str(dst, cap, "GPT partition ");
        append_u32(dst, cap, (uint32_t)(idx + 1));
        if (p->label[0])
        {
            append_str(dst, cap, " (");
            append_str(dst, cap, p->label);
            append_str(dst, cap, ")");
        }
    }
    else
    {
        append_str(dst, cap, "MBR partition ");
        append_u32(dst, cap, (uint32_t)(idx + 1));
    }
}

int fssrv_core_open_volume(fssrv_state_t *st, block_device_t *raw_dev,
                           uint32_t partition_index, int force_ro,
                           const mount_sec_t *sec, const char *dev,
                           void *backend, uint32_t *volume_id)
{
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    fssrv_volume_t *v = NULL;
    const char *name = dev ? dev : "";
    int rc;

    if (!st || !raw_dev || !raw_dev->read)
        return -EINVAL;

    /* Same device already open: share it (refcount, same volume id). */
    for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES; i++)
    {
        fssrv_volume_t *open = &st->volumes[i];

        if (open->used && open->mounted &&
            open->partition == partition_index &&
            strcmp(open->dev, name) == 0)
        {
            open->refcount++;
            open->backend = backend;
            st->cur = open;
            if (volume_id)
                *volume_id = open->id;
            return 0;
        }
    }

    for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES; i++)
    {
        if (!st->volumes[i].used)
        {
            v = &st->volumes[i];
            break;
        }
    }
    if (!v)
        return -ENOSPC;

    memset(v, 0, sizeof(*v));
    v->used = 1;
    v->id = st->next_vol_id++;
    if (st->next_vol_id == 0)
        st->next_vol_id = 1;
    v->refcount = 1;
    v->read_only = (force_ro || !raw_dev->write) ? 1 : 0;
    /*
     * An explicit read-write mount request on a transport that cannot
     * write is the deterministic -EROFS (plan 0.10-03 B7): no retry.
     * A request without a policy (the startup mount) keeps the silent
     * read-only fallback for compatibility.
     */
    if (sec && !force_ro && !(sec->flags & MS_RDONLY) && !raw_dev->write)
    {
        v->used = 0;
        st->cur = NULL;
        return -EROFS;
    }
    if (sec)
        v->mount_sec = *sec;
    else
        v->mount_sec = (mount_sec_t)MOUNT_SEC_INITIALIZER;
    if (v->read_only)
        v->mount_sec.flags |= MS_RDONLY;
    else
        v->mount_sec.flags &= ~(uint32_t)MS_RDONLY;
    copy_str(v->dev, sizeof(v->dev), name);
    v->partition = partition_index;
    v->backend = backend;
    st->cur = v;
    (void)take_blk_err(st);

    /* Whole-disk FAT32 (superfloppy) when partition_index == 0. */
    if (partition_index == 0 && partition_bpb_at(raw_dev, 0))
    {
        rc = fat32_mount(&v->fat, raw_dev);
        if (rc == FAT32_OK)
        {
            copy_str(v->desc, sizeof(v->desc), "superfloppy");
            v->mounted = 1;
            if (volume_id)
                *volume_id = v->id;
            return 0;
        }
        rc = map_fat_status(st, rc);
        goto fail;
    }

    rc = partition_scan(raw_dev, parts, PARTITION_MAX, &count);
    if (rc != PARTITION_OK)
    {
        const int blk_err = take_blk_err(st);

        if (rc == PARTITION_ERR_CORRUPT)
            rc = -EIO;
        else if (rc == PARTITION_ERR_IO)
            rc = blk_err < 0 ? blk_err : -EIO;
        else
            rc = -EINVAL;
        goto fail;
    }

    if (partition_index > 0)
    {
        if (partition_index > count)
        {
            rc = -ENOENT;
            goto fail;
        }
        const size_t idx = (size_t)(partition_index - 1u);

        if (!partition_bpb_at(raw_dev, parts[idx].start_lba))
        {
            rc = -ENODEV;
            goto fail;
        }
        if (partition_subdev_init(&v->part_subdev, raw_dev, &parts[idx]) !=
            PARTITION_OK)
        {
            rc = -EINVAL;
            goto fail;
        }
        if (v->read_only)
            v->part_subdev.block.write = 0;

        rc = fat32_mount(&v->fat, &v->part_subdev.block);
        if (rc != FAT32_OK)
        {
            rc = map_fat_status(st, rc);
            goto fail;
        }

        describe_part(v->desc, sizeof(v->desc), &parts[idx], idx);
        v->mounted = 1;
        if (volume_id)
            *volume_id = v->id;
        return 0;
    }

    for (size_t i = 0; i < count; i++)
    {
        if (!partition_bpb_at(raw_dev, parts[i].start_lba))
            continue;
        if (partition_subdev_init(&v->part_subdev, raw_dev, &parts[i]) !=
            PARTITION_OK)
            continue;
        if (v->read_only)
            v->part_subdev.block.write = 0;

        rc = fat32_mount(&v->fat, &v->part_subdev.block);
        if (rc == FAT32_OK)
        {
            describe_part(v->desc, sizeof(v->desc), &parts[i], i);
            v->mounted = 1;
            if (volume_id)
                *volume_id = v->id;
            return 0;
        }
    }
    rc = -ENODEV;

fail:
    /* map_fat_status() may already have detached the volume on device loss. */
    if (v->used)
        volume_release(st, v);
    return rc;
}

int fssrv_core_mount(fssrv_state_t *st, block_device_t *raw_dev,
                     uint32_t partition_index, int force_ro)
{
    return fssrv_core_open_volume(st, raw_dev, partition_index, force_ro,
                                  NULL, "startup", NULL, NULL);
}

int fssrv_core_probe(block_device_t *raw_dev, uint32_t partition_index,
                     fat32_probe_t *probe, partition_t *part_out,
                     partition_disk_t *disk_out)
{
    uint8_t sector[4096];
    partition_t parts[PARTITION_MAX];
    partition_disk_t disk;
    size_t count = 0;
    int rc;

    if (!raw_dev || !raw_dev->read || !probe)
        return -EINVAL;
    if (part_out)
        memset(part_out, 0, sizeof(*part_out));
    if (disk_out)
        memset(disk_out, 0, sizeof(*disk_out));
    memset(probe, 0, sizeof(*probe));

    if (partition_index == 0)
    {
        if (block_read(raw_dev, 0, 1, sector) < 0)
            return -EIO;
        rc = fat32_probe_bpb(sector, raw_dev->sector_size, probe);
        if (rc != FAT32_OK)
            return rc == FAT32_ERR_NOT_FAT32 ? -ENODEV : -EINVAL;
        if (part_out)
        {
            part_out->start_lba = 0;
            part_out->sector_count = raw_dev->sector_count;
        }
        return 0;
    }

    rc = partition_scan_ex(raw_dev, parts, PARTITION_MAX, &count, &disk);
    if (rc != PARTITION_OK)
        return rc == PARTITION_ERR_INVALID ? -EINVAL : -EIO;
    if (partition_index > count)
        return -ENOENT;

    const size_t idx = (size_t)(partition_index - 1u);
    if (block_read(raw_dev, parts[idx].start_lba, 1, sector) < 0)
        return -EIO;
    rc = fat32_probe_bpb(sector, raw_dev->sector_size, probe);
    if (rc != FAT32_OK)
        return rc == FAT32_ERR_NOT_FAT32 ? -ENODEV : -EINVAL;
    if (part_out)
        *part_out = parts[idx];
    if (disk_out)
        *disk_out = disk;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Holder tracking & dead-PID reclamation                              */
/* ------------------------------------------------------------------ */

static void holder_add(fssrv_file_t *f, int pid)
{
    if (pid <= 0)
        return;
    for (uint16_t i = 0; i < f->holder_count; i++)
    {
        if (f->holders[i] == pid)
            return;
    }
    if (f->holder_count < FSSRV_MAX_HOLDERS)
        f->holders[f->holder_count++] = pid;
}

uint32_t fssrv_core_sweep_dead(fssrv_state_t *st)
{
    uint32_t freed = 0;

    if (!st || !st->ops || !st->ops->pid_alive)
        return 0;

    for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
    {
        fssrv_file_t *f = &st->files[i];
        if (!f->used || f->pending_fork > 0 || f->holder_count == 0)
            continue;

        int any_alive = 0;
        for (uint16_t h = 0; h < f->holder_count; h++)
        {
            if (st->ops->pid_alive(st->ops_ctx, f->holders[h]))
            {
                any_alive = 1;
                break;
            }
        }
        if (!any_alive)
        {
            memset(f, 0, sizeof(*f));
            freed++;
        }
    }
    return freed;
}

/* ------------------------------------------------------------------ */
/* Open-file table & permissions                                       */
/* ------------------------------------------------------------------ */

static int file_lookup(fssrv_state_t *st, uint32_t file_id, uint32_t file_gen,
                       uint32_t vol_gen, uint32_t server_gen, uint64_t secret,
                       fssrv_file_t **out)
{
    if (!st->cur)
        return -ENODEV;
    if (server_gen != st->server_gen || vol_gen != st->cur->id)
        return -ENODEV;
    if (!st->cur->mounted)
        return -ENODEV;
    if (file_id >= FSSRV_MAX_FILES)
        return -EBADF;

    fssrv_file_t *f = &st->files[file_id];
    if (!f->used || f->file_gen != file_gen || f->secret != secret)
        return -EBADF;

    *out = f;
    return 0;
}

static int file_alloc(fssrv_state_t *st, uint32_t *out_id)
{
    for (int pass = 0; pass < 2; pass++)
    {
        for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
        {
            if (!st->files[i].used)
            {
                memset(&st->files[i], 0, sizeof(st->files[i]));
                st->files[i].used = 1;
                st->files[i].file_gen = next_file_gen(st);
                st->files[i].secret = next_secret(st);
                st->files[i].refcount = 1;
                *out_id = i;
                return 0;
            }
        }
        if (pass == 0)
            (void)fssrv_core_sweep_dead(st);
    }
    return -EMFILE;
}

/*
 * Synthesize the object security of a FAT32 entry.  FAT stores no owner,
 * mode or ACL; the mount record supplies all of it (Auth-A A4/K10).
 * A read-only volume or FAT read-only attribute clears the write bits.
 */
static void fat32_object_security(const fssrv_state_t *st, int is_dir,
                                  uint32_t attributes,
                                  object_security_t *out)
{
    uint16_t mode = is_dir ? st->cur->mount_sec.dir_mode : st->cur->mount_sec.file_mode;

    if (st->cur->read_only || (attributes & FAT_ATTR_READ_ONLY))
        mode = (uint16_t)(mode & (uint16_t)~0222u);

    object_security_init(out, st->cur->mount_sec.uid, st->cur->mount_sec.gid, mode);
}

/*
 * FAT32 permission policy (Auth-A A7-13/A9):
 *   - Ownership, mode and ACL come from the mount record (default
 *     root/root, files 0644, directories 0755).
 *   - Read-only volume always fails mutations with -EROFS before DAC.
 *   - The FAT read-only attribute denies writes.
 *   - The one DAC check (security_check) decides the rest against the
 *     kernel-certified peer credential of the requesting client.
 */
static int check_write_perm(const fssrv_state_t *st, const cred_t *caller,
                            uint32_t attributes)
{
    object_security_t sec;

    if (st->cur->read_only)
        return -EROFS;
    if (attributes & FAT_ATTR_READ_ONLY)
        return -EACCES;

    fat32_object_security(st, 0, attributes, &sec);

    return security_check(caller, &sec, R_WRITE, st->cur->mount_sec.flags, 0);
}

int fssrv_acl_get(const fssrv_state_t *st, uint32_t type, uint32_t attributes,
                  acl_t **out)
{
    object_security_t sec;

    if (!st || !out)
        return -EINVAL;

    /* FAT32 has no ACLs: return the three entries the mode implies (K10). */
    fat32_object_security(st, type == FS_S_IFDIR, attributes, &sec);
    return acl_from_mode(sec.mode, out);
}

int fssrv_acl_set(const fssrv_state_t *st, const acl_t *acl)
{
    (void)st;
    (void)acl;
    /* FAT32 cannot store ACLs; chmod-like changes are mode synthesis only. */
    return -ENOTSUP;
}

static void fill_stat(const fssrv_state_t *st, fs_stat_t *out, uint32_t type,
                      uint32_t ino, uint32_t size, uint32_t attributes)
{
    object_security_t sec;

    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->type = type;
    out->size = size;
    fat32_object_security(st, type == FS_S_IFDIR, attributes, &sec);
    out->mode = sec.mode;
    out->nlink = 1;
    out->uid = sec.owner_uid;
    out->gid = sec.owner_gid;
}

static void entry_from_file(const fssrv_file_t *file, fat32_dir_entry_t *entry)
{
    memset(entry, 0, sizeof(*entry));
    entry->attributes = (uint8_t)file->attributes;
    entry->first_cluster = file->first_cluster;
    entry->size = file->size;
    entry->dir_cluster = file->dir_cluster;
    entry->entry_offset = file->entry_offset;
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

static int split_path(const char *path, char *parent, size_t parent_cap,
                      char *name, size_t name_cap)
{
    size_t len;
    size_t slash;
    size_t name_len;
    size_t parent_len;

    if (!path || path[0] == '\0')
        return -ENOENT;

    len = strlen(path);
    if (len >= FS_PATH_MAX)
        return -ENAMETOOLONG;
    while (len > 1 && path[len - 1] == '/')
        len--;

    slash = len;
    while (slash > 0 && path[slash - 1] != '/')
        slash--;

    name_len = len - slash;
    if (name_len == 0)
        return -EINVAL;
    if (name_len + 1 > name_cap)
        return -ENAMETOOLONG;

    memcpy(name, path + slash, name_len);
    name[name_len] = '\0';

    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;

    parent_len = slash;
    while (parent_len > 1 && path[parent_len - 1] == '/')
        parent_len--;
    if (parent_len == 0)
    {
        if (parent_cap < 2)
            return -ENAMETOOLONG;
        parent[0] = '/';
        parent[1] = '\0';
    }
    else
    {
        if (parent_len + 1 > parent_cap)
            return -ENAMETOOLONG;
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';
    }

    return 0;
}

static int resolve_parent(fssrv_state_t *st, const char *path, char *name,
                          size_t name_cap, fat32_dir_entry_t *parent)
{
    char parent_path[FS_PATH_MAX];
    int rc;

    rc = split_path(path, parent_path, sizeof(parent_path), name, name_cap);
    if (rc < 0)
        return rc;

    rc = fat32_lookup(&st->cur->fat, parent_path, parent);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (!(parent->attributes & FAT_ATTR_DIRECTORY))
        return -ENOTDIR;

    return 0;
}

static int path_from_buf(const uint8_t *buf, uint32_t buf_size,
                         uint32_t path_len, const char **out)
{
    if (!buf || path_len < 1 || path_len > FS_PATH_MAX ||
        path_len > buf_size || buf[path_len - 1] != '\0')
        return -EINVAL;
    *out = (const char *)buf;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Operations                                                          */
/* ------------------------------------------------------------------ */

/*
 * Common tail of every open: validate the found entry against the access
 * mode, apply O_TRUNC, flush a mutation and install the open-file slot.
 * @mutated says the directory entry was already changed by the caller.
 */
static int open_entry_commit(fssrv_state_t *st, fat32_dir_entry_t *entry,
                             uint32_t flags, const cred_t *caller, int pid,
                             int entry_valid, int mutated, uint32_t *out_id,
                             fssrv_file_t **out_file)
{
    const uint32_t access = flags & (O_RDONLY | O_WRONLY);
    uint32_t id = 0;
    int rc;

    if ((entry->attributes & FAT_ATTR_DIRECTORY) &&
        ((access & O_WRONLY) || (flags & O_TRUNC)))
        return -EISDIR;

    if (access & O_WRONLY)
    {
        rc = check_write_perm(st, caller, entry->attributes);
        if (rc < 0)
            return rc;
    }

    if (flags & O_TRUNC)
    {
        if (!(access & O_WRONLY))
            return -EINVAL;
        rc = fat32_truncate(&st->cur->fat, entry);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        mutated = 1;
    }

    if (mutated)
    {
        const int frc = flush_blk(st);
        if (frc < 0)
        {
            if (frc == -EPIPE || frc == -ENODEV)
                fssrv_core_detach(st);
            return frc;
        }
    }

    rc = file_alloc(st, &id);
    if (rc < 0)
        return rc;

    fssrv_file_t *file = &st->files[id];
    file->type = (entry->attributes & FAT_ATTR_DIRECTORY) ? FS_S_IFDIR
                                                          : FS_S_IFREG;
    file->flags = flags;
    file->first_cluster = entry->first_cluster;
    file->size = entry->size;
    file->pos = 0;
    file->attributes = entry->attributes;
    file->dir_cluster = entry->dir_cluster;
    file->entry_offset = entry->entry_offset;
    file->entry_valid = entry_valid;
    file->volume_id = st->cur->id;
    holder_add(file, pid);

    *out_id = id;
    *out_file = file;
    return 0;
}

static int do_open(fssrv_state_t *st, const char *path, uint32_t raw_flags,
                   const cred_t *caller, int pid, uint32_t *out_id,
                   fssrv_file_t **out_file)
{
    fat32_dir_entry_t entry;
    uint32_t flags = raw_flags & ~FS_OPEN_WANT_TOKEN;
    uint32_t access;
    int mutated = 0;
    int rc;

    if (st->cur->unmounting)
        return -ENODEV;
    if (!path || path[0] == '\0')
        return -ENOENT;

    /* Strip fd-layer flags (O_CLOEXEC/O_NONBLOCK); default to O_RDONLY. */
    flags &= ~(uint32_t)(O_CLOEXEC | O_NONBLOCK);
    access = flags & (O_RDONLY | O_WRONLY);
    if (access == 0)
    {
        flags |= O_RDONLY;
        access = O_RDONLY;
    }

    if (st->cur->read_only &&
        ((access & O_WRONLY) || (flags & (O_CREAT | O_TRUNC))))
        return -EROFS;

    rc = fat32_lookup(&st->cur->fat, path, &entry);
    if (rc == FAT32_ERR_NOT_FOUND && (flags & O_CREAT))
    {
        char name[FS_NAME_MAX + 1];
        fat32_dir_entry_t parent;

        rc = check_write_perm(st, caller, 0);
        if (rc < 0)
            return rc;

        rc = resolve_parent(st, path, name, sizeof(name), &parent);
        if (rc < 0)
            return rc;

        rc = fat32_create(&st->cur->fat, parent.first_cluster, name,
                          FAT_ATTR_ARCHIVE, &entry);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        mutated = 1;
    }
    else if (rc != FAT32_OK)
    {
        return map_fat_status(st, rc);
    }

    return open_entry_commit(st, &entry, flags, caller, pid,
                             strcmp(path, "/") != 0, mutated, out_id,
                             out_file);
}

/*
 * openat relative to an open directory handle.  The name is one path
 * component resolved inside the directory's cluster chain, so the client
 * needs no reconstructable path.
 */
static int do_open_at(fssrv_state_t *st, fssrv_file_t *dir, const char *name,
                      uint32_t raw_flags, const cred_t *caller, int pid,
                      uint32_t *out_id, fssrv_file_t **out_file)
{
    fat32_dir_entry_t entry;
    uint32_t flags = raw_flags & ~FS_OPEN_WANT_TOKEN;
    uint32_t access;
    int mutated = 0;
    int rc;

    if (st->cur->unmounting)
        return -ENODEV;
    if (!name || name[0] == '\0')
        return -ENOENT;
    if (name_has_slash(name))
        return -EINVAL;

    flags &= ~(uint32_t)(O_CLOEXEC | O_NONBLOCK);
    access = flags & (O_RDONLY | O_WRONLY);
    if (access == 0)
    {
        flags |= O_RDONLY;
        access = O_RDONLY;
    }

    if (st->cur->read_only &&
        ((access & O_WRONLY) || (flags & (O_CREAT | O_TRUNC))))
        return -EROFS;

    rc = fat32_lookup_in(&st->cur->fat, dir->first_cluster, name, &entry);
    if (rc == FAT32_ERR_NOT_FOUND && (flags & O_CREAT))
    {
        rc = check_write_perm(st, caller, 0);
        if (rc < 0)
            return rc;
        rc = fat32_create(&st->cur->fat, dir->first_cluster, name,
                          FAT_ATTR_ARCHIVE, &entry);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        mutated = 1;
    }
    else if (rc != FAT32_OK)
    {
        return map_fat_status(st, rc);
    }

    return open_entry_commit(st, &entry, flags, caller, pid, 1, mutated,
                             out_id, out_file);
}

static int extend_file(fssrv_state_t *st, fssrv_file_t *file, uint32_t target)
{
    static const uint8_t zeros[512];

    while (file->size < target)
    {
        fat32_dir_entry_t entry;
        fat32_file_t cursor;
        uint32_t chunk = target - file->size;
        size_t done = 0;
        int rc;

        if (chunk > sizeof(zeros))
            chunk = sizeof(zeros);

        entry_from_file(file, &entry);
        rc = fat32_open_entry(&st->cur->fat, &entry, &cursor);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);

        cursor.pos = file->size;
        rc = fat32_write(&cursor, zeros, chunk, &done);

        file->first_cluster = cursor.first_cluster;
        file->size = cursor.size;

        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        if (done == 0)
            return -EIO;
    }

    return 0;
}

static int do_read(fssrv_state_t *st, fssrv_file_t *file, uint8_t *buf,
                   uint32_t len)
{
    fat32_file_t cursor;
    size_t done = 0;
    int rc;

    if (file->type == FS_S_IFDIR)
        return -EISDIR;
    if ((file->flags & (O_RDONLY | O_WRONLY)) == O_WRONLY)
        return -EBADF;
    if (file->pos >= file->size || len == 0)
        return 0;

    rc = fat32_open_at(&st->cur->fat, file->first_cluster, file->size, file->pos,
                       &cursor);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    rc = fat32_read(&cursor, buf, len, &done);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    file->pos = cursor.pos;
    return (int)done;
}

static int do_write(fssrv_state_t *st, fssrv_file_t *file, const uint8_t *buf,
                    uint32_t len)
{
    fat32_dir_entry_t entry;
    fat32_file_t cursor;
    size_t done = 0;
    int rc;

    if (st->cur->read_only)
        return -EROFS;
    if (file->type == FS_S_IFDIR)
        return -EISDIR;
    if (!(file->flags & O_WRONLY))
        return -EBADF;
    if (len == 0)
        return 0;

    if (file->flags & O_APPEND)
    {
        /*
         * Re-read the directory entry: another handle may have grown the
         * file since this one was opened.  Appending to the cached size
         * would overwrite the other writer's data (the history file of two
         * concurrent shells is the practical case).
         */
        fat32_dir_entry_t current;

        rc = fat32_entry_at(&st->cur->fat, file->dir_cluster,
                            file->entry_offset, &current);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        file->first_cluster = current.first_cluster;
        file->size = current.size;
        file->pos = file->size;
    }

    if (file->pos > file->size)
    {
        rc = extend_file(st, file, file->pos);
        if (rc < 0)
            return rc;
    }

    entry_from_file(file, &entry);
    rc = fat32_open_entry(&st->cur->fat, &entry, &cursor);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    cursor.pos = file->pos;
    rc = fat32_write(&cursor, buf, len, &done);

    file->first_cluster = cursor.first_cluster;
    file->size = cursor.size;
    file->pos = cursor.pos;

    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    const int frc = flush_blk(st);
    if (frc < 0)
    {
        if (frc == -EPIPE || frc == -ENODEV)
            fssrv_core_detach(st);
        return frc;
    }

    return (int)done;
}

static int do_readdir(fssrv_state_t *st, fssrv_file_t *file, fs_dirent_t *out)
{
    fat32_dir_entry_t entry;
    size_t len;
    int rc;

    if (file->type != FS_S_IFDIR)
        return -ENOTDIR;

    rc = fat32_readdir_in(&st->cur->fat, file->first_cluster, file->pos, &entry);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    file->pos++;

    memset(out, 0, sizeof(*out));
    out->ino = entry.first_cluster;
    out->type = (entry.attributes & FAT_ATTR_DIRECTORY) ? FS_S_IFDIR
                                                        : FS_S_IFREG;
    out->size = entry.size;
    len = strlen(entry.name);
    if (len > FS_NAME_MAX)
        len = FS_NAME_MAX;
    memcpy(out->name, entry.name, len);
    out->name[len] = '\0';
    return 0;
}

static int do_stat(fssrv_state_t *st, const char *path, fs_stat_t *out)
{
    fat32_dir_entry_t entry;
    int rc;

    rc = fat32_lookup(&st->cur->fat, path, &entry);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    fill_stat(st, out, (entry.attributes & FAT_ATTR_DIRECTORY) ? FS_S_IFDIR
                                                               : FS_S_IFREG,
              entry.first_cluster, entry.size, entry.attributes);
    return 0;
}

static int do_create(fssrv_state_t *st, const char *path, uint8_t attributes,
                     const cred_t *caller)
{
    char name[FS_NAME_MAX + 1];
    fat32_dir_entry_t parent;
    fat32_dir_entry_t entry;
    int rc;

    if (st->cur->unmounting)
        return -ENODEV;
    rc = check_write_perm(st, caller, 0);
    if (rc < 0)
        return rc;

    rc = resolve_parent(st, path, name, sizeof(name), &parent);
    if (rc < 0)
        return rc;

    rc = (attributes & FAT_ATTR_DIRECTORY)
             ? fat32_mkdir(&st->cur->fat, parent.first_cluster, name, &entry)
             : fat32_create(&st->cur->fat, parent.first_cluster, name, attributes,
                            &entry);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    const int frc = flush_blk(st);
    if (frc < 0)
    {
        if (frc == -EPIPE || frc == -ENODEV)
            fssrv_core_detach(st);
        return frc;
    }
    return 0;
}

static int file_is_open(fssrv_state_t *st, uint32_t dir_cluster,
                        uint32_t entry_offset)
{
    for (int pass = 0; pass < 2; pass++)
    {
        int busy = 0;
        for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
        {
            const fssrv_file_t *f = &st->files[i];
            if (f->used && f->entry_valid &&
                f->dir_cluster == dir_cluster &&
                f->entry_offset == entry_offset)
            {
                busy = 1;
                break;
            }
        }
        if (!busy)
            return 0;
        if (pass == 0)
            (void)fssrv_core_sweep_dead(st);
    }
    return 1;
}

static int do_unlink(fssrv_state_t *st, const char *path,
                     const cred_t *caller)
{
    char name[FS_NAME_MAX + 1];
    fat32_dir_entry_t parent;
    fat32_dir_entry_t target;
    int rc;

    rc = check_write_perm(st, caller, 0);
    if (rc < 0)
        return rc;

    rc = resolve_parent(st, path, name, sizeof(name), &parent);
    if (rc < 0)
        return rc;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;

    rc = fat32_lookup_in(&st->cur->fat, parent.first_cluster, name, &target);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (target.attributes & FAT_ATTR_DIRECTORY)
        return -EISDIR;
    if (file_is_open(st, target.dir_cluster, target.entry_offset))
        return -EBUSY;

    rc = fat32_unlink(&st->cur->fat, parent.first_cluster, name);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    const int frc = flush_blk(st);
    if (frc < 0)
    {
        if (frc == -EPIPE || frc == -ENODEV)
            fssrv_core_detach(st);
        return frc;
    }
    return 0;
}

/* Flush the volume after a mutation; detach a dead device. */
static int flush_sync(fssrv_state_t *st)
{
    const int frc = flush_blk(st);

    if (frc < 0)
    {
        if (frc == -EPIPE || frc == -ENODEV)
            fssrv_core_detach(st);
        return frc;
    }
    return 0;
}

/* unlinkat(2) relative to an open directory handle. */
static int do_unlink_at(fssrv_state_t *st, fssrv_file_t *dir,
                        const char *name, const cred_t *caller)
{
    fat32_dir_entry_t target;
    int rc;

    if (st->cur->read_only)
        return -EROFS;
    rc = check_write_perm(st, caller, 0);
    if (rc < 0)
        return rc;
    if (!name || name[0] == '\0')
        return -ENOENT;
    if (name_has_slash(name))
        return -EINVAL;

    rc = fat32_lookup_in(&st->cur->fat, dir->first_cluster, name, &target);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (target.attributes & FAT_ATTR_DIRECTORY)
        return -EISDIR;
    if (file_is_open(st, target.dir_cluster, target.entry_offset))
        return -EBUSY;

    rc = fat32_unlink(&st->cur->fat, dir->first_cluster, name);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    return flush_sync(st);
}

/* renameat(2) inside one open directory handle. */
static int do_rename_at(fssrv_state_t *st, fssrv_file_t *dir,
                        const char *old_name, const char *new_name,
                        const cred_t *caller)
{
    fat32_dir_entry_t target;
    int rc;

    if (st->cur->read_only)
        return -EROFS;
    rc = check_write_perm(st, caller, 0);
    if (rc < 0)
        return rc;
    if (!old_name || !new_name || old_name[0] == '\0' || new_name[0] == '\0')
        return -ENOENT;
    if (name_has_slash(old_name) || name_has_slash(new_name))
        return -EINVAL;

    rc = fat32_lookup_in(&st->cur->fat, dir->first_cluster, old_name, &target);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (target.attributes & FAT_ATTR_DIRECTORY)
        return -EISDIR;
    if (file_is_open(st, target.dir_cluster, target.entry_offset))
        return -EBUSY;

    rc = fat32_rename_in(&st->cur->fat, dir->first_cluster, old_name,
                         dir->first_cluster, new_name, 0);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    return flush_sync(st);
}

static int do_truncate(fssrv_state_t *st, const char *path,
                       const cred_t *caller)
{
    fat32_dir_entry_t entry;
    int rc;

    if (st->cur->read_only)
        return -EROFS;

    rc = fat32_lookup(&st->cur->fat, path, &entry);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (entry.attributes & FAT_ATTR_DIRECTORY)
        return -EISDIR;

    rc = check_write_perm(st, caller, entry.attributes);
    if (rc < 0)
        return rc;

    rc = fat32_truncate(&st->cur->fat, &entry);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);

    /* Sync any open file descriptors pointing at this directory entry. */
    for (uint32_t i = 0; i < FSSRV_MAX_FILES; i++)
    {
        fssrv_file_t *f = &st->files[i];
        if (f->used && f->entry_valid &&
            f->dir_cluster == entry.dir_cluster &&
            f->entry_offset == entry.entry_offset)
        {
            f->first_cluster = entry.first_cluster;
            f->size = entry.size;
        }
    }

    const int frc = flush_blk(st);
    if (frc < 0)
    {
        if (frc == -EPIPE || frc == -ENODEV)
            fssrv_core_detach(st);
        return frc;
    }
    return 0;
}

static int do_lseek(fssrv_file_t *file, int32_t offset, uint32_t whence)
{
    int64_t base;

    if (file->type == FS_S_IFDIR)
        return -EISDIR;

    switch (whence)
    {
    case 0: /* SEEK_SET */
        base = 0;
        break;
    case 1: /* SEEK_CUR */
        base = (int64_t)file->pos;
        break;
    case 2: /* SEEK_END */
        base = (int64_t)file->size;
        break;
    default:
        return -EINVAL;
    }

    const int64_t next = base + (int64_t)offset;
    if (next < 0 || next > 0x7FFFFFFFLL)
        return -EINVAL;

    file->pos = (uint32_t)next;
    return (int)file->pos;
}

/* ------------------------------------------------------------------ */
/* Request dispatcher                                                  */
/* ------------------------------------------------------------------ */

/* Operations whose words[2] carries a file token (vol_gen, server_gen). */
static int op_takes_volume(uint32_t op)
{
    switch (op)
    {
    case FS_OP_READ:
    case FS_OP_WRITE:
    case FS_OP_CLOSE:
    case FS_OP_DUP:
    case FS_OP_ADOPT:
    case FS_OP_FSTAT:
    case FS_OP_LSEEK:
    case FS_OP_READDIR:
    case FS_OP_OPENAT:
    case FS_OP_UNLINKAT:
    case FS_OP_RENAMEAT:
    case FS_OP_SYNC:
        return 1;
    default:
        return 0;
    }
}

void fssrv_core_handle(fssrv_state_t *st, const uint64_t req_words[4],
                       uint8_t *buf, uint32_t buf_size, const cred_t *caller,
                       fssrv_reply_t *rep)
{
    const uint32_t op = fs_v2_req_op(req_words[0]);
    const uint32_t hi0 = fs_v2_req_hi(req_words[0]);
    const uint32_t file_id = fs_v2_lo32(req_words[1]);
    const uint32_t file_gen = fs_v2_hi32(req_words[1]);
    const uint32_t vol_gen = fs_v2_lo32(req_words[2]);
    const uint32_t srv_gen = fs_v2_hi32(req_words[2]);
    const uint64_t secret = req_words[3];
    fssrv_file_t *file = 0;
    const char *path = 0;
    int rc = 0;

    memset(rep, 0, sizeof(*rep));

    /*
     * Pick the volume this request names.  File operations carry
     * (vol_gen, server_gen) in words[2]; path-based operations carry the
     * volume id in words[3] (0 = the first open volume, the historical
     * behaviour of a single-mount client).  The kernel userfs provider
     * passes volume ids for both and is the multi-volume client.
     */
    const uint32_t want_volume =
        op_takes_volume(op) ? fs_v2_lo32(req_words[2]) : (uint32_t)req_words[3];
    st->cur = fssrv_core_select(st, want_volume);

    if (op == FS_OP_CLOSE_VOLUME)
    {
        rep->status = fssrv_core_close_volume(st, fs_v2_lo32(req_words[1]));
        return;
    }

    if (op == FS_OP_UNMOUNT)
    {
        uint32_t handles = 0;

        rep->status = fssrv_core_unmount(st, fs_v2_lo32(req_words[1]),
                                         &handles);
        rep->word1 = (uint64_t)handles;
        return;
    }

    if (op == FS_OP_LIST_VOLUMES)
    {
        uint32_t max = fs_v2_lo32(req_words[1]);
        uint32_t count = 0;

        if (!buf || buf_size < sizeof(uint32_t))
        {
            rep->status = -EINVAL;
            return;
        }
        if (max == 0 || max > buf_size / sizeof(uint32_t))
            max = buf_size / sizeof(uint32_t);
        uint32_t *ids = (uint32_t *)buf;
        for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES && count < max; i++)
        {
            if (st->volumes[i].used)
                ids[count++] = st->volumes[i].id;
        }
        rep->status = 0;
        rep->word1 = count;
        return;
    }

    if (op == FS_OP_MOUNT_INFO)
    {
        const size_t mlen = strlen(st->mount_path) + 1;
        if (!buf || buf_size < mlen)
        {
            rep->status = -EINVAL;
            return;
        }
        memcpy(buf, st->mount_path, mlen);
        uint32_t mflags = 0;
        if (st->cur && st->cur->mounted)
            mflags |= FS_MOUNT_FLAG_MOUNTED;
        if (st->cur && st->cur->read_only)
            mflags |= FS_MOUNT_FLAG_RO;
        rep->status = 0;
        rep->word1 = (uint64_t)mflags;
        rep->word2 = fs_v2_pack_pair(st->cur ? st->cur->id : 0,
                                     st->server_gen);
        rep->word3 = (uint64_t)mlen;
        return;
    }

    if (!st->cur || !st->cur->mounted)
    {
        rep->status = -ENODEV;
        return;
    }

    switch (op)
    {
    case FS_OP_OPEN:
    {
        const uint32_t flags = fs_v2_lo32(req_words[1]);
        const int pid = (int)fs_v2_hi32(req_words[1]);
        uint32_t id = 0;

        rc = path_from_buf(buf, buf_size, hi0, &path);
        if (rc == 0)
            rc = do_open(st, path, flags, caller, pid, &id, &file);
        if (rc == 0)
        {
            rep->status = (int)file->type;
            rep->word1 = fs_v2_pack_pair(id, file->file_gen);
            rep->word2 = fs_v2_pack_pair(st->cur->id, st->server_gen);
            rep->word3 = file->secret;
            if (flags & FS_OPEN_WANT_TOKEN)
            {
                rep->emit_token = 1;
                rep->token.magic = FS_FD_TOKEN_MAGIC;
                rep->token.version = FS_V2_VERSION;
                rep->token.server_gen = st->server_gen;
                rep->token.vol_gen = st->cur->id;
                rep->token.file_id = id;
                rep->token.file_gen = file->file_gen;
                rep->token.flags = file->flags;
                rep->token.type = file->type;
                rep->token.secret = file->secret;
            }
            return;
        }
        break;
    }

    case FS_OP_READ:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (!buf || hi0 > FS_IPC_BUF_SIZE || hi0 > buf_size)
                rc = -EINVAL;
            else
            {
                rc = do_read(st, file, buf, hi0);
                if (rc >= 0)
                {
                    rep->word1 = (uint64_t)(uint32_t)rc;
                    rc = 0;
                }
            }
        }
        break;

    case FS_OP_WRITE:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (!buf || hi0 > FS_IPC_BUF_SIZE || hi0 > buf_size)
                rc = -EINVAL;
            else
            {
                rc = do_write(st, file, buf, hi0);
                if (rc >= 0)
                {
                    rep->word1 = (uint64_t)(uint32_t)rc;
                    rc = 0;
                }
            }
        }
        break;

    case FS_OP_CLOSE:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if ((hi0 & FS_CLOSE_FORK_ABORT) && file->pending_fork > 0)
                file->pending_fork--;
            if (file->refcount > 1)
                file->refcount--;
            else
                memset(file, 0, sizeof(*file));
        }
        break;

    case FS_OP_DUP:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (file->refcount == 0xFFFFFFFFu)
            {
                rc = -EMFILE;
            }
            else
            {
                file->refcount++;
                if (hi0 & FS_DUP_FORK)
                    file->pending_fork++;
                rep->word1 = (uint64_t)file->refcount;
            }
        }
        break;

    case FS_OP_ADOPT:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (file->pending_fork > 0)
                file->pending_fork--;
            holder_add(file, (int)hi0);
        }
        break;

    case FS_OP_READDIR:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (!buf || buf_size < sizeof(fs_dirent_t))
                rc = -EINVAL;
            else
                rc = do_readdir(st, file, (fs_dirent_t *)buf);
        }
        break;

    case FS_OP_STAT:
    {
        fs_stat_t out;
        rc = path_from_buf(buf, buf_size, hi0, &path);
        if (rc == 0)
            rc = do_stat(st, path, &out);
        if (rc == 0)
        {
            if (buf_size < sizeof(out))
                rc = -EINVAL;
            else
                memcpy(buf, &out, sizeof(out));
        }
        break;
    }

    case FS_OP_FSTAT:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            if (!buf || buf_size < sizeof(fs_stat_t))
                rc = -EINVAL;
            else
            {
                fs_stat_t out;
                fill_stat(st, &out, file->type, file->first_cluster, file->size,
                          file->attributes);
                memcpy(buf, &out, sizeof(out));
            }
        }
        break;

    case FS_OP_CREATE:
    case FS_OP_MKDIR:
    {
        rc = path_from_buf(buf, buf_size, hi0, &path);
        if (rc == 0)
            rc = do_create(st, path,
                           op == FS_OP_MKDIR ? FAT_ATTR_DIRECTORY
                                             : FAT_ATTR_ARCHIVE,
                           caller);
        break;
    }

    case FS_OP_UNLINK:
    {
        rc = path_from_buf(buf, buf_size, hi0, &path);
        if (rc == 0)
            rc = do_unlink(st, path, caller);
        break;
    }

    case FS_OP_TRUNCATE:
    {
        rc = path_from_buf(buf, buf_size, hi0, &path);
        if (rc == 0)
            rc = do_truncate(st, path, caller);
        break;
    }

    case FS_OP_LSEEK:
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
        {
            const uint32_t whence = fs_v2_req_sub(req_words[0]);
            const int32_t offset = (int32_t)hi0;
            rc = do_lseek(file, offset, whence);
            if (rc >= 0)
            {
                rep->word1 = (uint64_t)(uint32_t)rc;
                rc = 0;
            }
        }
        break;

    case FS_OP_OPENAT:
    {
        const fs_at_req_t *r = (const fs_at_req_t *)buf;
        uint32_t id = 0;

        if (!buf || buf_size < sizeof(*r) + 1)
        {
            rc = -EINVAL;
            break;
        }
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret,
                         &file);
        if (rc != 0)
            break;
        if (file->type != FS_S_IFDIR)
        {
            rc = -ENOTDIR;
            break;
        }
        if (r->path_len < 1 || r->path_len > buf_size - sizeof(*r) ||
            r->data[r->path_len - 1] != '\0')
        {
            rc = -EINVAL;
            break;
        }
        rc = do_open_at(st, file, r->data, r->flags, caller, (int)r->pid, &id,
                        &file);
        if (rc == 0)
        {
            rep->status = (int)file->type;
            rep->word1 = fs_v2_pack_pair(id, file->file_gen);
            rep->word2 = fs_v2_pack_pair(st->cur->id, st->server_gen);
            rep->word3 = file->secret;
            if (r->flags & FS_OPEN_WANT_TOKEN)
            {
                rep->emit_token = 1;
                rep->token.magic = FS_FD_TOKEN_MAGIC;
                rep->token.version = FS_V2_VERSION;
                rep->token.server_gen = st->server_gen;
                rep->token.vol_gen = st->cur->id;
                rep->token.file_id = id;
                rep->token.file_gen = file->file_gen;
                rep->token.flags = file->flags;
                rep->token.type = file->type;
                rep->token.secret = file->secret;
            }
            return;
        }
        break;
    }

    case FS_OP_UNLINKAT:
    {
        const fs_at_req_t *r = (const fs_at_req_t *)buf;

        if (!buf || buf_size < sizeof(*r) + 1)
        {
            rc = -EINVAL;
            break;
        }
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret,
                         &file);
        if (rc != 0)
            break;
        if (file->type != FS_S_IFDIR)
        {
            rc = -ENOTDIR;
            break;
        }
        if (r->old_len < 1 || r->old_len > buf_size - sizeof(*r) ||
            r->data[r->old_len - 1] != '\0')
        {
            rc = -EINVAL;
            break;
        }
        rc = do_unlink_at(st, file, r->data, caller);
        break;
    }

    case FS_OP_RENAMEAT:
    {
        const fs_at_req_t *r = (const fs_at_req_t *)buf;

        if (!buf || buf_size < sizeof(*r) + 2)
        {
            rc = -EINVAL;
            break;
        }
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret,
                         &file);
        if (rc != 0)
            break;
        if (file->type != FS_S_IFDIR)
        {
            rc = -ENOTDIR;
            break;
        }
        if (r->old_len < 1 || r->new_len < 1 ||
            r->old_len + r->new_len > buf_size - sizeof(*r) ||
            r->data[r->old_len - 1] != '\0' ||
            r->data[r->old_len + r->new_len - 1] != '\0')
        {
            rc = -EINVAL;
            break;
        }
        rc = do_rename_at(st, file, r->data, r->data + r->old_len, caller);
        break;
    }

    case FS_OP_SYNC:
        /*
         * File-token form syncs the volume behind that file; the all-zero
         * token form is the volume-wide call of the shutdown path
         * (words[2] already selected the volume).
         */
        if (file_gen == 0 && srv_gen == 0 && secret == 0)
        {
            rc = st->cur ? flush_sync(st) : -ENODEV;
            break;
        }
        rc = file_lookup(st, file_id, file_gen, vol_gen, srv_gen, secret, &file);
        if (rc == 0)
            rc = flush_sync(st);
        break;

    default:
        rc = -ENOSYS;
        break;
    }

    rep->status = rc;
}

/* ------------------------------------------------------------------ */
/* userfs protocol front end (task 02 V5)                              */
/* ------------------------------------------------------------------ */

/* Pack an open-file token: slot in the low 16 bits, generation above. */
static uint32_t ufs_file_token(const fssrv_file_t *f, uint32_t id)
{
    return (id & 0xFFFFu) | ((f->file_gen & 0xFFFFu) << 16);
}

static int ufs_file_lookup(fssrv_state_t *st, uint32_t token,
                           fssrv_file_t **out)
{
    const uint32_t id = token & 0xFFFFu;

    if (id >= FSSRV_MAX_FILES)
        return -EBADF;
    fssrv_file_t *f = &st->files[id];
    if (!f->used || (f->file_gen & 0xFFFFu) != (token >> 16))
        return -EBADF;
    *out = f;
    return 0;
}

static int ufs_path(const uint8_t *payload, uint32_t payload_len,
                    uint32_t off, uint32_t len, const char **out)
{
    if (len < 1 || off > payload_len || len > payload_len - off)
        return -EINVAL;
    if (payload[off + len - 1] != '\0')
        return -EINVAL;
    if (len > FS_PATH_MAX)
        return -ENAMETOOLONG;
    *out = (const char *)(payload + off);
    return 0;
}

static int ufs_name(const uint8_t *payload, uint32_t payload_len,
                    uint32_t off, uint32_t len, char *out, size_t cap)
{
    if (len < 1 || off > payload_len || len > payload_len - off)
        return -EINVAL;
    if (payload[off + len - 1] != '\0')
        return -EINVAL;
    if (len > cap)
        return -ENAMETOOLONG;
    if (name_has_slash((const char *)(payload + off)))
        return -EINVAL;
    memcpy(out, payload + off, len);
    return 0;
}

/* Read the next NUL-terminated string of @payload, advancing @off. */
static int ufs_next_string(const uint8_t *payload, uint32_t payload_len,
                           uint32_t *off, char *out, size_t cap)
{
    uint32_t end;
    uint32_t n;

    if (!off || *off >= payload_len)
        return -EINVAL;
    for (end = *off; end < payload_len && payload[end]; end++)
    {
    }
    if (end >= payload_len)
        return -EINVAL;
    n = end - *off;
    if (n + 1 > cap)
        return -ENAMETOOLONG;
    memcpy(out, payload + *off, n);
    out[n] = '\0';
    *off = end + 1;
    return 0;
}

/*
 * Cross-directory rename for the userfs front end: unlike do_rename_at it
 * takes two directory paths.  FAT32 lets a file move between directories of
 * the same volume; anything else is the server's -EXDEV decision point.
 */
static int ufs_do_rename(fssrv_state_t *st, const char *old_path,
                        const char *new_path, const cred_t *caller)
{
    fat32_dir_entry_t old_par;
    fat32_dir_entry_t new_par;
    fat32_dir_entry_t target;
    char old_name[FS_NAME_MAX + 1];
    char new_name[FS_NAME_MAX + 1];
    int rc;

    if (st->cur->read_only)
        return -EROFS;
    rc = check_write_perm(st, caller, 0);
    if (rc < 0)
        return rc;
    {
        char parent[FS_PATH_MAX];

        rc = split_path(old_path, parent, sizeof(parent), old_name,
                        sizeof(old_name));
        if (rc < 0)
            return rc;
        rc = fat32_lookup(&st->cur->fat, parent, &old_par);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
        rc = split_path(new_path, parent, sizeof(parent), new_name,
                        sizeof(new_name));
        if (rc < 0)
            return rc;
        rc = fat32_lookup(&st->cur->fat, parent, &new_par);
        if (rc != FAT32_OK)
            return map_fat_status(st, rc);
    }
    if (!(old_par.attributes & FAT_ATTR_DIRECTORY))
        return -ENOTDIR;

    rc = fat32_lookup_in(&st->cur->fat, old_par.first_cluster, old_name,
                         &target);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    if (file_is_open(st, target.dir_cluster, target.entry_offset))
        return -EBUSY;

    rc = fat32_rename_in(&st->cur->fat, old_par.first_cluster, old_name,
                         new_par.first_cluster, new_name, 0);
    if (rc != FAT32_OK)
        return map_fat_status(st, rc);
    return flush_sync(st);
}

void fssrv_core_handle_ufs(fssrv_state_t *st, const ufs_req_t *req,
                          const uint8_t *payload, uint32_t payload_len,
                          const cred_t *caller, ufs_rep_t *rep,
                          uint8_t *rep_payload, uint32_t rep_cap)
{
    const char *path = 0;
    char name[FS_NAME_MAX + 1];
    int rc = 0;

    if (!st || !req || !rep)
        return;
    memset(rep, 0, sizeof(*rep));
    rep->magic = UFS_REP_MAGIC;
    rep->file_id = 0xFFFFFFFFu;

    if (req->magic != UFS_MAGIC || req->version != UFS_VERSION)
    {
        rep->status = -EINVAL;
        return;
    }
    /* Volume identity: a stale mount names a retired volume. */
    st->cur = fssrv_core_select(st, req->volume_id);
    if (!st->cur || !st->cur->mounted)
    {
        rep->status = -ENODEV;
        return;
    }

    switch (req->op)
    {
    case UFS_OP_GETSEC:
    {
        fat32_dir_entry_t entry;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
        {
            rc = fat32_lookup(&st->cur->fat, path, &entry);
            if (rc == FAT32_OK)
            {
                object_security_t sec;
                const int is_dir = (entry.attributes & FAT_ATTR_DIRECTORY) != 0;

                fat32_object_security(st, is_dir, entry.attributes, &sec);
                rep->uid = sec.owner_uid;
                rep->gid = sec.owner_gid;
                rep->mode = sec.mode;
                rep->type = is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
                rep->ino = entry.first_cluster;
                rep->size = entry.size;
                rep->nlink = 1;
                {
                    acl_t *acl = sec.acl ? acl_get(sec.acl) : 0;

                    if (!acl)
                        (void)acl_from_mode(sec.mode, &acl);
                    if (acl)
                    {
                        const uint32_t n =
                            acl->n > UFS_ACL_MAX ? UFS_ACL_MAX : acl->n;

                        if (rep_cap >= n * sizeof(acl_entry_t))
                        {
                            memcpy(rep_payload, acl->e,
                                   n * sizeof(acl_entry_t));
                            rep->n_acl = n;
                            rep->data_len = n * sizeof(acl_entry_t);
                        }
                        acl_put(acl);
                    }
                }
                object_security_release(&sec);
                rc = 0;
            }
            else
            {
                rc = map_fat_status(st, rc);
            }
        }
        break;
    }

    case UFS_OP_LOOKUP:
    case UFS_OP_STAT:
    {
        fat32_dir_entry_t entry;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
        {
            rc = fat32_lookup(&st->cur->fat, path, &entry);
            if (rc == FAT32_OK)
            {
                fs_stat_t out;

                fill_stat(st, &out, (entry.attributes & FAT_ATTR_DIRECTORY)
                                        ? FS_S_IFDIR
                                        : FS_S_IFREG,
                          entry.first_cluster, entry.size, entry.attributes);
                rep->type = out.type;
                rep->ino = out.ino;
                rep->nlink = out.nlink;
                rep->mode = out.mode;
                rep->size = out.size;
                rep->uid = st->cur->mount_sec.uid;
                rep->gid = st->cur->mount_sec.gid;
                rc = 0;
            }
            else
            {
                rc = map_fat_status(st, rc);
            }
        }
        break;
    }

    case UFS_OP_CREATE:
    case UFS_OP_MKDIR:
        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
            rc = ufs_name(payload, payload_len, req->data_off, req->data_len,
                          name, sizeof(name));
        if (rc == 0)
        {
            char full[FS_PATH_MAX];

            if (path[0] != '/' ||
                strlen(path) + strlen(name) + 2 > sizeof(full))
            {
                rc = -ENAMETOOLONG;
            }
            else
            {
                full[0] = '\0';
                append_str(full, sizeof(full), path);
                if (strcmp(path, "/") != 0)
                    append_str(full, sizeof(full), "/");
                append_str(full, sizeof(full), name);
                rc = do_create(st, full,
                               req->op == UFS_OP_MKDIR ? FAT_ATTR_DIRECTORY
                                                       : FAT_ATTR_ARCHIVE,
                               caller);
                if (rc == 0)
                {
                    fat32_dir_entry_t entry;

                    if (fat32_lookup(&st->cur->fat, full, &entry) == FAT32_OK)
                    {
                        rep->type = (entry.attributes & FAT_ATTR_DIRECTORY)
                                        ? UFS_TYPE_DIR
                                        : UFS_TYPE_FILE;
                        rep->ino = entry.first_cluster;
                        rep->mode = (entry.attributes & FAT_ATTR_DIRECTORY)
                                        ? st->cur->mount_sec.dir_mode
                                        : st->cur->mount_sec.file_mode;
                    }
                }
            }
        }
        break;

    case UFS_OP_UNLINK:
        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
            rc = ufs_name(payload, payload_len, req->data_off, req->data_len,
                          name, sizeof(name));
        if (rc == 0)
        {
            char full[FS_PATH_MAX];

            rc = 0;
            if (path[0] != '/' || strlen(path) + strlen(name) + 2 >
                                     sizeof(full))
                rc = -ENAMETOOLONG;
            if (rc == 0)
            {
                full[0] = '\0';
                append_str(full, sizeof(full), path);
                if (strcmp(path, "/") != 0)
                    append_str(full, sizeof(full), "/");
                append_str(full, sizeof(full), name);
                rc = do_unlink(st, full, caller);
            }
        }
        break;

    case UFS_OP_RMDIR:
        rc = -ENOTSUP; /* FAT32 directory removal is not part of the server */
        break;

    case UFS_OP_RENAME:
    {
        const char *new_dir;
        char old_name[FS_NAME_MAX + 1];
        char new_name[FS_NAME_MAX + 1];
        char old_path[FS_PATH_MAX];
        char new_path[FS_PATH_MAX];
        uint32_t off = req->data_off;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
            rc = ufs_path(payload, payload_len, req->path2_off,
                          req->path2_len, &new_dir);
        if (rc == 0)
        {
            off = req->data_off;
            rc = ufs_next_string(payload, payload_len, &off, old_name,
                                 sizeof(old_name));
            if (rc == 0)
                rc = ufs_next_string(payload, payload_len, &off, new_name,
                                     sizeof(new_name));
        }
        if (rc == 0)
        {
            if (strlen(path) + strlen(old_name) + 2 > sizeof(old_path) ||
                strlen(new_dir) + strlen(new_name) + 2 > sizeof(new_path))
            {
                rc = -ENAMETOOLONG;
            }
            else
            {
                old_path[0] = '\0';
                append_str(old_path, sizeof(old_path), path);
                if (strcmp(path, "/") != 0)
                    append_str(old_path, sizeof(old_path), "/");
                append_str(old_path, sizeof(old_path), old_name);
                new_path[0] = '\0';
                append_str(new_path, sizeof(new_path), new_dir);
                if (strcmp(new_dir, "/") != 0)
                    append_str(new_path, sizeof(new_path), "/");
                append_str(new_path, sizeof(new_path), new_name);
                rc = ufs_do_rename(st, old_path, new_path, caller);
            }
        }
        break;
    }

    case UFS_OP_LINK:
        rc = -ENOTSUP; /* FAT32 has no hard links */
        break;

    case UFS_OP_OPEN:
    {
        uint32_t id = 0;
        fssrv_file_t *file = 0;
        uint32_t flags = 0;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
        {
            if (req->flags & UFS_O_WRONLY)
                flags |= O_WRONLY;
            if (req->flags & UFS_O_CREAT)
                flags |= O_CREAT;
            if (req->flags & UFS_O_TRUNC)
                flags |= O_TRUNC;
            if (req->flags & UFS_O_APPEND)
                flags |= O_APPEND;
            if ((req->flags & UFS_O_RDWR) == 0)
                flags |= O_RDONLY;
            rc = do_open(st, path, flags, caller, 0, &id, &file);
        }
        if (rc == 0)
        {
            rep->type = file->type;
            rep->file_id = ufs_file_token(file, id);
        }
        break;
    }

    case UFS_OP_READ:
    {
        fssrv_file_t *file = 0;

        rc = ufs_file_lookup(st, req->file_id, &file);
        if (rc == 0)
        {
            const uint32_t off =
                (uint32_t)(((uint64_t)req->offset_hi << 32) | req->offset_lo);
            uint32_t n = req->data_len;

            if (n > rep_cap)
                n = rep_cap;
            file->pos = off;
            rc = do_read(st, file, rep_payload, n);
            if (rc >= 0)
            {
                rep->data_len = (uint32_t)rc;
                rc = 0;
            }
        }
        break;
    }

    case UFS_OP_WRITE:
    {
        fssrv_file_t *file = 0;

        rc = ufs_file_lookup(st, req->file_id, &file);
        if (rc == 0)
        {
            const uint32_t off =
                (uint32_t)(((uint64_t)req->offset_hi << 32) | req->offset_lo);
            uint32_t n = req->data_len;

            if (req->data_off > payload_len ||
                n > payload_len - req->data_off)
            {
                rc = -EINVAL;
            }
            else
            {
                file->pos = off;
                rc = do_write(st, file, payload + req->data_off, n);
                if (rc >= 0)
                {
                    rep->data_len = (uint32_t)rc;
                    rc = 0;
                }
            }
        }
        break;
    }

    case UFS_OP_READDIR:
    {
        fssrv_file_t *file = 0;

        rc = ufs_file_lookup(st, req->file_id, &file);
        if (rc == 0)
        {
            fs_dirent_t ent;

            file->pos = req->offset_lo;
            rc = do_readdir(st, file, &ent);
            if (rc == 0)
            {
                const size_t n = strlen(ent.name) + 1;

                if (n > rep_cap)
                {
                    rc = -ERANGE;
                }
                else
                {
                    memcpy(rep_payload, ent.name, n);
                    rep->data_len = (uint32_t)n;
                    rep->ino = ent.ino;
                    rep->type = ent.type == FS_S_IFDIR ? UFS_TYPE_DIR
                                                      : UFS_TYPE_FILE;
                    rep->size = file->pos;
                }
            }
        }
        break;
    }

    case UFS_OP_SETATTR:
    {
        fat32_dir_entry_t entry;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
        {
            rc = fat32_lookup(&st->cur->fat, path, &entry);
            if (rc == FAT32_OK)
                rc = 0;
            else
                rc = map_fat_status(st, rc);
        }
        if (rc == 0)
        {
            if (req->flags & UFS_ATTR_SIZE)
            {
                rc = do_truncate(st, path, caller);
            }
            if (rc == 0 && (req->flags & (UFS_ATTR_MODE | UFS_ATTR_UID |
                                          UFS_ATTR_GID)))
            {
                const int is_dir =
                    (entry.attributes & FAT_ATTR_DIRECTORY) != 0;
                const uint16_t synth =
                    is_dir ? st->cur->mount_sec.dir_mode : st->cur->mount_sec.file_mode;
                const uint32_t uid =
                    (req->flags & UFS_ATTR_UID) ? req->uid
                                                : st->cur->mount_sec.uid;
                const uint32_t gid =
                    (req->flags & UFS_ATTR_GID) ? req->gid
                                                : st->cur->mount_sec.gid;

                if ((req->flags & UFS_ATTR_MODE) &&
                    (req->mode & 07777u) != synth)
                    rc = -EPERM;
                if (rc == 0 && uid != st->cur->mount_sec.uid)
                    rc = -EPERM;
                if (rc == 0 && gid != st->cur->mount_sec.gid)
                    rc = -EPERM;
            }
        }
        break;
    }

    case UFS_OP_ACL_GET:
    {
        fat32_dir_entry_t entry;

        rc = ufs_path(payload, payload_len, req->path_off, req->path_len,
                      &path);
        if (rc == 0)
        {
            rc = fat32_lookup(&st->cur->fat, path, &entry);
            if (rc == FAT32_OK)
                rc = 0;
            else
                rc = map_fat_status(st, rc);
        }
        if (rc == 0)
        {
            acl_t *acl = 0;

            rc = fssrv_acl_get(st,
                               (entry.attributes & FAT_ATTR_DIRECTORY)
                                   ? FS_S_IFDIR
                                   : FS_S_IFREG,
                               entry.attributes, &acl);
            if (rc == 0 && acl)
            {
                const uint32_t n = acl->n > UFS_ACL_MAX ? UFS_ACL_MAX
                                                       : acl->n;

                if (n * sizeof(acl_entry_t) > rep_cap)
                {
                    rc = -ERANGE;
                }
                else
                {
                    memcpy(rep_payload, acl->e, n * sizeof(acl_entry_t));
                    rep->n_acl = n;
                    rep->data_len = n * sizeof(acl_entry_t);
                }
                acl_put(acl);
            }
        }
        break;
    }

    case UFS_OP_ACL_SET:
    case UFS_OP_ACL_DELETE:
        rc = -ENOTSUP;
        break;

    case UFS_OP_RELEASE:
    {
        fssrv_file_t *file = 0;

        rc = ufs_file_lookup(st, req->file_id, &file);
        if (rc == 0)
        {
            if (file->refcount > 1)
                file->refcount--;
            else
                memset(file, 0, sizeof(*file));
        }
        break;
    }

    case UFS_OP_POLL:
        rep->flags = 0;
        rc = 0;
        break;

    case UFS_OP_CTL:
        rc = -ENOTSUP;
        break;

    default:
        rc = -ENOSYS;
        break;
    }

    rep->status = rc;
}
