// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/fsclient.h
#ifndef FSCLIENT_H
#define FSCLIENT_H

#include <stdint.h>
#include <unistd.h>

#include <fs_ipc.h>

/*
 * Client library for the user-space filesystem server (fs_ipc.h, IPC v2).
 *
 * fs_client_t owns the connection state: the server endpoint descriptor,
 * the reusable 4 KiB shared-memory transfer page, the discovered mount
 * prefix/flags, and the generation/secret table for low-level fs_* handles.
 *
 * Standard POSIX calls in <unistd.h> (open, read, write, close, lseek,
 * fstat, stat, readdir, getdents64, unlink, mkdir, chdir, getcwd, dup,
 * dup2, dup3, fcntl, fork, execve) automatically route paths under the
 * server's configured mount prefix (e.g. /data) through this
 * client using inherited MXFD kernel descriptors.
 */
#define FS_CLIENT_MAX_HANDLES 64u

typedef struct fs_client {
    int ep;                 /* filesystem-server endpoint descriptor */
    int owns_ep;            /* 1 when ep was opened via service_open() */
    int buf_fd;             /* shared page handle sent with each request */
    uint8_t *page;          /* the same page, mapped */
    uint32_t server_gen;    /* server instance generation from MOUNT_INFO */
    uint32_t vol_gen;       /* mounted volume generation from MOUNT_INFO */
    uint32_t mount_flags;   /* FS_MOUNT_FLAG_* */
    char mount_path[FS_MOUNT_PATH_MAX];
    uint8_t handle_used[FS_CLIENT_MAX_HANDLES];
    fs_fd_token_t handles[FS_CLIENT_MAX_HANDLES];
} fs_client_t;

/* Connect to the server on @ep, allocate transfer page, query mount info. */
int fs_client_init(fs_client_t *client, int ep);

/* Unmap and release the shared page (and @ep if owned). */
void fs_client_destroy(fs_client_t *client);

/* Refresh MOUNT_INFO (mount path, mounted/ro flags, vol_gen, server_gen). */
int fs_client_mount_info(fs_client_t *client);

/* Low-level explicit-client operations (paths are volume-relative). */
int fs_client_open(fs_client_t *client, const char *path, int flags);
int fs_client_read(fs_client_t *client, int fd, void *buf, uint32_t len);
int fs_client_write(fs_client_t *client, int fd, const void *buf,
                    uint32_t len);
int fs_client_close(fs_client_t *client, int fd);
int fs_client_readdir(fs_client_t *client, int fd, fs_dirent_t *out);
int fs_client_stat(fs_client_t *client, const char *path, fs_stat_t *out);
int fs_client_create(fs_client_t *client, const char *path);
int fs_client_mkdir(fs_client_t *client, const char *path);
int fs_client_unlink(fs_client_t *client, const char *path);
int fs_client_lseek(fs_client_t *client, int fd, int offset, int whence);
int fs_client_fstat(fs_client_t *client, int fd, fs_stat_t *out);
int fs_client_truncate(fs_client_t *client, const char *path);

/*
 * Volume selection (plan 0.10-03 B5).  @dev is a block service name
 * ("block", "block.vda") and @partition a 1-based partition index
 * (0 = whole device).  probe validates the FAT32 boot sector and returns
 * its identity; open mounts it (shared by refcount) and returns the
 * volume id for the userfs mount data; close drops one reference.
 */
int fs_client_probe_volume(fs_client_t *client, const char *dev,
                           uint32_t partition, fs_volume_rep_t *out);
int fs_client_open_volume(fs_client_t *client, const char *dev,
                          uint32_t partition, uint32_t uid, uint32_t gid,
                          uint32_t fmask, uint32_t dmask,
                          uint32_t mount_flags, uint32_t *volume_id);
int fs_client_close_volume(fs_client_t *client, uint32_t volume_id);

/*
 * Flush a volume (FS_OP_SYNC) and detach it (FS_OP_UNMOUNT), plan
 * 0.10-03 B21.  sync returns only after the block device acknowledged
 * BLOCK_V2_OP_FLUSH.  unmount reports the open handle count on -EBUSY and
 * makes later opens fail with -ENODEV.
 */
int fs_client_sync_volume(fs_client_t *client, uint32_t volume_id);
int fs_client_unmount(fs_client_t *client, uint32_t volume_id,
                      uint32_t *open_handles);
/* Enumerate the server's open volumes (FS_OP_LIST_VOLUMES). */
int fs_client_list_volumes(fs_client_t *client, uint32_t *ids, uint32_t max,
                           uint32_t *count_out);

/* Token-based operations (used by the POSIX libc descriptor bridge). */
int fs_client_open_token(fs_client_t *client, const char *path, int flags,
                         fs_fd_token_t *tok_out);
int fs_client_read_token(fs_client_t *client, const fs_fd_token_t *tok,
                         void *buf, uint32_t len);
int fs_client_write_token(fs_client_t *client, const fs_fd_token_t *tok,
                          const void *buf, uint32_t len);
int fs_client_close_token(fs_client_t *client, const fs_fd_token_t *tok,
                          uint32_t close_flags);
int fs_client_dup_token(fs_client_t *client, const fs_fd_token_t *tok,
                        uint32_t dup_flags);
int fs_client_adopt_token(fs_client_t *client, const fs_fd_token_t *tok,
                          int child_pid);
int fs_client_readdir_token(fs_client_t *client, const fs_fd_token_t *tok,
                            fs_dirent_t *out);
int fs_client_lseek_token(fs_client_t *client, const fs_fd_token_t *tok,
                          int offset, int whence);
int fs_client_fstat_token(fs_client_t *client, const fs_fd_token_t *tok,
                          fs_stat_t *out);

/*
 * Convenience wrappers over the process-wide default /services/fs client.
 */
int fs_available(void);
const char *fs_mount_path(void);
int fs_is_mounted(void);
int fs_is_readonly(void);
void fs_client_reset(void);

/* Disable/enable automatic libc POSIX routing to /services/fs (used by fssrv/init). */
void fs_libc_bypass(int enable);

/* POSIX bridge entry points implemented in libc/src/fsclient.c. */
int fs_libc_open(const char *path, int flags);
int fs_libc_unlink(const char *path);
int fs_libc_fsync(int fd);
int fs_libc_rename(const char *oldpath, const char *newpath);
int fs_libc_renameat(int olddirfd, const char *oldpath, int newdirfd,
                     const char *newpath);
int fs_libc_unlinkat(int dirfd, const char *path, int flags);

int fs_open(const char *path, int flags);
int fs_read(int fd, void *buf, uint32_t len);
int fs_write(int fd, const void *buf, uint32_t len);
int fs_close(int fd);
int fs_readdir(int fd, fs_dirent_t *out);
int fs_stat(const char *path, fs_stat_t *out);
int fs_create(const char *path);
int fs_mkdir(const char *path);
int fs_unlink(const char *path);
int fs_lseek(int fd, int offset, int whence);
int fs_fstat(int fd, fs_stat_t *out);
int fs_truncate(const char *path);

#endif /* FSCLIENT_H */
