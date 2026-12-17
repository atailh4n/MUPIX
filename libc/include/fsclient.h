/* SPDX-License-Identifier: GPL-2.0-only */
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
 * Client library for the user-space filesystem server (fs_ipc.h).
 *
 * fs_client_t owns the connection state: the server endpoint descriptor
 * and the one shared page every request reuses.  A client is not
 * thread-safe; one client per process/endpoint is the intended use.
 *
 * The fds returned by fs_client_open() belong to the SERVER's file table,
 * not to the caller's descriptor table: pass them back to fs_client_*
 * calls and never to read()/close().  On failure the wrappers return -1
 * and set errno, like the libc.
 */
typedef struct fs_client {
    int ep;      /* filesystem-server endpoint descriptor */
    int buf_fd;  /* shared page handle sent with each request */
    uint8_t *page; /* the same page, mapped */
} fs_client_t;

/* Connect to the server on @ep and allocate the shared page (0 or -1). */
int fs_client_init(fs_client_t *client, int ep);

/* Unmap and release the shared page.  The endpoint descriptor is not ours. */
void fs_client_destroy(fs_client_t *client);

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
 * Convenience wrappers over one process-wide client, initialised on first
 * use by discovering the filesystem server under /services/fs.  The endpoint
 * descriptor is kept for the process lifetime (there is nothing to inherit
 * from the shell any more).  Same return conventions.
 */
int fs_available(void);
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
