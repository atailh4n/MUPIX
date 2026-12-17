// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fssrv/fssrv.c - the user-space filesystem server.
 *
 * Owns a FAT32 volume: it mounts the disk behind the block server
 * (/services/block, protocol in libc/include/block_ipc.h) using the real
 * kernel FAT32 core compiled into this process (kernel/fs/fat32.c), then
 * serves VFS operations to clients over one IPC endpoint.
 *
 * USAGE: fssrv <endpoint-fd> [ready-fd]
 *
 * The shell starts it like the console and block servers: create an
 * endpoint, fork, exec fssrv with the server end.  The block server is
 * discovered by name (service_open("block")), and this server publishes its
 * own endpoint as /services/fs.
 *
 * SERVER FILE TABLE
 *   Open files are small integers indexing a fixed table (32 entries),
 *   never the server's own descriptors.  An entry keeps the on-disk short
 *   entry location, size, first cluster and the current offset; every
 *   read/write re-opens the FAT32 cursor at that offset.  The table is the
 *   file object the protocol hands out.
 *
 * The protocol and the shared-page layouts are in libc/include/fs_ipc.h.
 */
#include <blockclient.h>
#include <block_ipc.h>
#include <errno.h>
#include <fcntl.h>
#include <fs_ipc.h>
#include <kernel/block.h>
#include <kernel/fat32.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Largest object shm_create can produce (kernel SHM_MAX_SIZE): the
 * window a client capability is mapped into. */
#define FSSRV_WINDOW_MAX (1024u * 1024u)

/* Open files the server tracks. */
#define FSSRV_MAX_FILES 32

/* FAT attributes (the core documents them; only these are used here). */
#define FAT_ATTR_DIRECTORY 0x10u
#define FAT_ATTR_ARCHIVE   0x20u

typedef struct server_file {
    int used;
    uint32_t type;          /* FS_S_IFREG / FS_S_IFDIR */
    uint32_t flags;         /* open flags (access mode, O_APPEND) */
    uint32_t first_cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t attributes;
    uint32_t dir_cluster;
    uint32_t entry_offset;
    int entry_valid;        /* false for the volume root */
} server_file_t;

static fat32_volume_t g_volume;
static int g_mounted;
static block_client_t g_block;
static block_device_t g_device;
static void *g_window;      /* reserved address for client capabilities */
static server_file_t g_files[FSSRV_MAX_FILES];

/* ------------------------------------------------------------------ */
/* Block device adapter: FAT32 core -> block client                    */
/* ------------------------------------------------------------------ */

static int fsdev_read(block_device_t *dev, uint64_t lba, uint32_t count,
                      void *buf)
{
    (void)dev;
    return block_client_read(&g_block, lba, count, buf) == 0 ? 0 : -1;
}

static int fsdev_write(block_device_t *dev, uint64_t lba, uint32_t count,
                       const void *buf)
{
    (void)dev;
    return block_client_write(&g_block, lba, count, buf) == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Status mapping                                                      */
/* ------------------------------------------------------------------ */

static int map_status(int rc)
{
    switch (rc)
    {
    case FAT32_OK:
        return 0;
    case FAT32_ERR_INVALID:
        return -EINVAL;
    case FAT32_ERR_NOT_FAT32:
        return -ENODEV;
    case FAT32_ERR_IO:
        return -EIO;
    case FAT32_ERR_NOT_FOUND:
        return -ENOENT;
    case FAT32_ERR_NOT_DIR:
        return -ENOTDIR;
    case FAT32_ERR_IS_DIR:
        return -EISDIR;
    case FAT32_ERR_CORRUPT:
    case FAT32_ERR_CLUSTER:
        return -EIO;
    case FAT32_ERR_TOO_DEEP:
        return -ELOOP;
    case FAT32_ERR_NAME:
        return -ENAMETOOLONG;
    case FAT32_ERR_NO_MEMORY:
        return -ENOMEM;
    case FAT32_ERR_NO_SPACE:
        return -ENOSPC;
    case FAT32_ERR_EXISTS:
        return -EEXIST;
    default:
        return -EIO;
    }
}

/* ------------------------------------------------------------------ */
/* Shared-page window                                                  */
/* ------------------------------------------------------------------ */

/* Reserve a free window once; each received capability is mapped there
 * for the duration of one request and unmapped afterwards. */
static int reserve_window(void)
{
    void *hint = mmap(0, FSSRV_WINDOW_MAX, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, FSSRV_WINDOW_MAX) < 0)
        return -1;
    g_window = hint;
    return 0;
}

static uint8_t *map_capability(int cap)
{
    if (cap < 0 || !g_window)
        return 0;
    if (shm_map(cap, g_window, SHM_WRITABLE) < 0)
        return 0;
    return (uint8_t *)g_window;
}

static void unmap_capability(uint8_t *page)
{
    if (page)
        shm_unmap(page);
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

/*
 * Split an absolute (or root-relative) path into its parent directory path
 * and final component.  Trailing slashes are ignored.  Returns 0 or a
 * negative errno.
 */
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

/* Resolve the parent directory of @path and its final component. */
static int resolve_parent(const char *path, char *name, size_t name_cap,
                          fat32_dir_entry_t *parent)
{
    char parent_path[FS_PATH_MAX];
    int rc;

    rc = split_path(path, parent_path, sizeof(parent_path), name, name_cap);
    if (rc < 0)
        return rc;

    rc = fat32_lookup(&g_volume, parent_path, parent);
    if (rc != FAT32_OK)
        return map_status(rc);
    if (!(parent->attributes & FAT_ATTR_DIRECTORY))
        return -ENOTDIR;

    return 0;
}

/* ------------------------------------------------------------------ */
/* File table                                                          */
/* ------------------------------------------------------------------ */

static server_file_t *file_get(int fd)
{
    if (fd < 0 || fd >= FSSRV_MAX_FILES || !g_files[fd].used)
        return 0;
    return &g_files[fd];
}

static int file_alloc(void)
{
    for (int i = 0; i < FSSRV_MAX_FILES; i++)
    {
        if (!g_files[i].used)
        {
            memset(&g_files[i], 0, sizeof(g_files[i]));
            g_files[i].used = 1;
            return i;
        }
    }
    return -EMFILE;
}

static void file_from_entry(server_file_t *file,
                            const fat32_dir_entry_t *entry, uint32_t flags)
{
    file->type = (entry->attributes & FAT_ATTR_DIRECTORY) ? FS_S_IFDIR
                                                          : FS_S_IFREG;
    file->flags = flags;
    file->first_cluster = entry->first_cluster;
    file->size = entry->size;
    file->pos = 0;
    file->attributes = entry->attributes;
    file->dir_cluster = entry->dir_cluster;
    file->entry_offset = entry->entry_offset;
    file->entry_valid = 1;
}

static void entry_from_file(const server_file_t *file,
                            fat32_dir_entry_t *entry)
{
    memset(entry, 0, sizeof(*entry));
    entry->attributes = (uint8_t)file->attributes;
    entry->first_cluster = file->first_cluster;
    entry->size = file->size;
    entry->dir_cluster = file->dir_cluster;
    entry->entry_offset = file->entry_offset;
}

static void fill_stat(fs_stat_t *st, uint32_t type, uint32_t ino,
                      uint32_t size, uint32_t attributes)
{
    memset(st, 0, sizeof(*st));
    st->ino = ino;
    st->type = type;
    st->size = size;
    if (type == FS_S_IFDIR)
        st->mode = 0755u;
    else if (attributes & 0x01u) /* FAT read-only attribute */
        st->mode = 0444u;
    else
        st->mode = 0644u;
    st->nlink = 1;
}

/* ------------------------------------------------------------------ */
/* Operations                                                          */
/* ------------------------------------------------------------------ */

static int do_open(const char *path, uint32_t flags, int *out_fd)
{
    fat32_dir_entry_t entry;
    server_file_t *file;
    int fd;
    int rc;

    if (!path || path[0] == '\0')
        return -ENOENT;

    rc = fat32_lookup(&g_volume, path, &entry);
    if (rc == FAT32_ERR_NOT_FOUND && (flags & O_CREAT))
    {
        char name[FS_NAME_MAX + 1];
        fat32_dir_entry_t parent;

        rc = resolve_parent(path, name, sizeof(name), &parent);
        if (rc < 0)
            return rc;
        rc = fat32_create(&g_volume, parent.first_cluster, name,
                          FAT_ATTR_ARCHIVE, &entry);
    }
    if (rc != FAT32_OK)
        return map_status(rc);

    if ((entry.attributes & FAT_ATTR_DIRECTORY) && (flags & O_WRONLY))
        return -EISDIR;

    if (flags & O_TRUNC)
    {
        if (!(flags & O_WRONLY))
            return -EINVAL; /* truncation needs a writable open */
        if (entry.attributes & FAT_ATTR_DIRECTORY)
            return -EISDIR;
        rc = fat32_truncate(&g_volume, &entry);
        if (rc != FAT32_OK)
            return map_status(rc);
    }

    fd = file_alloc();
    if (fd < 0)
        return fd;

    file = &g_files[fd];
    file_from_entry(file, &entry, flags);
    *out_fd = fd;
    return 0;
}

/* Grow @file with zero clusters up to @target (holes read as zero). */
static int extend_file(server_file_t *file, uint32_t target)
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
        rc = fat32_open_entry(&g_volume, &entry, &cursor);
        if (rc != FAT32_OK)
            return map_status(rc);

        cursor.pos = file->size;
        rc = fat32_write(&cursor, zeros, chunk, &done);

        file->first_cluster = cursor.first_cluster;
        file->size = cursor.size;

        if (rc != FAT32_OK)
            return map_status(rc);
        if (done == 0)
            return -EIO;
    }

    return 0;
}

static int do_read(server_file_t *file, uint8_t *buf, uint32_t len)
{
    fat32_file_t cursor;
    size_t done = 0;
    int rc;

    if (file->type == FS_S_IFDIR)
        return -EISDIR;
    if ((file->flags & (O_RDONLY | O_WRONLY)) == O_WRONLY)
        return -EBADF; /* opened write-only */
    if (file->pos >= file->size || len == 0)
        return 0; /* read past EOF is a short (zero-byte) read */

    rc = fat32_open_at(&g_volume, file->first_cluster, file->size, file->pos,
                       &cursor);
    if (rc != FAT32_OK)
        return map_status(rc);

    rc = fat32_read(&cursor, buf, len, &done);
    if (rc != FAT32_OK)
        return map_status(rc);

    file->pos = cursor.pos;
    return (int)done;
}

static int do_write(server_file_t *file, const uint8_t *buf, uint32_t len)
{
    fat32_dir_entry_t entry;
    fat32_file_t cursor;
    size_t done = 0;
    int rc;

    if (file->type == FS_S_IFDIR)
        return -EISDIR;
    if (!(file->flags & O_WRONLY))
        return -EBADF; /* opened read-only */
    if (len == 0)
        return 0;

    if (file->flags & O_APPEND)
        file->pos = file->size;

    if (file->pos > file->size)
    {
        rc = extend_file(file, file->pos);
        if (rc < 0)
            return rc;
    }

    entry_from_file(file, &entry);
    rc = fat32_open_entry(&g_volume, &entry, &cursor);
    if (rc != FAT32_OK)
        return map_status(rc);

    cursor.pos = file->pos;
    rc = fat32_write(&cursor, buf, len, &done);

    file->first_cluster = cursor.first_cluster;
    file->size = cursor.size;
    file->pos = cursor.pos;

    return rc == FAT32_OK ? (int)done : map_status(rc);
}

static int do_readdir(server_file_t *file, fs_dirent_t *out)
{
    fat32_dir_entry_t entry;
    size_t len;
    int rc;

    if (file->type != FS_S_IFDIR)
        return -ENOTDIR;

    rc = fat32_readdir_in(&g_volume, file->first_cluster, file->pos, &entry);
    if (rc != FAT32_OK)
        return map_status(rc); /* -ENOENT at the end of the directory */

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

static int do_stat(const char *path, fs_stat_t *out)
{
    fat32_dir_entry_t entry;
    int rc;

    rc = fat32_lookup(&g_volume, path, &entry);
    if (rc != FAT32_OK)
        return map_status(rc);

    fill_stat(out, (entry.attributes & FAT_ATTR_DIRECTORY) ? FS_S_IFDIR
                                                          : FS_S_IFREG,
              entry.first_cluster, entry.size, entry.attributes);
    return 0;
}

static int do_create(const char *path, uint8_t attributes)
{
    char name[FS_NAME_MAX + 1];
    fat32_dir_entry_t parent;
    fat32_dir_entry_t entry;
    int rc;

    rc = resolve_parent(path, name, sizeof(name), &parent);
    if (rc < 0)
        return rc;

    rc = fat32_create(&g_volume, parent.first_cluster, name, attributes,
                      &entry);
    return map_status(rc);
}

static int do_unlink(const char *path)
{
    char name[FS_NAME_MAX + 1];
    fat32_dir_entry_t parent;
    int rc;

    rc = resolve_parent(path, name, sizeof(name), &parent);
    if (rc < 0)
        return rc;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;

    rc = fat32_unlink(&g_volume, parent.first_cluster, name);
    return map_status(rc);
}

static int do_truncate(const char *path)
{
    fat32_dir_entry_t entry;
    int rc;

    rc = fat32_lookup(&g_volume, path, &entry);
    if (rc != FAT32_OK)
        return map_status(rc);

    rc = fat32_truncate(&g_volume, &entry);
    return map_status(rc);
}

static int do_lseek(server_file_t *file, int offset, int whence)
{
    int base;

    switch (whence)
    {
    case 0: /* SEEK_SET */
        base = 0;
        break;
    case 1: /* SEEK_CUR */
        base = (int)file->pos;
        break;
    case 2: /* SEEK_END */
        base = (int)file->size;
        break;
    default:
        return -EINVAL;
    }

    {
        int64_t next = (int64_t)base + (int64_t)offset;

        if (next < 0 || next > 0x7FFFFFFF)
            return -EINVAL;
        file->pos = (uint32_t)next;
        return (int)file->pos;
    }
}

/* ------------------------------------------------------------------ */
/* Request dispatch                                                    */
/* ------------------------------------------------------------------ */

/* A path request: the shared page starts with a NUL-terminated path. */
static int path_arg(const uint8_t *buf, uintptr_t len, const char **out)
{
    if (!buf || len < 1 || len > FS_PATH_MAX || buf[len - 1] != '\0')
        return -EINVAL;
    *out = (const char *)buf;
    return 0;
}

static void handle_request(const uintptr_t msg[4], uint8_t *buf,
                           uintptr_t rep[4])
{
    const uintptr_t op = msg[FS_REQ_OP];
    const uintptr_t a0 = msg[FS_REQ_ARG0];
    const uintptr_t a1 = msg[FS_REQ_ARG1];
    const uintptr_t a2 = msg[FS_REQ_ARG2];
    server_file_t *file;
    const char *path;
    int rc = 0;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;

    if (!g_mounted)
    {
        rep[FS_REP_STATUS] = (uintptr_t)-ENODEV;
        return;
    }

    switch (op)
    {
    case FS_OP_OPEN:
    {
        int fd = -1;

        rc = path_arg(buf, a0, &path);
        if (rc == 0)
            rc = do_open(path, (uint32_t)a1, &fd);
        if (rc == 0)
            rep[FS_REP_VALUE0] = (uintptr_t)fd;
        break;
    }
    case FS_OP_READ:
    {
        file = file_get((int)a0);
        if (!file)
        {
            rc = -EBADF;
            break;
        }
        if (!buf || a1 > FS_IPC_BUF_SIZE)
        {
            rc = -EINVAL;
            break;
        }
        rc = do_read(file, buf, (uint32_t)a1);
        if (rc >= 0)
        {
            rep[FS_REP_VALUE0] = (uintptr_t)rc;
            rc = 0;
        }
        break;
    }
    case FS_OP_WRITE:
    {
        file = file_get((int)a0);
        if (!file)
        {
            rc = -EBADF;
            break;
        }
        if (!buf || a1 > FS_IPC_BUF_SIZE)
        {
            rc = -EINVAL;
            break;
        }
        rc = do_write(file, buf, (uint32_t)a1);
        if (rc >= 0)
        {
            rep[FS_REP_VALUE0] = (uintptr_t)rc;
            rc = 0;
        }
        break;
    }
    case FS_OP_CLOSE:
    {
        file = file_get((int)a0);
        if (!file)
        {
            rc = -EBADF;
            break;
        }
        file->used = 0;
        break;
    }
    case FS_OP_READDIR:
    {
        fs_dirent_t *out = (fs_dirent_t *)buf;

        file = file_get((int)a0);
        if (!file)
        {
            rc = -EBADF;
            break;
        }
        if (!buf)
        {
            rc = -EINVAL;
            break;
        }
        rc = do_readdir(file, out);
        break;
    }
    case FS_OP_STAT:
    case FS_OP_FSTAT:
    {
        fs_stat_t st;
        fs_stat_t *out = (fs_stat_t *)buf;

        if (op == FS_OP_STAT)
        {
            rc = path_arg(buf, a0, &path);
            if (rc == 0)
                rc = do_stat(path, &st);
        }
        else
        {
            file = file_get((int)a0);
            if (!file)
                rc = -EBADF;
            else
            {
                fill_stat(&st, file->type, file->first_cluster, file->size,
                          file->attributes);
                rc = 0;
            }
        }
        if (rc == 0)
        {
            if (!buf)
                rc = -EINVAL;
            else
                memcpy(out, &st, sizeof(st));
        }
        break;
    }
    case FS_OP_CREATE:
    case FS_OP_MKDIR:
    {
        rc = path_arg(buf, a0, &path);
        if (rc == 0)
            rc = do_create(path, op == FS_OP_MKDIR ? FAT_ATTR_DIRECTORY
                                                  : FAT_ATTR_ARCHIVE);
        break;
    }
    case FS_OP_UNLINK:
    {
        rc = path_arg(buf, a0, &path);
        if (rc == 0)
            rc = do_unlink(path);
        break;
    }
    case FS_OP_TRUNCATE:
    {
        rc = path_arg(buf, a0, &path);
        if (rc == 0)
            rc = do_truncate(path);
        break;
    }
    case FS_OP_LSEEK:
    {
        file = file_get((int)a0);
        if (!file)
        {
            rc = -EBADF;
            break;
        }
        rc = do_lseek(file, (int)(intptr_t)a1, (int)a2);
        if (rc >= 0)
        {
            rep[FS_REP_VALUE0] = (uintptr_t)rc;
            rc = 0;
        }
        break;
    }
    default:
        rc = -EINVAL;
        break;
    }

    rep[FS_REP_STATUS] = (uintptr_t)rc;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

static int mount_volume(void)
{
    int rc;

    if (block_client_init_service(&g_block) < 0)
    {
        /*
         * ENODEV means the server answered but owns no block device:
         * a diskless boot, not a missing server.  Anything else is the
         * server itself being unreachable.
         */
        if (errno == ENODEV)
            printf("fssrv: block server has no block device; serving errors\n");
        else
            printf("fssrv: no block server (errno %d); serving errors\n", errno);
        return -1;
    }

    memset(&g_device, 0, sizeof(g_device));
    g_device.name = "rda";
    g_device.sector_size = g_block.sector_size;
    g_device.sector_count = g_block.sector_count;
    g_device.read = fsdev_read;
    g_device.write = fsdev_write;
    g_device.driver_data = &g_block;

    rc = fat32_mount(&g_volume, &g_device);
    if (rc != FAT32_OK)
    {
        printf("fssrv: FAT32 mount failed (%d); serving errors\n", rc);
        return -1;
    }

    printf("fssrv: FAT32 mounted (%d-byte sectors, %d clusters)\n",
           (int)g_volume.bytes_per_sector, (int)g_volume.cluster_count);
    return 0;
}

int main(int argc, char **argv)
{
    int ep;
    int ready_fd = -1;

    if (argc < 2)
    {
        write(2, "fssrv: usage: fssrv <endpoint-fd> [ready-fd]\n", 45);
        return 1;
    }

    ep = parse_fd(argv[1]);
    ready_fd = argc > 2 ? parse_fd(argv[2]) : -1;
    if (ep < 0 || (argc > 2 && ready_fd < 0))
    {
        write(2, "fssrv: bad endpoint fd\n", 23);
        return 1;
    }

    g_mounted = mount_volume() == 0;

    if (reserve_window() < 0)
    {
        printf("fssrv: cannot reserve the shared-page window\n");
        return 1;
    }

    /*
     * Name the endpoint for clients: /services/fs.  A failure (non-root,
     * name already taken) is reported but the server keeps serving the
     * descriptor it was started with.
     */
    if (object_publish(ep, "fs") < 0)
        printf("fssrv: cannot publish /services/fs (errno %d)\n", errno);

    /*
     * Mount decided (or failed cleanly) and the endpoint loop starts:
     * tell the shell, so it does not hand fstest an unserved endpoint.
     * A failed mount is still a live server (it answers -ENODEV).
     */
    if (ready_fd >= 0)
    {
        const char ready = 'R';

        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    for (;;)
    {
        uintptr_t msg[4];
        uintptr_t rep[4] = { 0, 0, 0, 0 };
        uint8_t *buf = 0;
        int cap = -1;

        /* The endpoint is the only way a client reaches us; losing it
         * means the shell (and every client) is gone, so stop. */
        if (recv(ep, msg, &cap) < 0)
            return 1;

        if (cap >= 0)
            buf = map_capability(cap);

        handle_request(msg, buf, rep);

        unmap_capability(buf);
        if (cap >= 0)
            close(cap);

        if (send(ep, rep[0], rep[1], rep[2], rep[3], -1) < 0)
            return 1;
    }
}
