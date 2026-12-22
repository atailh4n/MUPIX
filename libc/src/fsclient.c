// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/fsclient.c
#include <fsclient.h>

#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <mount.h>
#include <registry_ipc.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Userspace filesystem client (IPC v2) and POSIX libc mount/FD routing bridge.
 *
 * Raw kernel syscalls live here as __k_* helpers so libc/src/unistd.c can
 * delegate POSIX filesystem and descriptor operations through one clean layer
 * without ever recursing into itself.
 *
 * In host tests, FSCLIENT_HOST_TEST replaces the raw syscall helpers with
 * in-process mocks so the exact path normalization, mount routing, MXFD token
 * inheritance, dup/dup2/dup3/fcntl, fork/execve, getdents64, and server-crash
 * logic runs under host clang / ASan / UBSan.
 */

/*
 * 30 s: a live server can be busy for a long time on one call (freeing a
 * multi-megabyte FAT chain, a full-volume scan), while a dead server wakes
 * every waiter immediately through the endpoint, so a long deadline never
 * delays crash recovery.
 */
#define FS_V2_TIMEOUT_NS (30ULL * 1000ULL * 1000ULL * 1000ULL)
#define LIBC_FD_MAX      64
#define FS_MAX_DEPTH     32

#ifndef FSCLIENT_HOST_TEST
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e);

static inline int __k_fork(void)
{
    return (int)syscall(4, 0, 0, 0);
}
static inline int __k_execve(const char *p, char *const a[], char *const e[])
{
    return (int)syscall(6, (uintptr_t)p, (uintptr_t)a, (uintptr_t)e);
}
static inline int __k_open(const char *p, int flags)
{
    return (int)syscall(13, (uintptr_t)p, (uintptr_t)flags, 0);
}
static inline int __k_read(int fd, void *buf, int n)
{
    return (int)syscall(14, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)n);
}
static inline int __k_write(int fd, const void *buf, int n)
{
    return (int)syscall(15, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)n);
}
static inline int __k_close(int fd)
{
    return (int)syscall(16, (uintptr_t)fd, 0, 0);
}
static inline int __k_readdir(int fd, char *name, int cap)
{
    return (int)syscall(19, (uintptr_t)fd, (uintptr_t)name, (uintptr_t)cap);
}
static inline int __k_stat(const char *p, struct mupix_stat *st)
{
    return (int)syscall(20, (uintptr_t)p, (uintptr_t)st, 0);
}
static inline int __k_unlink(const char *p)
{
    return (int)syscall(21, (uintptr_t)p, 0, 0);
}
static inline int __k_mkdir(const char *p)
{
    return (int)syscall(22, (uintptr_t)p, 0, 0);
}
static inline int __k_lseek(int fd, int off, int whence)
{
    return (int)syscall(42, (uintptr_t)fd, (uintptr_t)off, (uintptr_t)whence);
}
static inline int __k_fstat(int fd, struct mupix_stat *st)
{
    return (int)syscall(43, (uintptr_t)fd, (uintptr_t)st, 0);
}
static inline int __k_dup(int fd)
{
    return (int)syscall(44, (uintptr_t)fd, 0, 0);
}
static inline int __k_dup2(int oldfd, int newfd)
{
    return (int)syscall(45, (uintptr_t)oldfd, (uintptr_t)newfd, 0);
}
static inline int __k_dup3(int oldfd, int newfd, int flags)
{
    return (int)syscall(46, (uintptr_t)oldfd, (uintptr_t)newfd,
                        (uintptr_t)flags);
}
static inline int __k_getdents64(int fd, void *buf, int len)
{
    return (int)syscall(48, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)len);
}
static inline int __k_fcntl(int fd, int cmd, int arg)
{
    return (int)syscall(49, (uintptr_t)fd, (uintptr_t)cmd, (uintptr_t)arg);
}
static inline int __k_chdir(const char *p)
{
    return (int)syscall(50, (uintptr_t)p, 0, 0);
}
static inline int __k_getcwd(char *buf, size_t size)
{
    return (int)syscall(51, (uintptr_t)buf, (uintptr_t)size, 0);
}
static inline int __k_fchdir(int fd)
{
    return (int)syscall(52, (uintptr_t)fd, 0, 0);
}
static inline int __k_openat(int dirfd, const char *p, int flags, int mode)
{
    return (int)syscall5(53, (uintptr_t)dirfd, (uintptr_t)p, (uintptr_t)flags,
                         (uintptr_t)mode, 0);
}
#else
/* Host test hooks declared by the test harness. */
int __k_fork(void);
int __k_execve(const char *p, char *const a[], char *const e[]);
int __k_open(const char *p, int flags);
int __k_read(int fd, void *buf, int n);
int __k_write(int fd, const void *buf, int n);
int __k_close(int fd);
int __k_readdir(int fd, char *name, int cap);
int __k_stat(const char *p, struct mupix_stat *st);
int __k_unlink(const char *p);
int __k_mkdir(const char *p);
int __k_lseek(int fd, int off, int whence);
int __k_fstat(int fd, struct mupix_stat *st);
int __k_dup(int fd);
int __k_dup2(int oldfd, int newfd);
int __k_dup3(int oldfd, int newfd, int flags);
int __k_getdents64(int fd, void *buf, int len);
int __k_fcntl(int fd, int cmd, int arg);
int __k_chdir(const char *p);
int __k_getcwd(char *buf, size_t size);
int __k_fchdir(int fd);
int __k_openat(int dirfd, const char *p, int flags, int mode);
#endif

/* ------------------------------------------------------------------ */
/* Shared page helper                                                  */
/* ------------------------------------------------------------------ */

static void *map_page(int fd, unsigned int flags)
{
    void *hint = mmap(0, FS_IPC_BUF_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, FS_IPC_BUF_SIZE) < 0)
        return 0;
    if (shm_map(fd, hint, flags) < 0)
        return 0;
    return hint;
}

static int starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Core IPC v2 exchange                                                */
/* ------------------------------------------------------------------ */

static int fs_call_v2(fs_client_t *client, uint64_t w0, uint64_t w1,
                      uint64_t w2, uint64_t w3, int cap_fd,
                      uint32_t cap_rights, mupix_ipc_msg_t *out)
{
    mupix_ipc_msg_t m;

    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    ipc_msg_init(&m, FS_V2_IPC_PROTO);
    m.words[0] = w0;
    m.words[1] = w1;
    m.words[2] = w2;
    m.words[3] = w3;
    m.cap_fd = cap_fd;
    m.cap_rights = cap_rights;
    m.deadline_ns = FS_V2_TIMEOUT_NS;

    if (ipc_call_v2(client->ep, &m) < 0)
        return -1;

    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
    {
        if (m.cap_fd >= 0)
            __k_close(m.cap_fd);
        /*
         * Some error replies carry data (FS_OP_UNMOUNT reports the open
         * handle count with -EBUSY); hand the envelope to the caller too.
         */
        if (out)
            *out = m;
        errno = -status;
        return -1;
    }

    if (out)
        *out = m;
    else if (m.cap_fd >= 0)
        __k_close(m.cap_fd);
    return 0;
}

static int put_path(fs_client_t *client, const char *path)
{
    size_t len;

    if (!client || !client->page || !path)
    {
        errno = EINVAL;
        return -1;
    }

    len = strlen(path) + 1;
    if (len > FS_PATH_MAX || len > FS_IPC_BUF_SIZE)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(client->page, path, len);
    return (int)len;
}

/* ------------------------------------------------------------------ */
/* Explicit fs_client_t lifecycle & mount info                         */
/* ------------------------------------------------------------------ */

int fs_client_mount_info(fs_client_t *client)
{
    mupix_ipc_msg_t rep;

    if (!client || !client->page || client->buf_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }

    if (fs_call_v2(client, fs_v2_pack_op(FS_OP_MOUNT_INFO, 0), 0, 0, 0,
                   client->buf_fd, ACCESS_READ | ACCESS_WRITE, &rep) < 0)
        return -1;

    const uint32_t mlen = (uint32_t)rep.words[3];
    if (mlen < 2 || mlen > FS_MOUNT_PATH_MAX || mlen > FS_IPC_BUF_SIZE ||
        client->page[mlen - 1] != '\0')
    {
        errno = EIO;
        return -1;
    }

    memcpy(client->mount_path, client->page, mlen);
    client->mount_flags = (uint32_t)rep.words[1];
    client->vol_gen = fs_v2_lo32(rep.words[2]);
    client->server_gen = fs_v2_hi32(rep.words[2]);
    return 0;
}

int fs_client_init(fs_client_t *client, int ep)
{
    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->owns_ep = 0;
    client->buf_fd = -1;

    client->buf_fd = shm_create(FS_IPC_BUF_SIZE);
    if (client->buf_fd < 0)
        return -1;

    client->page = map_page(client->buf_fd, SHM_WRITABLE);
    if (!client->page)
    {
        __k_close(client->buf_fd);
        client->buf_fd = -1;
        return -1;
    }

    if (fs_client_mount_info(client) < 0)
    {
        const int err = errno;
        fs_client_destroy(client);
        errno = err;
        return -1;
    }

    return 0;
}

void fs_client_destroy(fs_client_t *client)
{
    if (!client)
        return;

    if (client->page)
    {
        shm_unmap(client->page);
        client->page = 0;
    }
    if (client->buf_fd >= 0)
    {
        __k_close(client->buf_fd);
        client->buf_fd = -1;
    }
    if (client->owns_ep && client->ep >= 0)
    {
        __k_close(client->ep);
        client->ep = -1;
        client->owns_ep = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Token-based IPC v2 operations                                       */
/* ------------------------------------------------------------------ */

static int check_token_gen(const fs_client_t *client, const fs_fd_token_t *tok)
{
    if (!client || !tok)
    {
        errno = EINVAL;
        return -1;
    }
    if (tok->server_gen != client->server_gen ||
        tok->vol_gen != client->vol_gen)
    {
        errno = ENODEV;
        return -1;
    }
    return 0;
}

int fs_client_open_token(fs_client_t *client, const char *path, int flags,
                         fs_fd_token_t *tok_out)
{
    mupix_ipc_msg_t rep;
    const int len = put_path(client, path);

    if (len < 0)
        return -1;

    const uint32_t req_flags = (uint32_t)flags | FS_OPEN_WANT_TOKEN;
    const uint64_t w0 = fs_v2_pack_op(FS_OP_OPEN, (uint32_t)len);
    const uint64_t w1 = fs_v2_pack_pair(req_flags, (uint32_t)getpid());
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());

    if (fs_call_v2(client, w0, w1, w2, client->vol_gen, client->buf_fd,
                   ACCESS_READ, &rep) < 0)
        return -1;

    if (rep.cap_fd < 0)
    {
        errno = EIO;
        return -1;
    }

    if (tok_out)
    {
        memset(tok_out, 0, sizeof(*tok_out));
        tok_out->magic = FS_FD_TOKEN_MAGIC;
        tok_out->version = FS_V2_VERSION;
        tok_out->file_id = fs_v2_lo32(rep.words[1]);
        tok_out->file_gen = fs_v2_hi32(rep.words[1]);
        tok_out->vol_gen = fs_v2_lo32(rep.words[2]);
        tok_out->server_gen = fs_v2_hi32(rep.words[2]);
        tok_out->secret = rep.words[3];
        tok_out->type = (uint32_t)rep.words[0];
        tok_out->flags = (uint32_t)flags & ~(uint32_t)(O_CLOEXEC | O_NONBLOCK);
        if ((tok_out->flags & (O_RDONLY | O_WRONLY)) == 0)
            tok_out->flags |= O_RDONLY;
    }

    return rep.cap_fd;
}

int fs_client_read_token(fs_client_t *client, const fs_fd_token_t *tok,
                         void *buf, uint32_t len)
{
    uint32_t done = 0;

    if (check_token_gen(client, tok) < 0)
        return -1;
    if (!buf && len > 0)
    {
        errno = EINVAL;
        return -1;
    }

    while (done < len)
    {
        uint32_t chunk = len - done;
        mupix_ipc_msg_t rep;

        if (chunk > FS_IPC_BUF_SIZE)
            chunk = FS_IPC_BUF_SIZE;

        if (fs_call_v2(client, fs_v2_pack_op(FS_OP_READ, chunk),
                       fs_v2_pack_pair(tok->file_id, tok->file_gen),
                       fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                       tok->secret, client->buf_fd,
                       ACCESS_READ | ACCESS_WRITE, &rep) < 0)
            return done > 0 ? (int)done : -1;

        const uint32_t got = (uint32_t)rep.words[1];
        if (got > chunk)
        {
            errno = EIO;
            return done > 0 ? (int)done : -1;
        }
        if (got > 0)
            memcpy((uint8_t *)buf + done, client->page, got);

        done += got;
        if (got < chunk)
            break;
    }

    return (int)done;
}

int fs_client_write_token(fs_client_t *client, const fs_fd_token_t *tok,
                          const void *buf, uint32_t len)
{
    uint32_t done = 0;

    if (check_token_gen(client, tok) < 0)
        return -1;
    if (!buf && len > 0)
    {
        errno = EINVAL;
        return -1;
    }

    /* Never silently retry a failed write (outcome on server is uncertain). */
    while (done < len)
    {
        uint32_t chunk = len - done;
        mupix_ipc_msg_t rep;

        if (chunk > FS_IPC_BUF_SIZE)
            chunk = FS_IPC_BUF_SIZE;
        memcpy(client->page, (const uint8_t *)buf + done, chunk);

        if (fs_call_v2(client, fs_v2_pack_op(FS_OP_WRITE, chunk),
                       fs_v2_pack_pair(tok->file_id, tok->file_gen),
                       fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                       tok->secret, client->buf_fd, ACCESS_READ, &rep) < 0)
            return done > 0 ? (int)done : -1;

        const uint32_t wrote = (uint32_t)rep.words[1];
        if (wrote > chunk)
        {
            errno = EIO;
            return done > 0 ? (int)done : -1;
        }
        done += wrote;
        if (wrote < chunk)
            break;
    }

    return (int)done;
}

int fs_client_close_token(fs_client_t *client, const fs_fd_token_t *tok,
                          uint32_t close_flags)
{
    if (check_token_gen(client, tok) < 0)
        return -1;

    return fs_call_v2(client, fs_v2_pack_op(FS_OP_CLOSE, close_flags),
                      fs_v2_pack_pair(tok->file_id, tok->file_gen),
                      fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                      tok->secret, -1, IPC_RIGHTS_SAME, 0);
}

int fs_client_dup_token(fs_client_t *client, const fs_fd_token_t *tok,
                        uint32_t dup_flags)
{
    if (check_token_gen(client, tok) < 0)
        return -1;

    return fs_call_v2(client, fs_v2_pack_op(FS_OP_DUP, dup_flags),
                      fs_v2_pack_pair(tok->file_id, tok->file_gen),
                      fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                      tok->secret, -1, IPC_RIGHTS_SAME, 0);
}

int fs_client_adopt_token(fs_client_t *client, const fs_fd_token_t *tok,
                          int child_pid)
{
    if (check_token_gen(client, tok) < 0)
        return -1;

    return fs_call_v2(client, fs_v2_pack_op(FS_OP_ADOPT, (uint32_t)child_pid),
                      fs_v2_pack_pair(tok->file_id, tok->file_gen),
                      fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                      tok->secret, -1, IPC_RIGHTS_SAME, 0);
}

int fs_client_readdir_token(fs_client_t *client, const fs_fd_token_t *tok,
                            fs_dirent_t *out)
{
    if (check_token_gen(client, tok) < 0)
        return -1;
    if (!out)
    {
        errno = EINVAL;
        return -1;
    }

    if (fs_call_v2(client, fs_v2_pack_op(FS_OP_READDIR, 0),
                   fs_v2_pack_pair(tok->file_id, tok->file_gen),
                   fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                   tok->secret, client->buf_fd,
                   ACCESS_READ | ACCESS_WRITE, 0) < 0)
        return -1;

    memcpy(out, client->page, sizeof(*out));
    return 0;
}

int fs_client_lseek_token(fs_client_t *client, const fs_fd_token_t *tok,
                          int offset, int whence)
{
    mupix_ipc_msg_t rep;

    if (check_token_gen(client, tok) < 0)
        return -1;

    if (fs_call_v2(client,
                   fs_v2_pack_lseek((uint32_t)whence, (int32_t)offset),
                   fs_v2_pack_pair(tok->file_id, tok->file_gen),
                   fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                   tok->secret, -1, IPC_RIGHTS_SAME, &rep) < 0)
        return -1;

    return (int)(uint32_t)rep.words[1];
}

int fs_client_fstat_token(fs_client_t *client, const fs_fd_token_t *tok,
                          fs_stat_t *out)
{
    if (check_token_gen(client, tok) < 0)
        return -1;
    if (!out)
    {
        errno = EINVAL;
        return -1;
    }

    if (fs_call_v2(client, fs_v2_pack_op(FS_OP_FSTAT, 0),
                   fs_v2_pack_pair(tok->file_id, tok->file_gen),
                   fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                   tok->secret, client->buf_fd,
                   ACCESS_READ | ACCESS_WRITE, 0) < 0)
        return -1;

    memcpy(out, client->page, sizeof(*out));
    return 0;
}

/* ------------------------------------------------------------------ */
/* Path & legacy-index wrappers on fs_client_t                         */
/* ------------------------------------------------------------------ */

static const fs_fd_token_t *handle_tok(const fs_client_t *c, int fd)
{
    if (!c || fd < 0 || (uint32_t)fd >= FS_CLIENT_MAX_HANDLES ||
        !c->handle_used[fd])
    {
        errno = EBADF;
        return 0;
    }
    return &c->handles[fd];
}

int fs_client_open(fs_client_t *client, const char *path, int flags)
{
    mupix_ipc_msg_t rep;
    const int len = put_path(client, path);

    if (len < 0)
        return -1;

    int slot = -1;
    for (uint32_t i = 0; i < FS_CLIENT_MAX_HANDLES; i++)
    {
        if (!client->handle_used[i])
        {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0)
    {
        errno = EMFILE;
        return -1;
    }

    const uint32_t req_flags = (uint32_t)flags & ~FS_OPEN_WANT_TOKEN;
    const uint64_t w0 = fs_v2_pack_op(FS_OP_OPEN, (uint32_t)len);
    const uint64_t w1 = fs_v2_pack_pair(req_flags, (uint32_t)getpid());
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());

    if (fs_call_v2(client, w0, w1, w2, client->vol_gen, client->buf_fd,
                   ACCESS_READ, &rep) < 0)
        return -1;

    fs_fd_token_t *tok = &client->handles[slot];
    memset(tok, 0, sizeof(*tok));
    tok->magic = FS_FD_TOKEN_MAGIC;
    tok->version = FS_V2_VERSION;
    tok->file_id = fs_v2_lo32(rep.words[1]);
    tok->file_gen = fs_v2_hi32(rep.words[1]);
    tok->vol_gen = fs_v2_lo32(rep.words[2]);
    tok->server_gen = fs_v2_hi32(rep.words[2]);
    tok->secret = rep.words[3];
    tok->type = (uint32_t)rep.words[0];
    tok->flags = req_flags;
    client->handle_used[slot] = 1;
    return slot;
}

int fs_client_read(fs_client_t *client, int fd, void *buf, uint32_t len)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    return tok ? fs_client_read_token(client, tok, buf, len) : -1;
}

int fs_client_write(fs_client_t *client, int fd, const void *buf, uint32_t len)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    return tok ? fs_client_write_token(client, tok, buf, len) : -1;
}

int fs_client_close(fs_client_t *client, int fd)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    if (!tok)
        return -1;
    const int rc = fs_client_close_token(client, tok, 0);
    client->handle_used[fd] = 0;
    return rc;
}

int fs_client_readdir(fs_client_t *client, int fd, fs_dirent_t *out)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    return tok ? fs_client_readdir_token(client, tok, out) : -1;
}

int fs_client_lseek(fs_client_t *client, int fd, int offset, int whence)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    return tok ? fs_client_lseek_token(client, tok, offset, whence) : -1;
}

int fs_client_fstat(fs_client_t *client, int fd, fs_stat_t *out)
{
    const fs_fd_token_t *tok = handle_tok(client, fd);
    return tok ? fs_client_fstat_token(client, tok, out) : -1;
}

int fs_client_stat(fs_client_t *client, const char *path, fs_stat_t *out)
{
    const int len = put_path(client, path);

    if (len < 0)
        return -1;
    if (!out)
    {
        errno = EINVAL;
        return -1;
    }

    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());
    if (fs_call_v2(client, fs_v2_pack_op(FS_OP_STAT, (uint32_t)len), 0, w2,
                   client->vol_gen, client->buf_fd,
                   ACCESS_READ | ACCESS_WRITE, 0) < 0)
        return -1;

    memcpy(out, client->page, sizeof(*out));
    return 0;
}

int fs_client_create(fs_client_t *client, const char *path)
{
    const int len = put_path(client, path);
    if (len < 0)
        return -1;
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_CREATE, (uint32_t)len), 0,
                      w2, client->vol_gen, client->buf_fd, ACCESS_READ, 0);
}

int fs_client_mkdir(fs_client_t *client, const char *path)
{
    const int len = put_path(client, path);
    if (len < 0)
        return -1;
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_MKDIR, (uint32_t)len), 0,
                      w2, client->vol_gen, client->buf_fd, ACCESS_READ, 0);
}

int fs_client_unlink(fs_client_t *client, const char *path)
{
    const int len = put_path(client, path);
    if (len < 0)
        return -1;
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_UNLINK, (uint32_t)len), 0,
                      w2, client->vol_gen, client->buf_fd, ACCESS_READ, 0);
}

int fs_client_truncate(fs_client_t *client, const char *path)
{
    const int len = put_path(client, path);
    if (len < 0)
        return -1;
    const uint64_t w2 = fs_v2_pack_pair((uint32_t)getuid(), (uint32_t)getgid());
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_TRUNCATE, (uint32_t)len), 0,
                      w2, client->vol_gen, client->buf_fd, ACCESS_READ, 0);
}

/* ------------------------------------------------------------------ */
/* Volume probe / open / close (plan 0.10-03 B5)                       */
/* ------------------------------------------------------------------ */

static void volume_dev_copy(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    while (src && src[n] && n + 1 < cap)
    {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

static int volume_call(fs_client_t *client, uint32_t op,
                       const fs_volume_req_t *req, fs_volume_rep_t *out,
                       uint32_t *volume_id)
{
    mupix_ipc_msg_t rep;
    const size_t dev_len = req ? strlen(req->dev) : 0;

    if (!client || !client->page || !req || dev_len >= FS_VOL_DEV_MAX)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client->page, 0, FS_IPC_BUF_SIZE);
    memcpy(client->page, req, sizeof(*req));

    if (fs_call_v2(client, fs_v2_pack_op(op, 0), 0, 0, 0, client->buf_fd,
                   ACCESS_READ | ACCESS_WRITE, &rep) < 0)
        return -1;

    if (out)
        memcpy(out, client->page, sizeof(*out));
    if (volume_id)
        *volume_id = (uint32_t)rep.words[1];
    return 0;
}

int fs_client_probe_volume(fs_client_t *client, const char *dev,
                           uint32_t partition, fs_volume_rep_t *out)
{
    fs_volume_req_t req;

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.partition = partition;
    volume_dev_copy(req.dev, sizeof(req.dev), dev);
    return volume_call(client, FS_OP_PROBE_VOLUME, &req, out, NULL);
}

int fs_client_open_volume(fs_client_t *client, const char *dev,
                          uint32_t partition, uint32_t uid, uint32_t gid,
                          uint32_t fmask, uint32_t dmask,
                          uint32_t mount_flags, uint32_t *volume_id)
{
    fs_volume_req_t req;

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.partition = partition;
    req.flags = (mount_flags & MS_RDONLY) ? FS_VOL_F_READONLY : 0;
    req.uid = uid;
    req.gid = gid;
    req.fmask = fmask;
    req.dmask = dmask;
    req.mount_flags = mount_flags;
    volume_dev_copy(req.dev, sizeof(req.dev), dev);
    return volume_call(client, FS_OP_OPEN_VOLUME, &req, NULL, volume_id);
}

int fs_client_close_volume(fs_client_t *client, uint32_t volume_id)
{
    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_CLOSE_VOLUME, 0),
                      (uint64_t)volume_id, 0, 0, -1, 0, NULL);
}

/*
 * Flush one volume: dirty file data, FAT and directory entries have
 * already reached the block transport (write-through FAT32), and this
 * waits for the device flush acknowledgement (plan 0.10-03 B21).
 */
int fs_client_sync_volume(fs_client_t *client, uint32_t volume_id)
{
    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }
    return fs_call_v2(client, fs_v2_pack_op(FS_OP_SYNC, 0), 0,
                      (uint64_t)volume_id, 0, -1, 0, NULL);
}

/*
 * Detach a volume.  On -EBUSY @open_handles receives the number of open
 * file handles; the volume already refuses new opens at that point, and a
 * later call after the handles drain finishes the unmount.
 */
int fs_client_unmount(fs_client_t *client, uint32_t volume_id,
                      uint32_t *open_handles)
{
    mupix_ipc_msg_t rep;

    if (open_handles)
        *open_handles = 0;
    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }
    memset(&rep, 0, sizeof(rep));
    const int rc = fs_call_v2(client, fs_v2_pack_op(FS_OP_UNMOUNT, 0),
                              (uint64_t)volume_id, 0, 0, -1, 0, &rep);
    if (open_handles)
        *open_handles = (uint32_t)rep.words[1];
    return rc;
}

/*
 * Enumerate every volume this server has open (FS_OP_LIST_VOLUMES).  The
 * shutdown coordinator uses it to sync and unmount each mount without
 * guessing ids.  Returns 0 and @count_out ids, or -1 with errno.
 */
int fs_client_list_volumes(fs_client_t *client, uint32_t *ids, uint32_t max,
                           uint32_t *count_out)
{
    mupix_ipc_msg_t rep;

    if (count_out)
        *count_out = 0;
    if (!client || client->ep < 0 || !ids || max == 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (max > FS_IPC_BUF_SIZE / sizeof(uint32_t))
        max = FS_IPC_BUF_SIZE / sizeof(uint32_t);

    memset(&rep, 0, sizeof(rep));
    if (fs_call_v2(client, fs_v2_pack_op(FS_OP_LIST_VOLUMES, 0),
                   (uint64_t)max, 0, 0, client->buf_fd,
                   ACCESS_READ | ACCESS_WRITE, &rep) < 0)
        return -1;

    uint32_t count = (uint32_t)rep.words[1];
    if (count > max)
        count = max;
    memcpy(ids, client->page, count * sizeof(uint32_t));
    if (count_out)
        *count_out = count;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Process-wide default client (/services/fs)                          */
/* ------------------------------------------------------------------ */

static fs_client_t g_default_client;
static int g_default_state; /* 0 = untried, 1 = connected, -1 = absent */
static int g_bypass_routing;

void fs_libc_bypass(int enable)
{
    g_bypass_routing = enable ? 1 : 0;
}

void fs_client_reset(void)
{
    if (g_default_state == 1)
        fs_client_destroy(&g_default_client);
    g_default_state = 0;
}

static void handle_transport_loss(int err)
{
    if (err == EPIPE)
        fs_client_reset();
}

static fs_client_t *default_client_get(int allow_retry_absent)
{
    if (g_bypass_routing)
        return 0;
    if (g_default_state == -1 && !allow_retry_absent)
        return 0;
    if (g_default_state != 1)
    {
        const int ep = service_open("fs", ACCESS_IPC_CALL);
        if (ep < 0)
        {
            g_default_state = -1;
            return 0;
        }
        /* Keep client endpoint private across execve(). */
        __k_fcntl(ep, F_SETFD, FD_CLOEXEC);
        if (fs_client_init(&g_default_client, ep) == 0)
        {
            g_default_client.owns_ep = 1;
            __k_fcntl(g_default_client.buf_fd, F_SETFD, FD_CLOEXEC);
            g_default_state = 1;
        }
        else
        {
            __k_close(ep);
            g_default_state = -1;
            return 0;
        }
    }
    return &g_default_client;
}

int fs_available(void)
{
    return default_client_get(1) != 0;
}

const char *fs_mount_path(void)
{
    fs_client_t *c = default_client_get(1);
    return (c && c->mount_path[0]) ? c->mount_path : 0;
}

int fs_is_mounted(void)
{
    fs_client_t *c = default_client_get(1);
    return c && (c->mount_flags & FS_MOUNT_FLAG_MOUNTED) != 0;
}

int fs_is_readonly(void)
{
    fs_client_t *c = default_client_get(1);
    return c && (c->mount_flags & FS_MOUNT_FLAG_RO) != 0;
}

int fs_open(const char *path, int flags)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_open(c, path, flags);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_read(int fd, void *buf, uint32_t len)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_read(c, fd, buf, len);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_write(int fd, const void *buf, uint32_t len)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_write(c, fd, buf, len);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_close(int fd)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_close(c, fd);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_readdir(int fd, fs_dirent_t *out)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_readdir(c, fd, out);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_stat(const char *path, fs_stat_t *out)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_stat(c, path, out);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_create(const char *path)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_create(c, path);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_mkdir(const char *path)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_mkdir(c, path);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_unlink(const char *path)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_unlink(c, path);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_lseek(int fd, int offset, int whence)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_lseek(c, fd, offset, whence);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_fstat(int fd, fs_stat_t *out)
{
    fs_client_t *c = default_client_get(0);
    if (!c) return -1;
    const int rc = fs_client_fstat(c, fd, out);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

int fs_truncate(const char *path)
{
    fs_client_t *c = default_client_get(1);
    if (!c) return -1;
    const int rc = fs_client_truncate(c, path);
    if (rc < 0) handle_transport_loss(errno);
    return rc;
}

/* ------------------------------------------------------------------ */
/* POSIX libc FD & mount routing layer                                 */
/* ------------------------------------------------------------------ */

enum {
    FS_FD_UNPROBED = 0,
    FS_FD_KERNEL   = 1,
    FS_FD_REMOTE   = 2
};

typedef struct libc_fd_slot {
    uint8_t state;
    uint8_t is_root_dir;
    uint8_t mount_emitted;
    uint8_t has_pending_de;
    uint32_t open_flags;
    uint32_t dir_off;
    fs_fd_token_t token;
    fs_dirent_t pending_de;
} libc_fd_slot_t;

static libc_fd_slot_t g_fds[LIBC_FD_MAX];
static int g_fds_inited;
static char g_user_cwd[FS_PATH_MAX];

static void ensure_fds_inited(void)
{
    if (g_fds_inited)
        return;
    for (int i = 0; i < LIBC_FD_MAX; i++)
        g_fds[i].state = FS_FD_KERNEL;
    g_fds_inited = 1;
}

static void slot_reset_kernel(int fd)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return;
    ensure_fds_inited();
    memset(&g_fds[fd], 0, sizeof(g_fds[fd]));
    g_fds[fd].state = FS_FD_KERNEL;
}

static int parse_hex_u64(const char *s, uint64_t *out, const char **end_out)
{
    uint64_t v = 0;
    int digits = 0;

    while (*s)
    {
        uint32_t d;
        if (*s >= '0' && *s <= '9')
            d = (uint32_t)(*s - '0');
        else if (*s >= 'a' && *s <= 'f')
            d = (uint32_t)(10 + (*s - 'a'));
        else if (*s >= 'A' && *s <= 'F')
            d = (uint32_t)(10 + (*s - 'A'));
        else
            break;
        v = (v << 4) | d;
        s++;
        digits++;
    }
    if (end_out)
        *end_out = s;
    if (digits == 0)
        return -1;
    *out = v;
    return 0;
}

static char *fmt_hex_u64(char *dst, uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;

    if (v == 0)
    {
        *dst++ = '0';
        return dst;
    }
    while (v > 0 && n < 16)
    {
        tmp[n++] = hex[v & 0xFu];
        v >>= 4;
    }
    while (n > 0)
        *dst++ = tmp[--n];
    return dst;
}

static void close_inherited_cloexec_list(const char *s)
{
    fs_client_t *c = default_client_get(1);
    if (!c)
        return;

    while (s && *s)
    {
        uint64_t id, gen, vgen, sgen, sec;
        const char *p = s;

        if (parse_hex_u64(p, &id, &p) < 0 || *p++ != ':') break;
        if (parse_hex_u64(p, &gen, &p) < 0 || *p++ != ':') break;
        if (parse_hex_u64(p, &vgen, &p) < 0 || *p++ != ':') break;
        if (parse_hex_u64(p, &sgen, &p) < 0 || *p++ != ':') break;
        if (parse_hex_u64(p, &sec, &p) < 0) break;

        fs_fd_token_t tok;
        memset(&tok, 0, sizeof(tok));
        tok.magic = FS_FD_TOKEN_MAGIC;
        tok.version = FS_V2_VERSION;
        tok.file_id = (uint32_t)id;
        tok.file_gen = (uint32_t)gen;
        tok.vol_gen = (uint32_t)vgen;
        tok.server_gen = (uint32_t)sgen;
        tok.secret = sec;
        (void)fs_client_close_token(c, &tok, 0);

        if (*p == ',')
            p++;
        s = p;
    }
}

void __libc_init(char *const envp[])
{
    ensure_fds_inited();
    g_user_cwd[0] = '\0';

    if (!envp)
        return;

    const char *cloexec_list = 0;
    for (int i = 0; envp[i]; i++)
    {
        const char *e = envp[i];
        if (starts_with(e, REGISTRY_ENV))
        {
            const char *s = e + sizeof(REGISTRY_ENV) - 1;
            int fd = 0;
            while (*s >= '0' && *s <= '9' && fd < LIBC_FD_MAX)
                fd = fd * 10 + (*s++ - '0');
            if (!*s && fd >= 3 && fd < LIBC_FD_MAX &&
                __k_fcntl(fd, F_ENDPOINT_STATUS, 0) == 0)
                service_set_registry(fd);
        }
        else if (starts_with(e, "MUPIX_CWD="))
        {
            const char *val = e + 10;
            const size_t len = strlen(val);
            if (len > 0 && len < sizeof(g_user_cwd) && val[0] == '/')
                memcpy(g_user_cwd, val, len + 1);
        }
        else if (starts_with(e, "MUPIX_FS_FDS="))
        {
            uint64_t mask = 0;
            if (parse_hex_u64(e + 13, &mask, 0) == 0)
            {
                for (int fd = 0; fd < LIBC_FD_MAX; fd++)
                {
                    if ((mask >> (unsigned)fd) & 1ULL)
                        g_fds[fd].state = FS_FD_UNPROBED;
                }
            }
        }
        else if (starts_with(e, "MUPIX_FS_CLOEXEC="))
        {
            cloexec_list = e + 17;
        }
    }

    if (cloexec_list)
        close_inherited_cloexec_list(cloexec_list);
}

/* Probe whether kernel descriptor @fd holds an MXFD read-only SHM token. */
static int probe_fs_fd(int fd)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return 0;
    ensure_fds_inited();
    if (g_fds[fd].state == FS_FD_REMOTE)
        return 1;
    if (g_bypass_routing)
        return 0;

    const int saved_errno = errno;
    if (shm_size(fd) != (int)FS_IPC_BUF_SIZE)
    {
        g_fds[fd].state = FS_FD_KERNEL;
        errno = saved_errno;
        return 0;
    }

    void *va = map_page(fd, 0);
    if (!va)
    {
        g_fds[fd].state = FS_FD_KERNEL;
        errno = saved_errno;
        return 0;
    }

    fs_fd_token_t tok;
    memcpy(&tok, va, sizeof(tok));
    (void)shm_unmap(va);
    errno = saved_errno;

    if (tok.magic != FS_FD_TOKEN_MAGIC || tok.version != FS_V2_VERSION)
    {
        g_fds[fd].state = FS_FD_KERNEL;
        return 0;
    }

    memset(&g_fds[fd], 0, sizeof(g_fds[fd]));
    g_fds[fd].state = FS_FD_REMOTE;
    g_fds[fd].open_flags = tok.flags;
    g_fds[fd].token = tok;
    return 1;
}

static int is_remote_fd(int fd)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return 0;
    ensure_fds_inited();
    if (g_fds[fd].state == FS_FD_REMOTE)
        return 1;
    if (g_fds[fd].state == FS_FD_UNPROBED)
        return probe_fs_fd(fd);
    return 0;
}

/*
 * A capability received over IPC can land on a descriptor number whose
 * cached state is "kernel" from an earlier, unrelated fd.  Operations that
 * accept such a descriptor (directory-relative calls) re-probe instead of
 * trusting the cache; probe_fs_fd() is a cheap shm_size check for ordinary
 * kernel descriptors.
 */
static int ensure_token_probed(int fd)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
    {
        errno = EBADF;
        return -1;
    }
    ensure_fds_inited();
    if (g_fds[fd].state == FS_FD_REMOTE)
        return 0;
    if (probe_fs_fd(fd))
        return 0;
    errno = EBADF;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Path normalization & mount matching                                 */
/* ------------------------------------------------------------------ */

static int normalize_path(const char *in, char *out, size_t cap)
{
    char tmp[FS_PATH_MAX];
    uint16_t offs[FS_MAX_DEPTH];
    uint32_t count = 0;
    size_t pos = 0;
    size_t o = 0;

    if (!in || !out || cap < 2)
        return -EINVAL;
    if (in[0] == '\0')
        return -ENOENT;
    if (strlen(in) >= FS_PATH_MAX)
        return -ENAMETOOLONG;

    while (in[pos] != '\0')
    {
        while (in[pos] == '/')
            pos++;
        if (in[pos] == '\0')
            break;

        const size_t start = pos;
        size_t n = 0;
        while (in[pos] != '\0' && in[pos] != '/')
        {
            if (n >= FS_NAME_MAX)
                return -ENAMETOOLONG;
            pos++;
            n++;
        }

        if (n == 1 && in[start] == '.')
            continue;
        if (n == 2 && in[start] == '.' && in[start + 1] == '.')
        {
            if (count > 0)
            {
                count--;
                o = (size_t)offs[count] - 1;
            }
            continue;
        }
        if (count >= FS_MAX_DEPTH)
            return -ELOOP;
        if (o + 1 + n + 1 > sizeof(tmp))
            return -ENAMETOOLONG;

        tmp[o++] = '/';
        offs[count] = (uint16_t)o;
        memcpy(tmp + o, in + start, n);
        o += n;
        count++;
    }

    if (count == 0)
    {
        out[0] = '/';
        out[1] = '\0';
    }
    else
    {
        if (o + 1 > cap)
            return -ENAMETOOLONG;
        memcpy(out, tmp, o);
        out[o] = '\0';
    }
    return 0;
}

static int resolve_abs_path(const char *in, char *out, size_t cap)
{
    char joined[FS_PATH_MAX];
    char cwd[FS_PATH_MAX];

    if (!in)
        return -EFAULT;
    if (in[0] == '\0')
        return -ENOENT;
    if (in[0] == '/')
        return normalize_path(in, out, cap);

    if (g_user_cwd[0])
    {
        const size_t n = strlen(g_user_cwd);
        memcpy(cwd, g_user_cwd, n + 1);
    }
    else
    {
        if (__k_getcwd(cwd, sizeof(cwd)) < 0)
        {
            cwd[0] = '/';
            cwd[1] = '\0';
        }
    }

    const size_t clen = strlen(cwd);
    const size_t ilen = strlen(in);
    if (strcmp(cwd, "/") == 0)
    {
        if (1 + ilen >= sizeof(joined))
            return -ENAMETOOLONG;
        joined[0] = '/';
        memcpy(joined + 1, in, ilen + 1);
    }
    else
    {
        if (clen + 1 + ilen >= sizeof(joined))
            return -ENAMETOOLONG;
        memcpy(joined, cwd, clen);
        joined[clen] = '/';
        memcpy(joined + clen + 1, in, ilen + 1);
    }

    return normalize_path(joined, out, cap);
}

/*
 * Check if canonical @abs_path falls under the active fssrv mount prefix.
 * Returns:
 *   1 if matched (writes volume-relative path into @rel_out, sets *@client_out)
 *   2 if @abs_path is a synthetic intermediate parent directory of a multi-level
 *     mount (e.g. "/mnt" when mounted at "/mnt/data")
 *   0 if not under any userspace mount
 */
static int match_mount(const char *abs_path, fs_client_t **client_out,
                       char *rel_out, size_t rel_cap)
{
    if (g_bypass_routing)
        return 0;

    fs_client_t *c = default_client_get(g_default_state == 0 ? 1 : 0);
    if (!c || !c->mount_path[0])
        return 0;

    const size_t mlen = strlen(c->mount_path);
    if (starts_with(abs_path, c->mount_path) &&
        (abs_path[mlen] == '\0' || abs_path[mlen] == '/'))
    {
        if (client_out)
            *client_out = c;
        if (rel_out && rel_cap >= 2)
        {
            if (abs_path[mlen] == '\0')
            {
                rel_out[0] = '/';
                rel_out[1] = '\0';
            }
            else
            {
                const size_t rlen = strlen(abs_path + mlen);
                if (rlen + 1 > rel_cap)
                    return -ENAMETOOLONG;
                memcpy(rel_out, abs_path + mlen, rlen + 1);
            }
        }
        return 1;
    }

    /* Check intermediate parent directory for multi-level mount (e.g. "/mnt"). */
    if ((c->mount_flags & FS_MOUNT_FLAG_MOUNTED) && strcmp(abs_path, "/") != 0)
    {
        const size_t alen = strlen(abs_path);
        if (alen < mlen && starts_with(c->mount_path, abs_path) &&
            c->mount_path[alen] == '/')
        {
            if (client_out)
                *client_out = c;
            return 2;
        }
    }

    return 0;
}

static int root_mount_component(char *out, size_t cap)
{
    if (g_bypass_routing)
        return 0;
    fs_client_t *c = default_client_get(1);
    if (!c || !(c->mount_flags & FS_MOUNT_FLAG_MOUNTED) ||
        c->mount_path[0] != '/')
        return 0;

    const char *p = c->mount_path + 1;
    size_t n = 0;
    while (p[n] && p[n] != '/')
        n++;
    if (n == 0 || n + 1 > cap)
        return 0;
    memcpy(out, p, n);
    out[n] = '\0';
    return 1;
}

static void stat_from_fs(const fs_stat_t *in, struct mupix_stat *out)
{
    out->ino = in->ino;
    out->type = (in->type == FS_S_IFDIR) ? MUPIX_S_IFDIR : MUPIX_S_IFREG;
    out->size = in->size;
    out->mode = in->mode;
    out->nlink = in->nlink;
    out->uid = in->uid;
    out->gid = in->gid;
}

/* ------------------------------------------------------------------ */
/* POSIX entry points invoked by libc/src/unistd.c                     */
/* ------------------------------------------------------------------ */

static int open_remote_path(fs_client_t *c, const char *rel_path, int flags)
{
    fs_fd_token_t tok;
    const int fd = fs_client_open_token(c, rel_path, flags, &tok);
    if (fd < 0)
    {
        if (errno == EPIPE)
            fs_client_reset();
        return -1;
    }
    if (flags & O_CLOEXEC)
        __k_fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flags & O_NONBLOCK)
        __k_fcntl(fd, F_SETFL, O_NONBLOCK);
    if (fd < LIBC_FD_MAX)
    {
        ensure_fds_inited();
        memset(&g_fds[fd], 0, sizeof(g_fds[fd]));
        g_fds[fd].state = FS_FD_REMOTE;
        g_fds[fd].open_flags = tok.flags;
        g_fds[fd].token = tok;
    }
    return fd;
}

int fs_libc_open(const char *path, int flags)
{
    char abs_path[FS_PATH_MAX];
    char rel_path[FS_PATH_MAX];
    fs_client_t *c = 0;

    if (!path)
    {
        errno = EFAULT;
        return -1;
    }

    /*
     * Fast & fault-safe path: when cwd is on the kernel VFS, let the kernel
     * validate @path via strncpy_from_user first (so PROT_NONE / bad pointers
     * return -EFAULT cleanly instead of faulting in Ring 3) and serve initrd
     * files directly without touching userspace mount matching.
     */
    if (g_user_cwd[0] == '\0')
    {
        const int kfd = __k_open(path, flags);
        if (kfd >= 0)
        {
            if (kfd < LIBC_FD_MAX)
            {
                slot_reset_kernel(kfd);
                if (resolve_abs_path(path, abs_path, sizeof(abs_path)) == 0 &&
                    strcmp(abs_path, "/") == 0)
                    g_fds[kfd].is_root_dir = 1;
            }
            return kfd;
        }
        const int kerr = errno;
        if (kerr != ENOENT && kerr != EROFS && kerr != ENOTDIR)
            return -1;

        if (resolve_abs_path(path, abs_path, sizeof(abs_path)) < 0)
        {
            errno = kerr;
            return -1;
        }
        int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 0 && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m < 0)
        {
            errno = -m;
            return -1;
        }
        if (m == 1)
            return open_remote_path(c, rel_path, flags);
        errno = kerr;
        return -1;
    }

    int rc = resolve_abs_path(path, abs_path, sizeof(abs_path));
    if (rc < 0)
    {
        errno = -rc;
        return -1;
    }

    int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
    if (m < 0)
    {
        errno = -m;
        return -1;
    }
    if (m == 1)
        return open_remote_path(c, rel_path, flags);

    const int kfd = __k_open(abs_path, flags);
    if (kfd < 0 && (errno == ENOENT || errno == EROFS) &&
        g_default_state == -1 && !g_bypass_routing)
    {
        if (default_client_get(1) &&
            match_mount(abs_path, &c, rel_path, sizeof(rel_path)) == 1)
            return open_remote_path(c, rel_path, flags);
    }
    if (kfd >= 0 && kfd < LIBC_FD_MAX)
    {
        slot_reset_kernel(kfd);
        if (strcmp(abs_path, "/") == 0)
            g_fds[kfd].is_root_dir = 1;
    }
    return kfd;
}

int fs_libc_openat(int dirfd, const char *path, int flags, int mode)
{
    (void)mode;
    if (dirfd == AT_FDCWD)
        return fs_libc_open(path, flags);
    if (dirfd < 0 || dirfd >= LIBC_FD_MAX || !path)
    {
        errno = EBADF;
        return -1;
    }
    if (ensure_token_probed(dirfd) < 0)
        return __k_openat(dirfd, path, flags, mode);
    if (g_fds[dirfd].token.type != FS_S_IFDIR)
    {
        errno = ENOTDIR;
        return -1;
    }

    fs_client_t *c = default_client_get(1);
    if (!c)
    {
        errno = EPIPE;
        return -1;
    }

    const size_t path_len = strlen(path) + 1;
    if (path_len > FS_IPC_BUF_SIZE - sizeof(fs_at_req_t))
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    fs_at_req_t *req = (fs_at_req_t *)c->page;
    memset(req, 0, sizeof(*req));
    req->flags = (uint32_t)flags | FS_OPEN_WANT_TOKEN;
    req->uid = (uint32_t)getuid();
    req->pid = (uint32_t)getpid();
    req->path_len = (uint32_t)path_len;
    memcpy(req->data, path, path_len);

    mupix_ipc_msg_t rep;
    const fs_fd_token_t *dir = &g_fds[dirfd].token;
    const uint64_t w0 =
        fs_v2_pack_op(FS_OP_OPENAT, (uint32_t)(sizeof(*req) + path_len));
    const uint64_t w1 = fs_v2_pack_pair(dir->file_id, dir->file_gen);
    const uint64_t w2 = fs_v2_pack_pair(dir->vol_gen, dir->server_gen);

    if (fs_call_v2(c, w0, w1, w2, dir->secret, c->buf_fd, ACCESS_READ, &rep) < 0)
        return -1;
    if (rep.cap_fd < 0)
    {
        errno = EIO;
        return -1;
    }

    fs_fd_token_t tok;
    memset(&tok, 0, sizeof(tok));
    tok.magic = FS_FD_TOKEN_MAGIC;
    tok.version = FS_V2_VERSION;
    tok.file_id = fs_v2_lo32(rep.words[1]);
    tok.file_gen = fs_v2_hi32(rep.words[1]);
    tok.vol_gen = fs_v2_lo32(rep.words[2]);
    tok.server_gen = fs_v2_hi32(rep.words[2]);
    tok.secret = rep.words[3];
    tok.type = (uint32_t)rep.words[0];
    tok.flags = (uint32_t)flags & ~(uint32_t)(O_CLOEXEC | O_NONBLOCK);
    if ((tok.flags & (O_RDONLY | O_WRONLY)) == 0)
        tok.flags |= O_RDONLY;

    const int fd = rep.cap_fd;
    if (fd < LIBC_FD_MAX)
    {
        ensure_fds_inited();
        memset(&g_fds[fd], 0, sizeof(g_fds[fd]));
        g_fds[fd].state = FS_FD_REMOTE;
        g_fds[fd].open_flags = tok.flags;
        g_fds[fd].token = tok;
    }
    return fd;
}

/*
 * fsync(fd): flush the volume behind a remote file.  Kernel descriptors
 * have no write-back cache (writes go straight to the device), so they
 * succeed trivially; only the userspace FAT32 server owns cached metadata.
 */
int fs_libc_fsync(int fd)
{
    if (fd < 0)
    {
        errno = EBADF;
        return -1;
    }
    if (ensure_token_probed(fd) < 0)
        return 0;

    fs_client_t *c = default_client_get(1);
    if (!c)
    {
        errno = EPIPE;
        return -1;
    }
    const fs_fd_token_t *tok = &g_fds[fd].token;
    return fs_call_v2(c, fs_v2_pack_op(FS_OP_SYNC, 0),
                      fs_v2_pack_pair(tok->file_id, tok->file_gen),
                      fs_v2_pack_pair(tok->vol_gen, tok->server_gen),
                      tok->secret, -1, 0, 0);
}

/* Fill a directory-relative request in the client page. */
static int at_req_init(fs_client_t *c, fs_at_req_t *req, uint32_t uid,
                       const char *old_name, const char *new_name)
{
    const size_t old_len = old_name ? strlen(old_name) + 1 : 0;
    const size_t new_len = new_name ? strlen(new_name) + 1 : 0;

    if (!c || !c->page || old_len == 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (sizeof(*req) + old_len + new_len > FS_IPC_BUF_SIZE ||
        old_len > 0xFFFFFFFFu || new_len > 0xFFFFFFFFu)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    memset(req, 0, sizeof(*req));
    req->uid = uid;
    req->old_len = (uint32_t)old_len;
    req->new_len = (uint32_t)new_len;
    memcpy(req->data, old_name, old_len);
    if (new_name)
        memcpy(req->data + old_len, new_name, new_len);
    return (int)(sizeof(*req) + old_len + new_len);
}

static int at_call(fs_client_t *c, uint32_t op, const fs_fd_token_t *dir,
                   uint32_t payload_len)
{
    const uint64_t w0 = fs_v2_pack_op(op, payload_len);
    const uint64_t w1 = fs_v2_pack_pair(dir->file_id, dir->file_gen);
    const uint64_t w2 = fs_v2_pack_pair(dir->vol_gen, dir->server_gen);

    return fs_call_v2(c, w0, w1, w2, dir->secret, c->buf_fd, ACCESS_READ, 0);
}

int fs_libc_unlinkat(int dirfd, const char *path, int flags)
{
    if (flags != 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (dirfd == AT_FDCWD)
        return fs_libc_unlink(path);
    if (dirfd < 0 || dirfd >= LIBC_FD_MAX || !path)
    {
        errno = EBADF;
        return -1;
    }
    if (ensure_token_probed(dirfd) < 0)
    {
        errno = ENOTSUP;
        return -1;
    }
    if (g_fds[dirfd].token.type != FS_S_IFDIR)
    {
        errno = ENOTDIR;
        return -1;
    }

    fs_client_t *c = default_client_get(1);
    if (!c)
    {
        errno = EPIPE;
        return -1;
    }
    fs_at_req_t *req = (fs_at_req_t *)c->page;
    const int len = at_req_init(c, req, (uint32_t)getuid(), path, 0);
    if (len < 0)
        return -1;
    return at_call(c, FS_OP_UNLINKAT, &g_fds[dirfd].token, (uint32_t)len);
}

int fs_libc_rename(const char *oldpath, const char *newpath)
{
    char old_abs[FS_PATH_MAX];
    char new_abs[FS_PATH_MAX];
    char old_parent[FS_PATH_MAX];
    char new_parent[FS_PATH_MAX];
    const char *old_name;
    const char *new_name;
    size_t slash;
    int dfd;
    int rc;
    int err;

    if (!oldpath || !newpath)
    {
        errno = EFAULT;
        return -1;
    }
    if (resolve_abs_path(oldpath, old_abs, sizeof(old_abs)) < 0 ||
        resolve_abs_path(newpath, new_abs, sizeof(new_abs)) < 0)
        return -1;

    slash = strlen(old_abs);
    while (slash > 0 && old_abs[slash - 1] != '/')
        slash--;
    old_name = old_abs + slash;
    if (slash == 0)
        memcpy(old_parent, "/", 2);
    else
    {
        memcpy(old_parent, old_abs, slash);
        old_parent[slash] = '\0';
    }

    slash = strlen(new_abs);
    while (slash > 0 && new_abs[slash - 1] != '/')
        slash--;
    new_name = new_abs + slash;
    if (slash == 0)
        memcpy(new_parent, "/", 2);
    else
    {
        memcpy(new_parent, new_abs, slash);
        new_parent[slash] = '\0';
    }

    if (strcmp(old_parent, new_parent) != 0)
    {
        errno = EXDEV;
        return -1;
    }

    dfd = fs_libc_open(old_parent, O_RDONLY);
    if (dfd < 0)
        return -1;
    rc = fs_libc_renameat(dfd, old_name, dfd, new_name);
    err = errno;
    (void)close(dfd);
    errno = err;
    return rc;
}

int fs_libc_renameat(int olddirfd, const char *oldpath, int newdirfd,
                     const char *newpath)
{
    if (!oldpath || !newpath)
    {
        errno = EFAULT;
        return -1;
    }
    if (olddirfd == AT_FDCWD && newdirfd == AT_FDCWD)
        return fs_libc_rename(oldpath, newpath);
    if (olddirfd < 0 || newdirfd < 0 || olddirfd >= LIBC_FD_MAX ||
        newdirfd >= LIBC_FD_MAX)
    {
        errno = EBADF;
        return -1;
    }
    if (ensure_token_probed(olddirfd) < 0 ||
        ensure_token_probed(newdirfd) < 0)
    {
        errno = ENOTSUP;
        return -1;
    }
    if (g_fds[olddirfd].token.type != FS_S_IFDIR ||
        g_fds[newdirfd].token.type != FS_S_IFDIR)
    {
        errno = ENOTDIR;
        return -1;
    }
    if (g_fds[olddirfd].token.file_id != g_fds[newdirfd].token.file_id ||
        g_fds[olddirfd].token.file_gen != g_fds[newdirfd].token.file_gen)
    {
        errno = EXDEV;
        return -1;
    }

    fs_client_t *c = default_client_get(1);
    if (!c)
    {
        errno = EPIPE;
        return -1;
    }
    fs_at_req_t *req = (fs_at_req_t *)c->page;
    const int len = at_req_init(c, req, (uint32_t)getuid(), oldpath, newpath);
    if (len < 0)
        return -1;
    return at_call(c, FS_OP_RENAMEAT, &g_fds[olddirfd].token, (uint32_t)len);
}

int fs_libc_read(int fd, void *buf, int n)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_read(fd, buf, n);
    if (n < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        const int rc = fs_client_read_token(c, &g_fds[fd].token, buf,
                                            (uint32_t)n);
        if (rc < 0)
            handle_transport_loss(errno);
        return rc;
    }

    const int rc = __k_read(fd, buf, n);
    if (rc < 0 && errno == EBADF && probe_fs_fd(fd))
        return fs_libc_read(fd, buf, n);
    return rc;
}

int fs_libc_write(int fd, const void *buf, int n)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_write(fd, buf, n);
    if (n < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        const int rc = fs_client_write_token(c, &g_fds[fd].token, buf,
                                             (uint32_t)n);
        if (rc < 0)
            handle_transport_loss(errno);
        return rc;
    }

    const int rc = __k_write(fd, buf, n);
    if (rc < 0 && errno == EBADF && probe_fs_fd(fd))
        return fs_libc_write(fd, buf, n);
    return rc;
}

int fs_libc_close(int fd)
{
    if (fd >= 0 && fd < LIBC_FD_MAX)
    {
        if (is_remote_fd(fd))
        {
            fs_client_t *c = default_client_get(0);
            if (c)
            {
                if (fs_client_close_token(c, &g_fds[fd].token, 0) < 0)
                    handle_transport_loss(errno);
            }
        }
        slot_reset_kernel(fd);
    }
    return __k_close(fd);
}

int fs_libc_lseek(int fd, int offset, int whence)
{
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_lseek(fd, offset, whence);
    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        const int rc = fs_client_lseek_token(c, &g_fds[fd].token, offset,
                                             whence);
        if (rc < 0)
            handle_transport_loss(errno);
        return rc;
    }

    const int rc = __k_lseek(fd, offset, whence);
    if (rc < 0 && errno == ESPIPE && probe_fs_fd(fd))
        return fs_libc_lseek(fd, offset, whence);
    return rc;
}

int fs_libc_fstat(int fd, struct mupix_stat *st)
{
    if (!st)
    {
        errno = EFAULT;
        return -1;
    }
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_fstat(fd, st);
    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        fs_stat_t fst;
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        if (fs_client_fstat_token(c, &g_fds[fd].token, &fst) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        stat_from_fs(&fst, st);
        return 0;
    }

    const int rc = __k_fstat(fd, st);
    if (rc < 0 && errno == EBADF && probe_fs_fd(fd))
        return fs_libc_fstat(fd, st);
    return rc;
}

int fs_libc_readdir(int fd, char *name, int cap)
{
    if (!name || cap <= 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_readdir(fd, name, cap);

    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        fs_dirent_t de;

        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        if (g_fds[fd].has_pending_de)
        {
            de = g_fds[fd].pending_de;
            g_fds[fd].has_pending_de = 0;
        }
        else if (fs_client_readdir_token(c, &g_fds[fd].token, &de) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }

        const size_t len = strlen(de.name) + 1;
        if (len > (size_t)cap)
        {
            g_fds[fd].pending_de = de;
            g_fds[fd].has_pending_de = 1;
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(name, de.name, len);
        return 0;
    }

    const int rc = __k_readdir(fd, name, cap);
    if (rc < 0 && errno == EBADF && probe_fs_fd(fd))
        return fs_libc_readdir(fd, name, cap);
    if (rc < 0 && errno == ENOENT && g_fds[fd].is_root_dir &&
        !g_fds[fd].mount_emitted)
    {
        char mcomp[FS_NAME_MAX + 1];
        if (root_mount_component(mcomp, sizeof(mcomp)))
        {
            const size_t len = strlen(mcomp) + 1;
            if (len > (size_t)cap)
            {
                errno = ENAMETOOLONG;
                return -1;
            }
            memcpy(name, mcomp, len);
            g_fds[fd].mount_emitted = 1;
            return 0;
        }
    }
    return rc;
}

#define DIRENT64_HDR_SZ ((uint16_t)__builtin_offsetof(struct dirent64, d_name))

static int pack_dirent64(uint8_t *out, size_t cap, size_t *written,
                         uint64_t ino, int64_t off, const char *name)
{
    const size_t nlen = strlen(name) + 1;
    const uint16_t reclen = (uint16_t)((DIRENT64_HDR_SZ + nlen + 7u) & ~7u);

    if (*written + reclen > cap)
        return 0;

    struct dirent64 *rec = (struct dirent64 *)(out + *written);
    rec->d_ino = ino;
    rec->d_off = off;
    rec->d_reclen = reclen;
    rec->d_type = DT_UNKNOWN;
    memcpy(rec->d_name, name, nlen);
    memset(rec->d_name + nlen, 0, reclen - DIRENT64_HDR_SZ - nlen);
    *written += reclen;
    return 1;
}

int fs_libc_getdents64(int fd, void *buf, int len)
{
    if (!buf || len <= 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (fd < 0 || fd >= LIBC_FD_MAX)
        return __k_getdents64(fd, buf, len);

    if (is_remote_fd(fd))
    {
        fs_client_t *c = default_client_get(1);
        size_t written = 0;

        if (!c)
        {
            errno = EPIPE;
            return -1;
        }

        for (;;)
        {
            fs_dirent_t de;
            if (g_fds[fd].has_pending_de)
            {
                de = g_fds[fd].pending_de;
                g_fds[fd].has_pending_de = 0;
            }
            else
            {
                errno = 0;
                if (fs_client_readdir_token(c, &g_fds[fd].token, &de) < 0)
                {
                    if (errno == ENOENT)
                        break;
                    handle_transport_loss(errno);
                    return written > 0 ? (int)written : -1;
                }
                g_fds[fd].dir_off++;
            }

            if (!pack_dirent64((uint8_t *)buf, (size_t)len, &written,
                               de.ino, (int64_t)g_fds[fd].dir_off, de.name))
            {
                g_fds[fd].pending_de = de;
                g_fds[fd].has_pending_de = 1;
                if (written == 0)
                {
                    errno = EINVAL;
                    return -1;
                }
                break;
            }
        }
        return (int)written;
    }

    const int rc = __k_getdents64(fd, buf, len);
    if (rc < 0 && errno == ENOTDIR && probe_fs_fd(fd))
        return fs_libc_getdents64(fd, buf, len);
    if (rc == 0 && g_fds[fd].is_root_dir && !g_fds[fd].mount_emitted)
    {
        char mcomp[FS_NAME_MAX + 1];
        if (root_mount_component(mcomp, sizeof(mcomp)))
        {
            size_t written = 0;
            if (!pack_dirent64((uint8_t *)buf, (size_t)len, &written,
                               1u, 1, mcomp))
            {
                errno = EINVAL;
                return -1;
            }
            g_fds[fd].mount_emitted = 1;
            return (int)written;
        }
    }
    return rc;
}

int fs_libc_stat(const char *path, struct mupix_stat *st)
{
    char abs_path[FS_PATH_MAX];
    char rel_path[FS_PATH_MAX];
    fs_client_t *c = 0;

    if (!path || !st)
    {
        errno = EFAULT;
        return -1;
    }

    if (g_user_cwd[0] == '\0')
    {
        if (__k_stat(path, st) == 0)
            return 0;
        const int kerr = errno;
        if (kerr != ENOENT && kerr != ENOTDIR)
            return -1;

        if (resolve_abs_path(path, abs_path, sizeof(abs_path)) < 0)
        {
            errno = kerr;
            return -1;
        }
        int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 0 && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m < 0)
        {
            errno = -m;
            return -1;
        }
        if (m == 1)
        {
            fs_stat_t fst;
            if (fs_client_stat(c, rel_path, &fst) < 0)
            {
                handle_transport_loss(errno);
                return -1;
            }
            stat_from_fs(&fst, st);
            return 0;
        }
        if (m == 2)
        {
            memset(st, 0, sizeof(*st));
            st->ino = 1;
            st->type = MUPIX_S_IFDIR;
            st->mode = 0755u;
            st->nlink = 1;
            return 0;
        }
        errno = kerr;
        return -1;
    }

    int rc = resolve_abs_path(path, abs_path, sizeof(abs_path));
    if (rc < 0)
    {
        errno = -rc;
        return -1;
    }

    int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
    if (m < 0)
    {
        errno = -m;
        return -1;
    }
    if (m == 1)
    {
        fs_stat_t fst;
        if (fs_client_stat(c, rel_path, &fst) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        stat_from_fs(&fst, st);
        return 0;
    }

    const int krc = __k_stat(abs_path, st);
    if (krc < 0 && errno == ENOENT && m == 0 &&
        g_default_state == -1 && !g_bypass_routing && default_client_get(1))
    {
        m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 1)
        {
            fs_stat_t fst;
            if (fs_client_stat(c, rel_path, &fst) < 0)
            {
                handle_transport_loss(errno);
                return -1;
            }
            stat_from_fs(&fst, st);
            return 0;
        }
    }
    if (krc < 0 && m == 2)
    {
        memset(st, 0, sizeof(*st));
        st->ino = 1;
        st->type = MUPIX_S_IFDIR;
        st->mode = 0755u;
        st->nlink = 1;
        return 0;
    }
    return krc;
}

int fs_libc_unlink(const char *path)
{
    char abs_path[FS_PATH_MAX];
    char rel_path[FS_PATH_MAX];
    fs_client_t *c = 0;

    if (!path)
    {
        errno = EFAULT;
        return -1;
    }

    if (g_user_cwd[0] == '\0')
    {
        if (__k_unlink(path) == 0)
            return 0;
        const int kerr = errno;
        if (kerr != ENOENT && kerr != EROFS && kerr != ENOTDIR)
            return -1;

        if (resolve_abs_path(path, abs_path, sizeof(abs_path)) < 0)
        {
            errno = kerr;
            return -1;
        }
        int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 0 && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m < 0)
        {
            errno = -m;
            return -1;
        }
        if (m == 1)
        {
            if (fs_client_unlink(c, rel_path) < 0)
            {
                handle_transport_loss(errno);
                return -1;
            }
            return 0;
        }
        errno = kerr;
        return -1;
    }

    int rc = resolve_abs_path(path, abs_path, sizeof(abs_path));
    if (rc < 0)
    {
        errno = -rc;
        return -1;
    }

    int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
    if (m < 0)
    {
        errno = -m;
        return -1;
    }
    if (m == 1)
    {
        if (fs_client_unlink(c, rel_path) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        return 0;
    }

    const int krc = __k_unlink(abs_path);
    if (krc < 0 && (errno == ENOENT || errno == EROFS) &&
        g_default_state == -1 && !g_bypass_routing && default_client_get(1) &&
        match_mount(abs_path, &c, rel_path, sizeof(rel_path)) == 1)
    {
        if (fs_client_unlink(c, rel_path) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        return 0;
    }
    return krc;
}

int fs_libc_mkdir(const char *path)
{
    char abs_path[FS_PATH_MAX];
    char rel_path[FS_PATH_MAX];
    fs_client_t *c = 0;

    if (!path)
    {
        errno = EFAULT;
        return -1;
    }

    if (g_user_cwd[0] == '\0')
    {
        if (__k_mkdir(path) == 0)
            return 0;
        const int kerr = errno;
        if (kerr != ENOENT && kerr != EROFS && kerr != ENOTDIR)
            return -1;

        if (resolve_abs_path(path, abs_path, sizeof(abs_path)) < 0)
        {
            errno = kerr;
            return -1;
        }
        int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 0 && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m < 0)
        {
            errno = -m;
            return -1;
        }
        if (m == 1)
        {
            if (fs_client_mkdir(c, rel_path) < 0)
            {
                handle_transport_loss(errno);
                return -1;
            }
            return 0;
        }
        errno = kerr;
        return -1;
    }

    int rc = resolve_abs_path(path, abs_path, sizeof(abs_path));
    if (rc < 0)
    {
        errno = -rc;
        return -1;
    }

    int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
    if (m < 0)
    {
        errno = -m;
        return -1;
    }
    if (m == 1)
    {
        if (fs_client_mkdir(c, rel_path) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        return 0;
    }

    const int krc = __k_mkdir(abs_path);
    if (krc < 0 && (errno == ENOENT || errno == EROFS) &&
        g_default_state == -1 && !g_bypass_routing && default_client_get(1) &&
        match_mount(abs_path, &c, rel_path, sizeof(rel_path)) == 1)
    {
        if (fs_client_mkdir(c, rel_path) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        return 0;
    }
    return krc;
}

int fs_libc_chdir(const char *path)
{
    char abs_path[FS_PATH_MAX];
    char rel_path[FS_PATH_MAX];
    fs_client_t *c = 0;

    if (!path)
    {
        errno = EFAULT;
        return -1;
    }

    if (g_user_cwd[0] == '\0')
    {
        if (__k_chdir(path) == 0)
            return 0;
        const int kerr = errno;
        if (kerr != ENOENT && kerr != ENOTDIR)
            return -1;

        if (resolve_abs_path(path, abs_path, sizeof(abs_path)) < 0)
        {
            errno = kerr;
            return -1;
        }
        int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m == 0 && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
        if (m < 0)
        {
            errno = -m;
            return -1;
        }
        if (m == 1)
        {
            fs_stat_t fst;
            if (fs_client_stat(c, rel_path, &fst) < 0)
            {
                handle_transport_loss(errno);
                return -1;
            }
            if (fst.type != FS_S_IFDIR)
            {
                errno = ENOTDIR;
                return -1;
            }
            memcpy(g_user_cwd, abs_path, strlen(abs_path) + 1);
            return 0;
        }
        if (m == 2)
        {
            memcpy(g_user_cwd, abs_path, strlen(abs_path) + 1);
            return 0;
        }
        errno = kerr;
        return -1;
    }

    int rc = resolve_abs_path(path, abs_path, sizeof(abs_path));
    if (rc < 0)
    {
        errno = -rc;
        return -1;
    }

    int m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
    if (m < 0)
    {
        errno = -m;
        return -1;
    }
    if (m == 1)
    {
        fs_stat_t fst;
        if (fs_client_stat(c, rel_path, &fst) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }
        if (fst.type != FS_S_IFDIR)
        {
            errno = ENOTDIR;
            return -1;
        }
        const size_t len = strlen(abs_path) + 1;
        memcpy(g_user_cwd, abs_path, len);
        return 0;
    }
    if (m == 2)
    {
        const size_t len = strlen(abs_path) + 1;
        memcpy(g_user_cwd, abs_path, len);
        return 0;
    }

    if (__k_chdir(abs_path) < 0)
    {
        if (errno == ENOENT && g_default_state == -1 && !g_bypass_routing &&
            default_client_get(1))
        {
            m = match_mount(abs_path, &c, rel_path, sizeof(rel_path));
            if (m == 1)
            {
                fs_stat_t fst;
                if (fs_client_stat(c, rel_path, &fst) < 0)
                {
                    handle_transport_loss(errno);
                    return -1;
                }
                if (fst.type != FS_S_IFDIR)
                {
                    errno = ENOTDIR;
                    return -1;
                }
                memcpy(g_user_cwd, abs_path, strlen(abs_path) + 1);
                return 0;
            }
            if (m == 2)
            {
                memcpy(g_user_cwd, abs_path, strlen(abs_path) + 1);
                return 0;
            }
        }
        return -1;
    }
    g_user_cwd[0] = '\0';
    return 0;
}

char *fs_libc_getcwd(char *buf, size_t size)
{
    if (!buf)
    {
        errno = EFAULT;
        return 0;
    }
    if (g_user_cwd[0])
    {
        const size_t len = strlen(g_user_cwd) + 1;
        if (size < len)
        {
            errno = ERANGE;
            return 0;
        }
        memcpy(buf, g_user_cwd, len);
        return buf;
    }
    return __k_getcwd(buf, size) < 0 ? 0 : buf;
}

int fs_libc_fchdir(int fd)
{
    if (fd >= 0 && fd < LIBC_FD_MAX && is_remote_fd(fd))
    {
        errno = (g_fds[fd].token.type == FS_S_IFDIR) ? ENOTSUP : ENOTDIR;
        return -1;
    }
    return __k_fchdir(fd);
}

/* ------------------------------------------------------------------ */
/* dup / dup2 / dup3 / fcntl                                           */
/* ------------------------------------------------------------------ */

static int dup_remote_helper(int oldfd, int newfd, int mode, int flags)
{
    /* mode: 0 = dup, 1 = dup2, 2 = dup3, 3 = F_DUPFD, 4 = F_DUPFD_CLOEXEC */
    const int old_remote = is_remote_fd(oldfd);
    int new_was_remote = 0;
    fs_fd_token_t new_old_tok;

    if ((mode == 1 || mode == 2) && newfd >= 0 && newfd < LIBC_FD_MAX &&
        oldfd != newfd && is_remote_fd(newfd))
    {
        new_was_remote = 1;
        new_old_tok = g_fds[newfd].token;
    }

    if (old_remote)
    {
        if (mode == 1 && oldfd == newfd)
        {
            if (__k_fcntl(oldfd, F_GETFD, 0) < 0)
                return -1;
            return newfd;
        }
        if (mode == 2 && oldfd == newfd)
        {
            errno = EINVAL;
            return -1;
        }

        fs_client_t *c = default_client_get(1);
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        if (fs_client_dup_token(c, &g_fds[oldfd].token, 0) < 0)
        {
            handle_transport_loss(errno);
            return -1;
        }

        int r;
        if (mode == 0)
            r = __k_dup(oldfd);
        else if (mode == 1)
            r = __k_dup2(oldfd, newfd);
        else if (mode == 2)
            r = __k_dup3(oldfd, newfd, flags);
        else
            r = __k_fcntl(oldfd,
                          mode == 4 ? F_DUPFD_CLOEXEC : F_DUPFD,
                          newfd);

        if (r < 0)
        {
            const int err = errno;
            (void)fs_client_close_token(c, &g_fds[oldfd].token, 0);
            errno = err;
            return -1;
        }

        if (new_was_remote)
            (void)fs_client_close_token(c, &new_old_tok, 0);

        if (r < LIBC_FD_MAX)
        {
            g_fds[r] = g_fds[oldfd];
            g_fds[r].has_pending_de = 0;
        }
        return r;
    }

    int r;
    if (mode == 0)
        r = __k_dup(oldfd);
    else if (mode == 1)
        r = __k_dup2(oldfd, newfd);
    else if (mode == 2)
        r = __k_dup3(oldfd, newfd, flags);
    else
        r = __k_fcntl(oldfd, mode == 4 ? F_DUPFD_CLOEXEC : F_DUPFD, newfd);

    if (r >= 0)
    {
        if (new_was_remote)
        {
            fs_client_t *c = default_client_get(0);
            if (c)
                (void)fs_client_close_token(c, &new_old_tok, 0);
        }
        if (r < LIBC_FD_MAX)
        {
            const uint8_t was_root =
                (oldfd >= 0 && oldfd < LIBC_FD_MAX) ? g_fds[oldfd].is_root_dir : 0;
            const uint8_t was_emit =
                (oldfd >= 0 && oldfd < LIBC_FD_MAX) ? g_fds[oldfd].mount_emitted : 0;
            slot_reset_kernel(r);
            g_fds[r].is_root_dir = was_root;
            g_fds[r].mount_emitted = was_emit;
        }
    }
    return r;
}

int fs_libc_dup(int fd)
{
    return dup_remote_helper(fd, -1, 0, 0);
}

int fs_libc_dup2(int oldfd, int newfd)
{
    return dup_remote_helper(oldfd, newfd, 1, 0);
}

int fs_libc_dup3(int oldfd, int newfd, int flags)
{
    return dup_remote_helper(oldfd, newfd, 2, flags);
}

int fs_libc_fcntl(int fd, int cmd, int arg)
{
    if (cmd == F_DUPFD)
        return dup_remote_helper(fd, arg, 3, 0);
    if (cmd == F_DUPFD_CLOEXEC)
        return dup_remote_helper(fd, arg, 4, 0);

    if (fd >= 0 && fd < LIBC_FD_MAX && is_remote_fd(fd))
    {
        if (cmd == F_GETFL)
        {
            const int kfl = __k_fcntl(fd, F_GETFL, 0);
            if (kfl < 0)
                return -1;
            return (int)(g_fds[fd].open_flags &
                         (O_RDONLY | O_WRONLY | O_RDWR | O_APPEND)) |
                   (kfl & O_NONBLOCK);
        }
        if (cmd == F_SETFL)
            return __k_fcntl(fd, F_SETFL, arg & O_NONBLOCK);
    }

    return __k_fcntl(fd, cmd, arg);
}

/* ------------------------------------------------------------------ */
/* fork / execve / exit lifecycle                                      */
/* ------------------------------------------------------------------ */

int fs_libc_fork(void)
{
    int remote_fds[LIBC_FD_MAX];
    int nremote = 0;

    ensure_fds_inited();
    for (int fd = 0; fd < LIBC_FD_MAX; fd++)
    {
        if (is_remote_fd(fd))
            remote_fds[nremote++] = fd;
    }

    if (nremote > 0)
    {
        fs_client_t *c = default_client_get(1);
        if (!c)
        {
            errno = EPIPE;
            return -1;
        }
        for (int i = 0; i < nremote; i++)
        {
            if (fs_client_dup_token(c, &g_fds[remote_fds[i]].token,
                                    FS_DUP_FORK) < 0)
            {
                const int err = errno;
                for (int j = 0; j < i; j++)
                    (void)fs_client_close_token(c, &g_fds[remote_fds[j]].token,
                                                FS_CLOSE_FORK_ABORT);
                errno = err;
                return -1;
            }
        }
    }

    const int pid = __k_fork();
    if (pid < 0)
    {
        if (nremote > 0)
        {
            const int err = errno;
            fs_client_t *c = default_client_get(0);
            if (c)
            {
                for (int i = 0; i < nremote; i++)
                    (void)fs_client_close_token(c, &g_fds[remote_fds[i]].token,
                                                FS_CLOSE_FORK_ABORT);
            }
            errno = err;
        }
        return -1;
    }

    if (pid == 0)
    {
        /*
         * In MUPIX, fork() does not inherit shm_map VMAs into the child;
         * the child must allocate its own private SHM transfer buffer so it
         * neither faults on parent's unmapped VA nor races parent's buffer.
         */
        if (g_default_state == 1)
        {
            const int ep = g_default_client.ep;
            const int owns_ep = g_default_client.owns_ep;
            const uint32_t sgen = g_default_client.server_gen;
            const uint32_t vgen = g_default_client.vol_gen;
            const uint32_t mflags = g_default_client.mount_flags;
            char mpath[FS_MOUNT_PATH_MAX];
            memcpy(mpath, g_default_client.mount_path, sizeof(mpath));

            if (g_default_client.buf_fd >= 0)
                __k_close(g_default_client.buf_fd);
            g_default_client.page = 0;
            g_default_client.buf_fd = shm_create(FS_IPC_BUF_SIZE);
            if (g_default_client.buf_fd >= 0)
            {
                __k_fcntl(g_default_client.buf_fd, F_SETFD, FD_CLOEXEC);
                g_default_client.page =
                    map_page(g_default_client.buf_fd, SHM_WRITABLE);
            }
            if (!g_default_client.page)
            {
                if (g_default_client.buf_fd >= 0)
                    __k_close(g_default_client.buf_fd);
                if (owns_ep && ep >= 0)
                    __k_close(ep);
                g_default_client.ep = -1;
                g_default_client.buf_fd = -1;
                g_default_state = 0;
            }
            else
            {
                g_default_client.ep = ep;
                g_default_client.owns_ep = owns_ep;
                g_default_client.server_gen = sgen;
                g_default_client.vol_gen = vgen;
                g_default_client.mount_flags = mflags;
                memcpy(g_default_client.mount_path, mpath, sizeof(mpath));
            }
        }

        if (nremote > 0)
        {
            fs_client_t *c = default_client_get(1);
            const int my_pid = getpid();
            if (c)
            {
                for (int i = 0; i < nremote; i++)
                    (void)fs_client_adopt_token(c, &g_fds[remote_fds[i]].token,
                                                my_pid);
            }
        }
    }

    return pid;
}

int fs_libc_execve(const char *path, char *const argv[], char *const envp[])
{
    uint64_t inherit_mask = 0;
    int cloexec_fds[LIBC_FD_MAX];
    int ncloexec = 0;

    ensure_fds_inited();
    for (int fd = 0; fd < LIBC_FD_MAX; fd++)
    {
        if (!is_remote_fd(fd))
            continue;
        const int fdfl = __k_fcntl(fd, F_GETFD, 0);
        if (fdfl >= 0 && (fdfl & FD_CLOEXEC))
            cloexec_fds[ncloexec++] = fd;
        else
            inherit_mask |= (1ULL << (unsigned)fd);
    }

    const int reg = service_registry_fd();
    const int pass_reg = reg >= 3 && reg < LIBC_FD_MAX &&
                         __k_fcntl(reg, F_GETFD, 0) == 0;
    int env_has_internal = pass_reg;
    if (envp)
    {
        for (int i = 0; envp[i]; i++)
        {
            if (starts_with(envp[i], REGISTRY_ENV) ||
                starts_with(envp[i], "MUPIX_CWD=") ||
                starts_with(envp[i], "MUPIX_FS_FDS=") ||
                starts_with(envp[i], "MUPIX_FS_CLOEXEC="))
            {
                env_has_internal = 1;
                break;
            }
        }
    }

    if (!g_user_cwd[0] && inherit_mask == 0 && ncloexec == 0 && !env_has_internal)
        return __k_execve(path, argv, envp);

    static char cwd_kv[FS_PATH_MAX + 12];
    static char fds_kv[36];
    static char clo_kv[512];
    char registry_kv[sizeof(REGISTRY_ENV) + 2] = REGISTRY_ENV;
    char *new_envp[65];
    int n = 0;

    if (envp)
    {
        for (int i = 0; envp[i]; i++)
        {
            if (starts_with(envp[i], REGISTRY_ENV) ||
                starts_with(envp[i], "MUPIX_CWD=") ||
                starts_with(envp[i], "MUPIX_FS_FDS=") ||
                starts_with(envp[i], "MUPIX_FS_CLOEXEC="))
                continue;
            /* Leave room for four internal entries and the terminator. */
            if (n >= 60)
            {
                errno = E2BIG;
                return -1;
            }
            new_envp[n++] = envp[i];
        }
    }

    if (g_user_cwd[0])
    {
        memcpy(cwd_kv, "MUPIX_CWD=", 10);
        const size_t len = strlen(g_user_cwd);
        memcpy(cwd_kv + 10, g_user_cwd, len + 1);
        new_envp[n++] = cwd_kv;
    }

    if (inherit_mask != 0)
    {
        memcpy(fds_kv, "MUPIX_FS_FDS=", 13);
        char *p = fmt_hex_u64(fds_kv + 13, inherit_mask);
        *p = '\0';
        new_envp[n++] = fds_kv;
    }

    if (ncloexec > 0)
    {
        memcpy(clo_kv, "MUPIX_FS_CLOEXEC=", 17);
        char *p = clo_kv + 17;
        char *end = clo_kv + sizeof(clo_kv) - 1;
        for (int i = 0; i < ncloexec; i++)
        {
            const fs_fd_token_t *t = &g_fds[cloexec_fds[i]].token;
            /* Four 32-bit fields, a 64-bit secret and up to five separators.
             * Never exec with a partial list: the new image could not drop
             * the remaining remote references after the kernel closed them. */
            char entry[4 * 8 + 16 + 5];
            char *q = entry;
            if (i > 0)
                *q++ = ',';
            q = fmt_hex_u64(q, t->file_id);   *q++ = ':';
            q = fmt_hex_u64(q, t->file_gen);  *q++ = ':';
            q = fmt_hex_u64(q, t->vol_gen);   *q++ = ':';
            q = fmt_hex_u64(q, t->server_gen);*q++ = ':';
            q = fmt_hex_u64(q, t->secret);
            if (end - p < q - entry)
            {
                errno = E2BIG;
                return -1;
            }
            memcpy(p, entry, (size_t)(q - entry));
            p += q - entry;
        }
        *p = '\0';
        new_envp[n++] = clo_kv;
    }

    if (pass_reg)
    {
        char *digits = registry_kv + sizeof(REGISTRY_ENV) - 1;
        if (reg >= 10)
            *digits++ = (char)('0' + reg / 10);
        *digits = (char)('0' + reg % 10);
        new_envp[n++] = registry_kv;
    }
    new_envp[n] = 0;
    return __k_execve(path, argv, new_envp);
}

void fs_libc_on_exit(void)
{
    int any = 0;

    if (!g_fds_inited || g_bypass_routing)
        return;

    for (int fd = 0; fd < LIBC_FD_MAX; fd++)
    {
        if (g_fds[fd].state == FS_FD_REMOTE ||
            g_fds[fd].state == FS_FD_UNPROBED)
        {
            any = 1;
            break;
        }
    }
    if (!any)
        return;

    fs_client_t *c = default_client_get(1);
    if (!c)
        return;

    for (int fd = 0; fd < LIBC_FD_MAX; fd++)
    {
        if (is_remote_fd(fd))
        {
            (void)fs_client_close_token(c, &g_fds[fd].token, 0);
            g_fds[fd].state = FS_FD_KERNEL;
        }
    }
}
