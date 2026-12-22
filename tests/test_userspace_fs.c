// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side end-to-end tests for MUPIX 0.9-C userspace filesystem stack.
 *
 * Compiles the REAL:
 *   - user/fssrv/fssrv_core.c
 *   - libc/src/fsclient.c (with -DFSCLIENT_HOST_TEST)
 *   - libs/libfat32/fat32.c
 *   - libs/libblock/block.c
 *   - libs/libblock/partition.c
 * with ZERO kernel headers and exercises:
 *   1. Partition discovery (superfloppy, MBR primary, MBR extended, GPT valid,
 *      corrupt GPT CRC, corrupt protective MBR, zeroed disk, partition index)
 *   2. Read-only volumes (device RO & --ro) -> -EROFS, Unix DAC -> -EACCES
 *   3. Two mount configurations (/disk vs /mnt/data) on one server codebase
 *   4. Full POSIX libc bridge: relative paths, chdir/getcwd, openat, readdir,
 *      getdents64, root mount-entry synthesis, lseek past EOF, O_APPEND/O_TRUNC,
 *      open-file unlink -EBUSY, dup/dup2/dup3/fcntl, fork/adopt/dead-PID sweep,
 *      execve MUPIX_CWD + MUPIX_FS_FDS + MUPIX_FS_CLOEXEC + lazy MXFD probe
 *   5. Crash/disconnect semantics: -EPIPE teardown, stale generation/secret
 *      rejection, block-loss detach, and NO automatic retry of failed writes.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Include MUPIX public protocol & library headers explicitly. */
#include <libblock/block.h>
#include <libblock/partition.h>
#include <libfat32/fat32.h>
#include <ipc.h>
#include <fs_ipc.h>
#include <fsclient.h>
#include <security.h>
#include "fssrv_core.h"

/* The state keeps an array of volumes now: address the current one, with
 * an empty stand-in when a failed mount left none. */
static const fssrv_volume_t *srv_volume(const fssrv_state_t *srv)
{
    static const fssrv_volume_t empty;
    const fssrv_volume_t *v = fssrv_core_current((fssrv_state_t *)srv);
    return v ? v : &empty;
}
#define SRV_VOL(s) (*srv_volume(&(s)))

/* MUPIX ABI constants (from libc/include/{fcntl,unistd,ipc,sys/mman}.h). */
#define M_O_RDONLY   0x1
#define M_O_WRONLY   0x2
#define M_O_RDWR     0x3
#define M_O_CREAT    0x4
#define M_O_TRUNC    0x8
#define M_O_APPEND   0x10
#define M_O_NONBLOCK 0x800
#define M_O_CLOEXEC  0x80000

#define M_F_DUPFD         0
#define M_F_GETFD         1
#define M_F_SETFD         2
#define M_F_GETFL         3
#define M_F_SETFL         4
#define M_F_DUPFD_CLOEXEC 1030
#define M_FD_CLOEXEC      1
#define M_AT_FDCWD        (-100)

#define M_S_IFREG 0u
#define M_S_IFDIR 1u

#define M_ACCESS_READ     0x01u
#define M_ACCESS_WRITE    0x02u
#define M_ACCESS_TRANSFER 0x08u
#define M_ACCESS_IPC_CALL 0x20u
#define M_SHM_WRITABLE    0x01u
#define M_IPC_RIGHTS_SAME 0xFFFFFFFFu

struct mupix_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
};

struct dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

/* Real fsclient.c entry points under test. */
extern void fs_libc_bypass(int enable);
extern void fs_client_reset(void);
extern int fs_available(void);
extern const char *fs_mount_path(void);
extern int fs_is_mounted(void);
extern int fs_is_readonly(void);
extern void __libc_init(char *const envp[]);
extern void fs_libc_on_exit(void);
extern int fs_libc_open(const char *path, int flags);
extern int fs_libc_openat(int dirfd, const char *path, int flags, int mode);
extern int fs_libc_read(int fd, void *buf, int n);
extern int fs_libc_write(int fd, const void *buf, int n);
extern int fs_libc_close(int fd);
extern int fs_libc_lseek(int fd, int offset, int whence);
extern int fs_libc_fstat(int fd, struct mupix_stat *st);
extern int fs_libc_stat(const char *path, struct mupix_stat *st);
extern int fs_libc_readdir(int fd, char *name, int cap);
extern int fs_libc_getdents64(int fd, void *buf, int len);
extern int fs_libc_unlink(const char *path);
extern int fs_libc_mkdir(const char *path);
extern int fs_libc_fsync(int fd);
extern int fs_libc_renameat(int olddirfd, const char *oldpath, int newdirfd,
                           const char *newpath);
extern int fs_libc_unlinkat(int dirfd, const char *path, int flags);
extern int fs_libc_chdir(const char *path);
extern char *fs_libc_getcwd(char *buf, size_t size);
extern int fs_libc_fchdir(int fd);
extern int fs_libc_dup(int fd);
extern int fs_libc_dup2(int oldfd, int newfd);
extern int fs_libc_dup3(int oldfd, int newfd, int flags);
extern int fs_libc_fcntl(int fd, int cmd, int arg);
extern int fs_libc_fork(void);
extern int fs_libc_execve(const char *path, char *const argv[], char *const envp[]);

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            g_pass++;                                                         \
        } else {                                                              \
            fprintf(stderr, "  FAIL [%s:%d]: %s (errno=%d)\n",                \
                    __FILE__, __LINE__, msg, errno);                          \
            g_fail++;                                                         \
        }                                                                     \
    } while (0)

#define CHECK_EQ(a, b, msg)                                                   \
    do {                                                                      \
        long long _a = (long long)(a);                                        \
        long long _b = (long long)(b);                                        \
        if (_a == _b) {                                                       \
            g_pass++;                                                         \
        } else {                                                              \
            fprintf(stderr, "  FAIL [%s:%d]: %s (got %lld, want %lld, errno=%d)\n", \
                    __FILE__, __LINE__, msg, _a, _b, errno);                  \
            g_fail++;                                                         \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------------ */
/* Minimal synthetic FAT32 + MBR/EBR/GPT disk builder                  */
/* ------------------------------------------------------------------ */

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

/* Format a valid FAT32 volume (>= 65525 clusters) at @part_lba. */
#define TEST_FAT32_SECS 67000u

static void format_fat32(uint8_t *disk, uint32_t part_lba, uint32_t part_secs)
{
    uint8_t *b = disk + (size_t)part_lba * 512u;
    const uint32_t rsvd = 32;
    const uint32_t fat_secs = 528;

    memset(b, 0, (size_t)(rsvd + 2u * fat_secs + 4u) * 512u);

    /* BPB (sector 0 of volume) */
    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
    memcpy(b + 3, "MUPIX32 ", 8);
    wr16(b + 11, 512);           /* bytes/sector */
    b[13] = 1;                   /* sectors/cluster */
    wr16(b + 14, (uint16_t)rsvd);
    b[16] = 2;                   /* num FATs */
    wr16(b + 17, 0);             /* root entries (FAT32 = 0) */
    wr16(b + 19, 0);             /* total16 */
    b[21] = 0xF8;                /* media */
    wr16(b + 22, 0);             /* fat16 */
    wr16(b + 24, 63);            /* spt */
    wr16(b + 26, 255);           /* heads */
    wr32(b + 28, part_lba);      /* hidden */
    wr32(b + 32, part_secs);     /* total32 */
    wr32(b + 36, fat_secs);      /* fat_size_32 */
    wr16(b + 40, 0);             /* ext_flags */
    wr16(b + 42, 0);             /* fs_ver */
    wr32(b + 44, 2);             /* root_cluster = 2 */
    wr16(b + 48, 1);             /* fsinfo = 1 */
    wr16(b + 50, 6);             /* backup boot = 6 */
    b[66] = 0x29;
    wr32(b + 67, 0x12345678u);
    memcpy(b + 71, "MUPIXTEST  ", 11);
    memcpy(b + 82, "FAT32   ", 8);
    b[510] = 0x55;
    b[511] = 0xAA;

    /* FSInfo (sector 1) */
    uint8_t *fsi = b + 512u;
    wr32(fsi + 0, 0x41615252u);
    wr32(fsi + 484, 0x61417272u);
    wr32(fsi + 488, 0xFFFFFFFFu);
    wr32(fsi + 492, 3u);
    wr32(fsi + 508, 0xAA550000u);

    /* FAT1 & FAT2 initial cluster entries 0, 1, 2 (root EOC). */
    for (uint32_t f = 0; f < 2; f++)
    {
        uint8_t *fat = b + (size_t)(rsvd + f * fat_secs) * 512u;
        wr32(fat + 0, 0x0FFFFFF8u);
        wr32(fat + 4, 0x0FFFFFFFu);
        wr32(fat + 8, 0x0FFFFFFFu);
    }
}

typedef struct ram_disk {
    block_device_t dev;
    uint8_t *data;
    uint32_t sectors;
    int read_only;
    int fail_write_errno;
    int fail_read_errno;
    int write_calls;
    int flush_calls;
    int last_err;
} ram_disk_t;

static int ram_read(block_device_t *bd, uint64_t lba, uint32_t count, void *buf)
{
    ram_disk_t *rd = bd->driver_data;
    if (rd->fail_read_errno)
    {
        rd->last_err = -rd->fail_read_errno;
        return -1;
    }
    if (lba + count > rd->sectors)
    {
        rd->last_err = -ERANGE;
        return -1;
    }
    memcpy(buf, rd->data + (size_t)lba * 512u, (size_t)count * 512u);
    return 0;
}

static int ram_write(block_device_t *bd, uint64_t lba, uint32_t count,
                     const void *buf)
{
    ram_disk_t *rd = bd->driver_data;
    rd->write_calls++;
    if (rd->fail_write_errno)
    {
        rd->last_err = -rd->fail_write_errno;
        return -1;
    }
    if (lba + count > rd->sectors)
    {
        rd->last_err = -ERANGE;
        return -1;
    }
    memcpy(rd->data + (size_t)lba * 512u, buf, (size_t)count * 512u);
    return 0;
}

static void ram_disk_init(ram_disk_t *rd, uint32_t sectors, int read_only)
{
    memset(rd, 0, sizeof(*rd));
    rd->sectors = sectors;
    rd->read_only = read_only;
    rd->data = calloc(sectors, 512u);
    rd->dev.name = "ram0";
    rd->dev.sector_size = 512u;
    rd->dev.sector_count = sectors;
    rd->dev.read = ram_read;
    rd->dev.write = read_only ? NULL : ram_write;
    rd->dev.driver_data = rd;
}

static void ram_disk_free(ram_disk_t *rd)
{
    free(rd->data);
    rd->data = NULL;
}

/* ------------------------------------------------------------------ */
/* In-process mock OS + IPC v2 transport for fsclient.c                */
/* ------------------------------------------------------------------ */

#define MOCK_FD_MAX  64
#define MOCK_SHM_MAX 128

enum {
    MFD_NONE = 0,
    MFD_SHM  = 1,
    MFD_EP   = 2,
    MFD_KROOT = 3,
    MFD_KFILE = 4
};

typedef struct mock_shm {
    int used;
    int refcount;
    uint32_t size;
    uint8_t *mem;
} mock_shm_t;

typedef struct mock_fd {
    int kind;
    int obj_idx;
    int fd_flags;   /* FD_CLOEXEC */
    int fl_flags;   /* O_NONBLOCK */
    int dir_pos;    /* for MFD_KROOT */
} mock_fd_t;

static mock_shm_t g_shms[MOCK_SHM_MAX];
static mock_fd_t g_kfds[MOCK_FD_MAX];
static fssrv_state_t *g_active_srv;
static int g_srv_dead;
static int g_mock_pid = 100;
static int g_mock_uid = 0;
static int g_mock_gid = 0;

/* The caller credential fssrv_core_handle authorizes with. */
static void mock_caller_cred(cred_t *c)
{
    memset(c, 0, sizeof(*c));
    c->uid = c->euid = (uid_t)g_mock_uid;
    c->gid = c->egid = (gid_t)g_mock_gid;
}
static int g_alive_pids[16];
static int g_alive_count;
static uint64_t g_rng_state = 0xA1B2C3D4E5F60718ULL;
static char g_mock_kcwd[256] = "/";
static int g_fork_return_pid = -999; /* set by test before fs_libc_fork() */
static char g_last_exec_env[16][512];
static int g_last_exec_envc;

static void mock_alive_set(const int *pids, int count)
{
    g_alive_count = count;
    for (int i = 0; i < count && i < 16; i++)
        g_alive_pids[i] = pids[i];
}

static uint64_t mock_rand64(void *ctx)
{
    (void)ctx;
    g_rng_state ^= g_rng_state << 13;
    g_rng_state ^= g_rng_state >> 7;
    g_rng_state ^= g_rng_state << 17;
    return g_rng_state;
}

static int g_mock_flush_fail;

static int mock_flush(void *ctx)
{
    ram_disk_t *rd = ctx;
    if (!rd)
        return 0;
    rd->flush_calls++;
    return g_mock_flush_fail ? -EIO : 0;
}

static int mock_pid_alive(void *ctx, int pid)
{
    (void)ctx;
    for (int i = 0; i < g_alive_count; i++)
    {
        if (g_alive_pids[i] == pid)
            return 1;
    }
    return 0;
}

static int mock_take_blk_errno(void *ctx)
{
    ram_disk_t *rd = ctx;
    if (!rd)
        return 0;
    int e = rd->last_err;
    rd->last_err = 0;
    return e;
}

static const fssrv_ops_t g_mock_ops = {
    .rand64           = mock_rand64,
    .flush            = mock_flush,
    .pid_alive        = mock_pid_alive,
    .take_block_errno = mock_take_blk_errno,
};

typedef struct mock_map {
    int used;
    int shm_idx;
    void *va;
} mock_map_t;

static mock_map_t g_maps[64];

static void mock_os_reset(void)
{
    fs_client_reset();
    for (int i = 0; i < 64; i++)
    {
        if (g_maps[i].used)
        {
            free(g_maps[i].va);
            g_maps[i].used = 0;
        }
    }
    for (int i = 0; i < MOCK_SHM_MAX; i++)
    {
        if (g_shms[i].used && g_shms[i].mem)
            free(g_shms[i].mem);
    }
    memset(g_shms, 0, sizeof(g_shms));
    memset(g_kfds, 0, sizeof(g_kfds));
    g_srv_dead = 0;
    g_mock_pid = 100;
    g_mock_uid = 0;
    g_mock_gid = 0;
    g_mock_flush_fail = 0;
    strcpy(g_mock_kcwd, "/");
    g_last_exec_envc = 0;
    int pids[] = { 100 };
    mock_alive_set(pids, 1);
    fs_libc_bypass(0);
    __libc_init(NULL);
}

static int alloc_kfd(int kind, int obj_idx)
{
    for (int i = 3; i < MOCK_FD_MAX; i++)
    {
        if (g_kfds[i].kind == MFD_NONE)
        {
            memset(&g_kfds[i], 0, sizeof(g_kfds[i]));
            g_kfds[i].kind = kind;
            g_kfds[i].obj_idx = obj_idx;
            return i;
        }
    }
    errno = EMFILE;
    return -1;
}

static int alloc_shm_fd(uint32_t size)
{
    for (int i = 0; i < MOCK_SHM_MAX; i++)
    {
        if (!g_shms[i].used)
        {
            g_shms[i].used = 1;
            g_shms[i].refcount = 1;
            g_shms[i].size = size;
            g_shms[i].mem = calloc(1, size);
            int fd = alloc_kfd(MFD_SHM, i);
            if (fd < 0)
            {
                free(g_shms[i].mem);
                memset(&g_shms[i], 0, sizeof(g_shms[i]));
                return -1;
            }
            return fd;
        }
    }
    errno = ENOMEM;
    return -1;
}

/* Mocked syscalls required by libc/src/fsclient.c (with -DFSCLIENT_HOST_TEST). */
int mupix_getpid(void) { return g_mock_pid; }
int mupix_getuid(void) { return g_mock_uid; }
int mupix_getgid(void) { return g_mock_gid; }

static int registry_fd = -1;
int service_registry_fd(void) { return registry_fd; }
void service_set_registry(int fd) { registry_fd = fd; }

int service_open(const char *name, unsigned int access)
{
    (void)access;
    if (!g_active_srv || g_srv_dead || strcmp(name, "fs") != 0)
    {
        errno = ENOENT;
        return -1;
    }
    return alloc_kfd(MFD_EP, 1);
}

int shm_create(unsigned int size)
{
    return alloc_shm_fd(size);
}

int shm_size(int fd)
{
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_SHM)
    {
        errno = EINVAL;
        return -1;
    }
    return (int)g_shms[g_kfds[fd].obj_idx].size;
}

void *mupix_mmap(void *addr, size_t len, int prot, int flags, int fd, int off)
{
    (void)addr; (void)prot; (void)flags; (void)fd; (void)off;
    void *p = calloc(1, len ? len : 4096u);
    return p ? p : (void *)(intptr_t)-1;
}

int mupix_munmap(void *addr, size_t len)
{
    /* map_page() immediately calls shm_map(fd, hint, ...) on this buffer,
     * and shm_unmap() frees it when the SHM mapping is released. */
    (void)addr; (void)len;
    return 0;
}

/* Map SHM fd directly onto its host allocation (fsclient calls shm_map(fd, hint)). */
/* Wait: fsclient map_page() uses the returned hint pointer! So make mmap return
 * the actual SHM pointer? No, map_page calls mmap BEFORE knowing fd, then
 * munmap(hint), then shm_map(fd, hint). So we can't return a different pointer
 * from shm_map unless mmap returned a real writable page or we mirror via mremap!
 * Even simpler: use POSIX mmap/munmap? No — a tiny fixed pool of real 4 KiB
 * buffers with a map table where shm_map copies in/out? Wait: fsclient writes
 * into client->page AFTER shm_map and BEFORE ipc_call_v2, and reads AFTER
 * ipc_call_v2! So we just keep a table of mapped (va -> shm_idx) and allocate
 * a 4 KiB buffer in mupix_mmap, free in shm_unmap, and ipc_call_v2 uses the
 * SAME buffer directly! */
int shm_map(int fd, void *vaddr, unsigned int flags)
{
    (void)flags;
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_SHM || !vaddr)
    {
        errno = EINVAL;
        return -1;
    }
    int idx = g_kfds[fd].obj_idx;
    /* Point the mock_shm's backing mem to vaddr or copy token contents into vaddr! */
    for (int i = 0; i < 64; i++)
    {
        if (!g_maps[i].used)
        {
            g_maps[i].used = 1;
            g_maps[i].shm_idx = idx;
            g_maps[i].va = vaddr;
            memcpy(vaddr, g_shms[idx].mem, g_shms[idx].size);
            return 0;
        }
    }
    errno = ENOMEM;
    return -1;
}

int shm_unmap(void *vaddr)
{
    for (int i = 0; i < 64; i++)
    {
        if (g_maps[i].used && g_maps[i].va == vaddr)
        {
            int idx = g_maps[i].shm_idx;
            if (g_shms[idx].used && g_shms[idx].mem)
                memcpy(g_shms[idx].mem, vaddr, g_shms[idx].size);
            g_maps[i].used = 0;
            free(vaddr);
            return 0;
        }
    }
    return 0;
}

int ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    if (ep_fd < 0 || ep_fd >= MOCK_FD_MAX || g_kfds[ep_fd].kind != MFD_EP)
    {
        errno = EBADF;
        return -1;
    }
    if (!g_active_srv || g_srv_dead)
    {
        errno = EPIPE;
        return -1;
    }

    uint8_t *buf = NULL;
    uint32_t buf_size = 0;
    int shm_idx = -1;
    void *mapped_va = NULL;

    if (msg->cap_fd >= 0)
    {
        if (msg->cap_fd >= MOCK_FD_MAX || g_kfds[msg->cap_fd].kind != MFD_SHM)
        {
            errno = EINVAL;
            return -1;
        }
        shm_idx = g_kfds[msg->cap_fd].obj_idx;
        /* Sync any client mapping of this SHM into backing storage. */
        for (int i = 0; i < 64; i++)
        {
            if (g_maps[i].used && g_maps[i].shm_idx == shm_idx)
            {
                mapped_va = g_maps[i].va;
                memcpy(g_shms[shm_idx].mem, mapped_va, g_shms[shm_idx].size);
                break;
            }
        }
        buf = g_shms[shm_idx].mem;
        buf_size = g_shms[shm_idx].size;
    }

    fssrv_reply_t rep;
    cred_t caller;
    mock_caller_cred(&caller);
    fssrv_core_handle(g_active_srv, msg->words, buf, buf_size, &caller, &rep);

    /* Sync server writes back into the client's mapped page. */
    if (mapped_va && shm_idx >= 0)
        memcpy(mapped_va, g_shms[shm_idx].mem, g_shms[shm_idx].size);

    msg->words[0] = (uint64_t)(int64_t)rep.status;
    msg->words[1] = rep.word1;
    msg->words[2] = rep.word2;
    msg->words[3] = rep.word3;
    msg->cap_fd = -1;

    if (rep.status >= 0 && rep.emit_token)
    {
        int tok_fd = alloc_shm_fd(FS_IPC_BUF_SIZE);
        if (tok_fd < 0)
        {
            errno = ENOMEM;
            return -1;
        }
        memcpy(g_shms[g_kfds[tok_fd].obj_idx].mem, &rep.token,
               sizeof(rep.token));
        msg->cap_fd = tok_fd;
    }
    return 0;
}

/* Raw kernel syscall mocks (__k_*) used by fsclient.c under FSCLIENT_HOST_TEST. */
int __k_open(const char *p, int flags)
{
    (void)flags;
    if (strcmp(p, "/") == 0)
        return alloc_kfd(MFD_KROOT, 0);
    if (strcmp(p, "/init") == 0)
        return alloc_kfd(MFD_KFILE, 0);
    errno = ENOENT;
    return -1;
}

int __k_read(int fd, void *buf, int n)
{
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_KFILE)
    {
        errno = EBADF;
        return -1;
    }
    const char *s = "ELF";
    int k = n < 3 ? n : 3;
    memcpy(buf, s, (size_t)k);
    return k;
}

int __k_write(int fd, const void *buf, int n)
{
    (void)buf;
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_KFILE)
    {
        errno = EBADF;
        return -1;
    }
    return n;
}

int __k_close(int fd)
{
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind == MFD_NONE)
    {
        errno = EBADF;
        return -1;
    }
    if (g_kfds[fd].kind == MFD_SHM)
    {
        int idx = g_kfds[fd].obj_idx;
        if (--g_shms[idx].refcount == 0)
        {
            for (int i = 0; i < 64; i++)
            {
                if (g_maps[i].used && g_maps[i].shm_idx == idx)
                {
                    free(g_maps[i].va);
                    g_maps[i].used = 0;
                }
            }
            free(g_shms[idx].mem);
            memset(&g_shms[idx], 0, sizeof(g_shms[idx]));
        }
    }
    g_kfds[fd].kind = MFD_NONE;
    return 0;
}

int __k_readdir(int fd, char *name, int cap)
{
    (void)cap;
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_KROOT)
    {
        errno = EBADF;
        return -1;
    }
    if (g_kfds[fd].dir_pos == 0)
    {
        g_kfds[fd].dir_pos = 1;
        strcpy(name, "init");
        return 0;
    }
    errno = ENOENT;
    return -1;
}

int __k_getdents64(int fd, void *buf, int len)
{
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind != MFD_KROOT)
    {
        errno = ENOTDIR;
        return -1;
    }
    if (g_kfds[fd].dir_pos > 0)
        return 0;
    struct dirent64 *d = buf;
    const uint16_t rl = 32;
    if (len < rl)
    {
        errno = EINVAL;
        return -1;
    }
    d->d_ino = 1;
    d->d_off = 1;
    d->d_reclen = rl;
    d->d_type = 0;
    strcpy(d->d_name, "init");
    g_kfds[fd].dir_pos = 1;
    return rl;
}

int __k_stat(const char *p, struct mupix_stat *st)
{
    memset(st, 0, sizeof(*st));
    if (strcmp(p, "/") == 0)
    {
        st->ino = 1;
        st->type = M_S_IFDIR;
        st->mode = 0755;
        st->nlink = 1;
        return 0;
    }
    if (strcmp(p, "/init") == 0)
    {
        st->ino = 2;
        st->type = M_S_IFREG;
        st->size = 42;
        st->mode = 0755;
        st->nlink = 1;
        return 0;
    }
    errno = ENOENT;
    return -1;
}

int __k_unlink(const char *p) { (void)p; errno = EROFS; return -1; }
int __k_mkdir(const char *p)  { (void)p; errno = EROFS; return -1; }
int __k_lseek(int fd, int off, int whence)
{
    (void)fd; (void)off; (void)whence;
    errno = ESPIPE;
    return -1;
}
int __k_fstat(int fd, struct mupix_stat *st)
{
    (void)fd; (void)st;
    errno = EBADF;
    return -1;
}

static int mock_dup_into(int oldfd, int min_or_target, int exact, int cloexec)
{
    if (oldfd < 0 || oldfd >= MOCK_FD_MAX || g_kfds[oldfd].kind == MFD_NONE)
    {
        errno = EBADF;
        return -1;
    }
    int dst = -1;
    if (exact)
    {
        if (min_or_target < 0 || min_or_target >= MOCK_FD_MAX)
        {
            errno = EBADF;
            return -1;
        }
        if (min_or_target == oldfd)
            return oldfd;
        if (g_kfds[min_or_target].kind != MFD_NONE)
            __k_close(min_or_target);
        dst = min_or_target;
    }
    else
    {
        for (int i = min_or_target < 0 ? 0 : min_or_target; i < MOCK_FD_MAX; i++)
        {
            if (g_kfds[i].kind == MFD_NONE)
            {
                dst = i;
                break;
            }
        }
        if (dst < 0)
        {
            errno = EMFILE;
            return -1;
        }
    }
    g_kfds[dst] = g_kfds[oldfd];
    g_kfds[dst].fd_flags = cloexec ? M_FD_CLOEXEC : 0;
    if (g_kfds[dst].kind == MFD_SHM)
        g_shms[g_kfds[dst].obj_idx].refcount++;
    return dst;
}

int __k_dup(int fd) { return mock_dup_into(fd, 3, 0, 0); }
int __k_dup2(int oldfd, int newfd) { return mock_dup_into(oldfd, newfd, 1, 0); }
int __k_dup3(int oldfd, int newfd, int flags)
{
    if (oldfd == newfd)
    {
        errno = EINVAL;
        return -1;
    }
    return mock_dup_into(oldfd, newfd, 1, (flags & M_O_CLOEXEC) != 0);
}

int __k_fcntl(int fd, int cmd, int arg)
{
    if (fd < 0 || fd >= MOCK_FD_MAX || g_kfds[fd].kind == MFD_NONE)
    {
        errno = EBADF;
        return -1;
    }
    switch (cmd)
    {
    case M_F_DUPFD:         return mock_dup_into(fd, arg, 0, 0);
    case M_F_DUPFD_CLOEXEC: return mock_dup_into(fd, arg, 0, 1);
    case M_F_GETFD:         return g_kfds[fd].fd_flags;
    case M_F_SETFD:         g_kfds[fd].fd_flags = arg & M_FD_CLOEXEC; return 0;
    case M_F_GETFL:         return g_kfds[fd].fl_flags;
    case M_F_SETFL:         g_kfds[fd].fl_flags = arg & M_O_NONBLOCK; return 0;
    default: errno = EINVAL; return -1;
    }
}

int __k_chdir(const char *p)
{
    if (strcmp(p, "/") == 0)
    {
        strcpy(g_mock_kcwd, "/");
        return 0;
    }
    errno = ENOENT;
    return -1;
}

int __k_getcwd(char *buf, size_t size)
{
    if (strlen(g_mock_kcwd) + 1 > size)
    {
        errno = ERANGE;
        return -1;
    }
    strcpy(buf, g_mock_kcwd);
    return 0;
}

int __k_fchdir(int fd)
{
    if (fd >= 0 && fd < MOCK_FD_MAX && g_kfds[fd].kind == MFD_KROOT)
    {
        strcpy(g_mock_kcwd, "/");
        return 0;
    }
    errno = ENOTDIR;
    return -1;
}

int __k_openat(int dirfd, const char *p, int flags, int mode)
{
    (void)mode;
    if (dirfd != M_AT_FDCWD)
    {
        errno = EBADF;
        return -1;
    }
    return __k_open(p, flags);
}

int __k_fork(void)
{
    if (g_fork_return_pid == -1)
    {
        errno = ENOMEM;
        return -1;
    }
    return g_fork_return_pid;
}

int __k_execve(const char *p, char *const a[], char *const e[])
{
    (void)p; (void)a;
    g_last_exec_envc = 0;
    if (e)
    {
        for (int i = 0; e[i] && g_last_exec_envc < 16; i++)
        {
            strncpy(g_last_exec_env[g_last_exec_envc], e[i], 511);
            g_last_exec_env[g_last_exec_envc][511] = '\0';
            g_last_exec_envc++;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static void test_partition_formats(void)
{
    printf("1. Partition formats (superfloppy, MBR, extended MBR, GPT, corrupt)\n");

    /* 1a. Superfloppy FAT32 */
    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);
    fssrv_state_t srv;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init superfloppy");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount superfloppy FAT32");
    CHECK_EQ(SRV_VOL(srv).mount_sec.uid, 0, "mount uid defaults to 0");
    CHECK_EQ(SRV_VOL(srv).mount_sec.gid, 0, "mount gid defaults to 0");
    CHECK_EQ(SRV_VOL(srv).mount_sec.file_mode, 0644, "fmask=0133 synthesizes files 0644");
    CHECK_EQ(SRV_VOL(srv).mount_sec.dir_mode, 0755, "dmask=0022 synthesizes dirs 0755");
    CHECK_EQ(SRV_VOL(srv).mount_sec.flags, 0, "no mount flags by default");
    CHECK(SRV_VOL(srv).mounted && !SRV_VOL(srv).read_only, "superfloppy mounted rw");
    CHECK((SRV_VOL(srv).mount_sec.flags & MS_RDONLY) == 0, "rw mount has no MS_RDONLY");
    CHECK(strcmp(SRV_VOL(srv).desc, "superfloppy") == 0, "desc is superfloppy");

    /* FAT32 synthesis: mode-derived ACL, ACL writes unsupported (K10). */
    acl_t *acl = NULL;
    CHECK_EQ(fssrv_acl_get(&srv, FS_S_IFREG, 0, &acl), 0, "FAT32 acl_get");
    CHECK(acl != NULL && acl->n == 3, "FAT32 acl_get returns three entries");
    if (acl) {
        CHECK_EQ(acl_to_mode(acl), 0644, "FAT32 file ACL matches mode 0644");
        acl_put(acl);
    }
    CHECK_EQ(fssrv_acl_get(&srv, FS_S_IFDIR, 0, &acl), 0, "FAT32 dir acl_get");
    if (acl) {
        CHECK_EQ(acl_to_mode(acl), 0755, "FAT32 dir ACL matches mode 0755");
        acl_put(acl);
    }
    CHECK_EQ(fssrv_acl_set(&srv, NULL), -ENOTSUP,
             "FAT32 acl_set is -ENOTSUP");
    ram_disk_free(&rd);

    /* 1b. MBR primary partition 1 at LBA 2048 */
    ram_disk_init(&rd, 2048u + TEST_FAT32_SECS + 128u, 0);
    wr16(rd.data + 510, 0xAA55);
    uint8_t *e0 = rd.data + 446;
    e0[4] = 0x0C; /* FAT32 LBA */
    wr32(e0 + 8, 2048);
    wr32(e0 + 12, TEST_FAT32_SECS);
    format_fat32(rd.data, 2048, TEST_FAT32_SECS);
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init MBR");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount MBR primary");
    CHECK(strstr(SRV_VOL(srv).desc, "MBR partition 1") != NULL, "desc mentions MBR partition 1");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 2, 0), -ENOENT, "out-of-range --partition 2 fails -ENOENT");
    ram_disk_free(&rd);

    /* 1c. MBR extended logical partition */
    ram_disk_init(&rd, 2048u + TEST_FAT32_SECS + 128u, 0);
    wr16(rd.data + 510, 0xAA55);
    e0 = rd.data + 446;
    e0[4] = 0x0F; /* Extended LBA */
    wr32(e0 + 8, 1024);
    wr32(e0 + 12, 1024u + TEST_FAT32_SECS + 64u);
    uint8_t *ebr = rd.data + 1024 * 512u;
    wr16(ebr + 510, 0xAA55);
    ebr[446 + 4] = 0x0C;
    wr32(ebr + 446 + 8, 1024);  /* relative to EBR -> LBA 2048 */
    wr32(ebr + 446 + 12, TEST_FAT32_SECS);
    format_fat32(rd.data, 2048, TEST_FAT32_SECS);
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init EBR");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount MBR extended logical FAT32");
    ram_disk_free(&rd);

    /* 1d. GPT with 2 FAT32 partitions + explicit --partition 1 vs 2 + corrupt CRC */
    const uint32_t p1_lba = 2048u;
    const uint32_t p2_lba = p1_lba + TEST_FAT32_SECS;
    const uint32_t gpt_secs = p2_lba + TEST_FAT32_SECS + 128u;
    ram_disk_init(&rd, gpt_secs, 0);
    /* Protective MBR */
    wr16(rd.data + 510, 0xAA55);
    rd.data[446 + 4] = 0xEE;
    wr32(rd.data + 446 + 8, 1);
    wr32(rd.data + 446 + 12, gpt_secs - 1u);

    /* GPT partition entries at LBA 2 (128 entries * 128 bytes = 32 sectors) */
    uint8_t *ents = rd.data + 2 * 512u;
    static const uint8_t basic_data_guid[16] = {
        0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
        0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
    };
    /* Partition 1 */
    memcpy(ents + 0, basic_data_guid, 16);
    ents[16] = 1;
    wr64(ents + 32, p1_lba);
    wr64(ents + 40, p1_lba + TEST_FAT32_SECS - 1u);
    wr16(ents + 56, 'F'); wr16(ents + 58, '1');
    /* Partition 2 */
    memcpy(ents + 128, basic_data_guid, 16);
    ents[128 + 16] = 2;
    wr64(ents + 128 + 32, p2_lba);
    wr64(ents + 128 + 40, p2_lba + TEST_FAT32_SECS - 1u);
    wr16(ents + 128 + 56, 'D'); wr16(ents + 128 + 58, '2');

    format_fat32(rd.data, p1_lba, TEST_FAT32_SECS);
    format_fat32(rd.data, p2_lba, TEST_FAT32_SECS);

    uint8_t *hdr = rd.data + 512u;
    memcpy(hdr, "EFI PART", 8);
    wr32(hdr + 8, 0x00010000u);
    wr32(hdr + 12, 92);
    wr64(hdr + 24, 1);
    wr64(hdr + 32, gpt_secs - 1u);
    wr64(hdr + 40, 34);
    wr64(hdr + 48, gpt_secs - 34u);
    wr64(hdr + 72, 2);
    wr32(hdr + 80, 128);
    wr32(hdr + 84, 128);
    wr32(hdr + 88, crc32_ieee(ents, 128u * 128u));
    wr32(hdr + 16, 0);
    wr32(hdr + 16, crc32_ieee(hdr, 92));

    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init GPT p1");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 1, 0), 0, "mount GPT partition 1");
    CHECK(strstr(SRV_VOL(srv).desc, "GPT partition 1") != NULL, "desc is GPT partition 1");

    CHECK_EQ(fssrv_core_init(&srv, "/data", &g_mock_ops, &rd), 0, "init GPT p2");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 2, 0), 0, "mount GPT partition 2");
    CHECK(strstr(SRV_VOL(srv).desc, "GPT partition 2") != NULL, "desc is GPT partition 2");
    CHECK(strcmp(srv.mount_path, "/data") == 0, "mount path /data");

    /* Corrupt GPT header CRC -> controlled -EIO */
    hdr[20] ^= 0xFF;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init corrupt GPT");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), -EIO, "corrupt GPT CRC rejected with -EIO");
    CHECK(!SRV_VOL(srv).mounted, "unmounted after corrupt GPT");

    /* Corrupt protective MBR signature (not EFI PART) -> controlled -EIO */
    hdr[0] = 'X';
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), -EIO, "corrupt protective MBR rejected with -EIO");
    ram_disk_free(&rd);

    /* 1e. Zeroed disk -> -ENODEV */
    ram_disk_init(&rd, 4096, 0);
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init zeroed");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), -ENODEV, "zeroed disk fails -ENODEV");
    ram_disk_free(&rd);
}

static void test_ro_and_permissions(void)
{
    printf("2. Read-only volumes (--ro / device RO) and Unix DAC permissions\n");

    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);

    /* First create a file as root on RW volume. */
    fssrv_state_t srv;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init rw");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount rw");
    g_active_srv = &srv;
    mock_os_reset();

    int fd = fs_libc_open("/disk/seed.txt", M_O_CREAT | M_O_RDWR);
    CHECK(fd >= 0, "seed create");
    CHECK_EQ(fs_libc_write(fd, "hello", 5), 5, "seed write");
    CHECK_EQ(fs_libc_close(fd), 0, "seed close");

    /* Non-root uid=1000: reads & stat allowed, mutations denied with -EACCES. */
    g_mock_uid = 1000;
    fd = fs_libc_open("/disk/seed.txt", M_O_RDONLY);
    CHECK(fd >= 0, "uid=1000 can open RO");
    char buf[16] = {0};
    CHECK_EQ(fs_libc_read(fd, buf, 5), 5, "uid=1000 can read");
    CHECK_EQ(fs_libc_close(fd), 0, "uid=1000 close");
    CHECK(fs_libc_open("/disk/seed.txt", M_O_WRONLY) < 0 && errno == EACCES,
          "uid=1000 write open -> EACCES");
    CHECK(fs_libc_open("/disk/new.txt", M_O_CREAT | M_O_RDWR) < 0 && errno == EACCES,
          "uid=1000 create -> EACCES");
    CHECK(fs_libc_mkdir("/disk/sub") < 0 && errno == EACCES, "uid=1000 mkdir -> EACCES");
    CHECK(fs_libc_unlink("/disk/seed.txt") < 0 && errno == EACCES, "uid=1000 unlink -> EACCES");
    g_mock_uid = 0;

    /* Remount with --ro (force_ro = 1): all mutations return -EROFS even for root! */
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init --ro");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 1), 0, "mount --ro");
    CHECK((SRV_VOL(srv).mount_sec.flags & MS_RDONLY) != 0, "ro mount records MS_RDONLY");
    mock_os_reset();
    CHECK(fs_is_mounted() && fs_is_readonly(), "client sees mounted + RO");

    fd = fs_libc_open("/disk/seed.txt", M_O_RDONLY);
    CHECK(fd >= 0, "RO mount allows open O_RDONLY");
    memset(buf, 0, sizeof(buf));
    CHECK_EQ(fs_libc_read(fd, buf, 5), 5, "RO mount allows read");
    CHECK(memcmp(buf, "hello", 5) == 0, "RO read matches seed");
    CHECK_EQ(fs_libc_close(fd), 0, "RO close");

    CHECK(fs_libc_open("/disk/seed.txt", M_O_RDWR) < 0 && errno == EROFS,
          "RO mount open O_RDWR -> EROFS");
    CHECK(fs_libc_open("/disk/no.txt", M_O_CREAT | M_O_WRONLY) < 0 && errno == EROFS,
          "RO mount create -> EROFS");
    CHECK(fs_libc_mkdir("/disk/nope") < 0 && errno == EROFS, "RO mount mkdir -> EROFS");
    CHECK(fs_libc_unlink("/disk/seed.txt") < 0 && errno == EROFS, "RO mount unlink -> EROFS");

    /* Device-level read-only (dev.write == NULL) -> also EROFS. */
    rd.dev.write = NULL;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init dev RO");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount dev RO");
    CHECK(SRV_VOL(srv).read_only == 1, "device without write callback forces RO");

    /* An explicit rw policy on a read-only transport is -EROFS at open
     * (plan 0.10-03 B7), never a silent downgrade. */
    mount_sec_t rw_sec;
    memset(&rw_sec, 0, sizeof(rw_sec));
    rw_sec.file_mode = 0644;
    rw_sec.dir_mode = 0755;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init explicit rw");
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, &rw_sec, "block",
                                    NULL, NULL),
             -EROFS, "explicit rw on a read-only device -> -EROFS");
    CHECK(fssrv_core_current(&srv) == NULL, "no volume left after the rw refusal");

    rw_sec.flags = MS_RDONLY;
    uint32_t vid = 0;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init explicit ro");
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, &rw_sec, "block",
                                    NULL, &vid),
             0, "explicit ro on a read-only device succeeds");
    CHECK(vid != 0, "volume id assigned");

    /* Refcount: reopening the same dev/partition shares the id and the
     * volume stays mounted until the last close. */
    uint32_t vid2 = 0;
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, &rw_sec, "block",
                                    NULL, &vid2),
             0, "reopen the same volume");
    CHECK_EQ(vid2, vid, "reopen returns the same volume id");
    CHECK_EQ(fssrv_core_close_volume(&srv, vid), 0, "first close");
    CHECK(fssrv_core_select(&srv, vid) != NULL, "volume survives the first close");
    CHECK_EQ(fssrv_core_close_volume(&srv, vid), 0, "last close");
    CHECK(fssrv_core_select(&srv, vid) == NULL, "volume detached after the last close");
    CHECK_EQ(fssrv_core_close_volume(&srv, vid), -ENODEV, "close of a retired volume");

    /* Two volumes in one server keep their own mount policy. */
    rd.dev.write = ram_write;
    mount_sec_t sec_b;
    memset(&sec_b, 0, sizeof(sec_b));
    sec_b.file_mode = 0777;
    sec_b.dir_mode = 0777;
    uint32_t id_a = 0;
    uint32_t id_b = 0;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init two volumes");
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, &rw_sec, "block",
                                    NULL, &id_a),
             0, "volume A mounted");
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, &sec_b, "other",
                                    NULL, &id_b),
             0, "volume B mounted");
    CHECK(id_a != id_b, "two volumes have distinct ids");
    CHECK_EQ(fssrv_core_select(&srv, id_a)->mount_sec.file_mode, 0644,
             "volume A keeps its policy");
    CHECK_EQ(fssrv_core_select(&srv, id_b)->mount_sec.file_mode, 0777,
             "volume B keeps its policy");
    CHECK_EQ(fssrv_core_close_volume(&srv, id_a), 0, "close A");
    CHECK(fssrv_core_select(&srv, id_b) != NULL, "B survives A's close");
    CHECK_EQ(fssrv_core_close_volume(&srv, id_b), 0, "close B");

    g_active_srv = NULL;
    ram_disk_free(&rd);
}

/*
 * Two handles opened on one file before either writes: O_APPEND must place
 * each write at the *current* end of file (re-read from the directory
 * entry), not at the size cached at open time, or the second write
 * overwrites the first.
 */
static void test_append_two_handles(void)
{
    printf("2b. O_APPEND is atomic across two open handles\n");

    ram_disk_t rd;
    fssrv_state_t srv;
    char buf[8] = {0};

    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init append");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount append");
    g_active_srv = &srv;
    mock_os_reset();

    int seed = fs_libc_open("/disk/log.txt", M_O_CREAT | M_O_WRONLY);
    CHECK(seed >= 0, "create log.txt");
    CHECK_EQ(fs_libc_write(seed, "A", 1), 1, "seed A");
    CHECK_EQ(fs_libc_close(seed), 0, "close seed");

    int a = fs_libc_open("/disk/log.txt", M_O_WRONLY | M_O_APPEND);
    int b = fs_libc_open("/disk/log.txt", M_O_WRONLY | M_O_APPEND);
    CHECK(a >= 0 && b >= 0, "open two append handles");
    CHECK_EQ(fs_libc_write(a, "B", 1), 1, "append B");
    CHECK_EQ(fs_libc_write(b, "C", 1), 1, "append C");
    CHECK_EQ(fs_libc_close(a), 0, "close a");
    CHECK_EQ(fs_libc_close(b), 0, "close b");

    int r = fs_libc_open("/disk/log.txt", M_O_RDONLY);
    CHECK(r >= 0, "reopen log.txt");
    CHECK_EQ(fs_libc_read(r, buf, sizeof buf), 3, "read back three bytes");
    CHECK(memcmp(buf, "ABC", 3) == 0, "both appends survived (ABC)");
    CHECK_EQ(fs_libc_close(r), 0, "close reader");

    g_active_srv = NULL;
    ram_disk_free(&rd);
}

static void test_posix_lifecycle_and_custom_mount(void)
{
    printf("3. Full POSIX bridge: /mnt/data mount, cwd, dup, fork, execve, getdents64\n");

    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);

    fssrv_state_t srv;
    CHECK_EQ(fssrv_core_init(&srv, "/mnt/data", &g_mock_ops, &rd), 0, "init /mnt/data");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount /mnt/data");
    g_active_srv = &srv;
    mock_os_reset();

    CHECK(fs_available() && fs_is_mounted(), "service discovered");
    const char *mp = fs_mount_path();
    CHECK(mp != NULL && strcmp(mp, "/mnt/data") == 0, "custom mount path /mnt/data");

    /* Root dir listing synthesizes top component "mnt". */
    int rfd = fs_libc_open("/", M_O_RDONLY);
    CHECK(rfd >= 0, "open /");
    char dname[64];
    int saw_init = 0, saw_mnt = 0;
    while (fs_libc_readdir(rfd, dname, sizeof(dname)) == 0)
    {
        if (strcmp(dname, "init") == 0) saw_init = 1;
        if (strcmp(dname, "mnt") == 0) saw_mnt = 1;
    }
    CHECK(saw_init && saw_mnt, "readdir / includes init and synthetic mount 'mnt'");
    CHECK_EQ(fs_libc_close(rfd), 0, "close /");

    /* Intermediate synthetic parent stat & chdir. */
    struct mupix_stat st;
    CHECK_EQ(fs_libc_stat("/mnt", &st), 0, "stat /mnt synthetic parent");
    CHECK_EQ(st.type, M_S_IFDIR, "/mnt is dir");
    CHECK_EQ(fs_libc_chdir("/mnt"), 0, "chdir /mnt");
    char cwd[128];
    CHECK(fs_libc_getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/mnt") == 0,
          "getcwd == /mnt");

    /* Relative chdir into mount & mkdir/create/relative openat. */
    CHECK_EQ(fs_libc_chdir("data"), 0, "relative chdir data -> /mnt/data");
    CHECK(fs_libc_getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/mnt/data") == 0,
          "getcwd == /mnt/data");
    CHECK_EQ(fs_libc_mkdir("work"), 0, "relative mkdir work");
    CHECK_EQ(fs_libc_chdir("work"), 0, "relative chdir work");
    CHECK(fs_libc_getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/mnt/data/work") == 0,
          "getcwd == /mnt/data/work");

    int fd = fs_libc_openat(M_AT_FDCWD, "note.txt", M_O_CREAT | M_O_RDWR, 0644);
    CHECK(fd >= 0, "relative openat note.txt");
    CHECK(fs_libc_openat(99, "note.txt", M_O_RDONLY, 0) < 0 && errno == EBADF,
          "openat non-AT_FDCWD fails EBADF");

    /* Directory-relative operations on a real fssrv dir handle (L4). */
    int at_dfd = fs_libc_open("/mnt/data/work", M_O_RDONLY);
    CHECK(at_dfd >= 0, "open directory handle");
    int afd = fs_libc_openat(at_dfd, "at.txt", M_O_CREAT | M_O_RDWR, 0644);
    CHECK(afd >= 0, "openat relative to dir fd");
    CHECK_EQ(fs_libc_write(afd, "at", 2), 2, "write at.txt");
    CHECK_EQ(fs_libc_fsync(afd), 0, "fsync remote fd");
    CHECK_EQ(fs_libc_close(afd), 0, "close at.txt");
    CHECK_EQ(fs_libc_renameat(at_dfd, "at.txt", at_dfd, "at2.txt"), 0,
             "renameat in one dir");
    CHECK(fs_libc_openat(at_dfd, "at.txt", M_O_RDONLY, 0) < 0 && errno == ENOENT,
          "old name gone after rename");
    afd = fs_libc_openat(at_dfd, "at2.txt", M_O_RDONLY, 0);
    CHECK(afd >= 0, "renamed file opens");
    char abuf[4] = {0};
    CHECK_EQ(fs_libc_read(afd, abuf, 2), 2, "read renamed file");
    CHECK(memcmp(abuf, "at", 2) == 0, "renamed content intact");
    CHECK_EQ(fs_libc_close(afd), 0, "close at2.txt");
    CHECK_EQ(fs_libc_unlinkat(at_dfd, "at2.txt", 0), 0, "unlinkat");
    CHECK_EQ(fs_libc_close(at_dfd), 0, "close directory handle");
    CHECK(fs_libc_renameat(99, "x", 99, "y") < 0 && errno == EBADF,
          "renameat bad dir fd fails EBADF");
    CHECK_EQ(fs_libc_write(fd, "ABCD", 4), 4, "write ABCD");
    CHECK_EQ(fs_libc_lseek(fd, 8, 0 /* SEEK_SET */), 8, "lseek past EOF to 8");
    CHECK_EQ(fs_libc_write(fd, "Z", 1), 1, "write Z at offset 8");
    CHECK_EQ(fs_libc_fstat(fd, &st), 0, "fstat note.txt");
    CHECK_EQ(st.size, 9, "size extended to 9");

    /* Unlink while open -> -EBUSY! */
    CHECK(fs_libc_unlink("note.txt") < 0 && errno == EBUSY,
          "unlink open file rejected with EBUSY");

    /* dup / dup2 / dup3 / fcntl shared offset! */
    int fd2 = fs_libc_dup(fd);
    CHECK(fd2 >= 0 && fd2 != fd, "dup remote fd");
    CHECK_EQ(fs_libc_lseek(fd2, 0, 0), 0, "lseek via dup'd fd");
    char rbuf[16] = {0};
    CHECK_EQ(fs_libc_read(fd, rbuf, 9), 9, "read via original fd sees dup'd offset");
    CHECK(memcmp(rbuf, "ABCD\0\0\0\0Z", 9) == 0, "hole zero-filled + data intact");

    int fd3 = fs_libc_fcntl(fd, M_F_DUPFD_CLOEXEC, 10);
    CHECK(fd3 >= 10, "fcntl F_DUPFD_CLOEXEC >= 10");
    CHECK_EQ(fs_libc_fcntl(fd3, M_F_GETFD, 0), M_FD_CLOEXEC, "F_GETFD has FD_CLOEXEC");
    CHECK_EQ(fs_libc_fcntl(fd, M_F_GETFD, 0), 0, "original fd not CLOEXEC");

    /* dup2 onto another remote fd closes the overwritten one cleanly. */
    int other = fs_libc_open("other.txt", M_O_CREAT | M_O_RDWR);
    CHECK(other >= 0, "open other.txt");
    CHECK_EQ(fs_libc_dup2(fd, other), other, "dup2(fd, other) overwrites remote fd");
    /* other.txt should now have 0 open refs -> unlink succeeds! */
    CHECK_EQ(fs_libc_unlink("other.txt"), 0, "overwritten remote fd closed, unlink ok");
    CHECK_EQ(fs_libc_close(other), 0, "close dup2 target");
    CHECK_EQ(fs_libc_close(fd2), 0, "close dup");

    /* execve propagation: MUPIX_CWD + MUPIX_FS_FDS (fd) + MUPIX_FS_CLOEXEC (fd3)! */
    char *const argv[] = { "/cat", NULL };
    char *const envp[] = { "PATH=/", NULL };
    char *many[62];
    for (int i = 0; i < 61; i++)
        many[i] = "X=1";
    many[61] = NULL;
    CHECK(fs_libc_execve("/cat", argv, many) == -1 && errno == E2BIG,
          "oversize environment rejected without losing entries");
    int copies[32];
    for (int i = 0; i < 32; i++)
    {
        copies[i] = fs_libc_fcntl(fd, M_F_DUPFD_CLOEXEC, 3);
        CHECK(copies[i] >= 0, "create remote CLOEXEC reference");
    }
    CHECK(fs_libc_execve("/cat", argv, envp) == -1 && errno == E2BIG,
          "reject partial remote CLOEXEC list before exec");
    CHECK_EQ(g_last_exec_envc, 0, "failed serialization never reaches kernel exec");
    for (int i = 0; i < 32; i++)
        CHECK_EQ(fs_libc_close(copies[i]), 0, "failed exec preserved remote descriptors");

    CHECK_EQ(fs_libc_execve("/cat", argv, envp), 0, "fs_libc_execve captures env");
    char *exec_env_ptrs[17];
    int saw_cwd = 0, saw_fds = 0, saw_clo = 0;
    for (int i = 0; i < g_last_exec_envc; i++)
    {
        exec_env_ptrs[i] = g_last_exec_env[i];
        if (strcmp(g_last_exec_env[i], "MUPIX_CWD=/mnt/data/work") == 0) saw_cwd = 1;
        if (strncmp(g_last_exec_env[i], "MUPIX_FS_FDS=", 13) == 0) saw_fds = 1;
        if (strncmp(g_last_exec_env[i], "MUPIX_FS_CLOEXEC=", 17) == 0) saw_clo = 1;
    }
    exec_env_ptrs[g_last_exec_envc] = NULL;
    CHECK(saw_cwd && saw_fds && saw_clo, "execve emitted MUPIX_CWD, MUPIX_FS_FDS, MUPIX_FS_CLOEXEC");

    /* Simulate post-exec process: kernel closed CLOEXEC fd3, kept fd. */
    __k_close(fd3);
    __libc_init(exec_env_ptrs);
    /* __libc_init closed fd3 on fssrv; only 1 ref (fd) remains. */
    CHECK(fs_libc_getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/mnt/data/work") == 0,
          "post-exec cwd preserved");
    /* Lazy probe on inherited MXFD token fd! */
    CHECK_EQ(fs_libc_lseek(fd, 0, 0), 0, "post-exec lazy probe + lseek works");
    memset(rbuf, 0, sizeof(rbuf));
    CHECK_EQ(fs_libc_read(fd, rbuf, 4), 4, "post-exec read works");
    CHECK(memcmp(rbuf, "ABCD", 4) == 0, "post-exec read bytes match");

    /* fork() failure rollback: refcount unchanged! */
    g_fork_return_pid = -1;
    CHECK(fs_libc_fork() < 0, "fork error propagates");

    /* Successful fork -> parent & child adopt -> dead-PID sweeper test! */
    g_fork_return_pid = 0; /* simulate child return path */
    g_mock_pid = 200;
    int alive_both[] = { 100, 200 };
    mock_alive_set(alive_both, 2);
    CHECK_EQ(fs_libc_fork(), 0, "child fork path adopts remote fd");

    /* Parent (100) dies while child (200) is alive -> sweeper keeps file open! */
    int alive_child[] = { 200 };
    mock_alive_set(alive_child, 1);
    CHECK_EQ(fssrv_core_sweep_dead(&srv), 0u, "sweeper keeps file while child alive");
    CHECK_EQ(fs_libc_lseek(fd, 0, 0), 0, "child still reads after parent exit");

    /* Child exits cleanly via fs_libc_on_exit() + parent already gone -> ref/sweep! */
    fs_libc_on_exit();
    __k_close(fd);
    int alive_none[] = { 999 };
    mock_alive_set(alive_none, 1);
    (void)fssrv_core_sweep_dead(&srv);
    /* Verify unlink now succeeds (0 open refs). */
    g_mock_pid = 100;
    int alive_root[] = { 100 };
    mock_alive_set(alive_root, 1);
    CHECK_EQ(fs_libc_unlink("note.txt"), 0, "note.txt unlinked after holders exited");

    /* getdents64 on /mnt/data returns "work". */
    int dfd = fs_libc_open("/mnt/data", M_O_RDONLY);
    CHECK(dfd >= 0, "open /mnt/data");
    uint8_t dbuf[256];
    int dn = fs_libc_getdents64(dfd, dbuf, sizeof(dbuf));
    CHECK(dn > 0, "getdents64 /mnt/data > 0");
    struct dirent64 *de = (struct dirent64 *)dbuf;
    CHECK(strcmp(de->d_name, "work") == 0, "getdents64 sees 'work'");
    CHECK_EQ(fs_libc_close(dfd), 0, "close /mnt/data");

    /* chdir back to kernel "/" clears user cwd. */
    CHECK_EQ(fs_libc_chdir("/"), 0, "chdir back to /");
    CHECK(fs_libc_getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/") == 0,
          "getcwd == /");

    g_active_srv = NULL;
    ram_disk_free(&rd);
}

static void test_crash_stale_gen_and_no_write_retry(void)
{
    printf("4. Crash (-EPIPE), stale generation/secret rejection, NO write retry\n");

    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);

    fssrv_state_t srv1, srv2;
    CHECK_EQ(fssrv_core_init(&srv1, "/disk", &g_mock_ops, &rd), 0, "init srv1");
    CHECK_EQ(fssrv_core_mount(&srv1, &rd.dev, 0, 0), 0, "mount srv1");
    g_active_srv = &srv1;
    mock_os_reset();

    int fd = fs_libc_open("/disk/crash.txt", M_O_CREAT | M_O_RDWR);
    CHECK(fd >= 0, "open crash.txt on srv1");
    CHECK_EQ(fs_libc_write(fd, "ok", 2), 2, "write before crash");

    /* 4a. Server crashes -> -EPIPE wakes client immediately! */
    g_srv_dead = 1;
    CHECK(fs_libc_read(fd, (char[8]){0}, 2) < 0 && errno == EPIPE,
          "read on dead server returns -EPIPE");

    /* 4b. New server instance restarts (different server_gen) -> old fd MUST fail! */
    CHECK_EQ(fssrv_core_init(&srv2, "/disk", &g_mock_ops, &rd), 0, "init srv2");
    CHECK_EQ(fssrv_core_mount(&srv2, &rd.dev, 0, 0), 0, "mount srv2");
    CHECK(srv2.server_gen != srv1.server_gen, "new server has fresh server_gen");
    g_active_srv = &srv2;
    g_srv_dead = 0;

    CHECK(fs_libc_read(fd, (char[8]){0}, 2) < 0 && errno == ENODEV,
          "stale handle from dead srv1 rejected by srv2 with ENODEV");
    CHECK(fs_libc_write(fd, "bad", 3) < 0 && errno == ENODEV,
          "stale write handle rejected by srv2 with ENODEV");
    CHECK_EQ(fs_libc_close(fd), 0, "closing stale fd cleans local slot");

    /* Fresh open on srv2 works AND sees persisted "ok"! */
    int fd2 = fs_libc_open("/disk/crash.txt", M_O_RDWR);
    CHECK(fd2 >= 0, "fresh open on srv2 succeeds");
    char checkbuf[8] = {0};
    CHECK_EQ(fs_libc_read(fd2, checkbuf, 2), 2, "read persisted data on srv2");
    CHECK(memcmp(checkbuf, "ok", 2) == 0, "persisted bytes match");

    /* 4c. Block driver dies mid-write (-EPIPE):
     *     - write fails with EPIPE (never automatically retried!)
     *     - fssrv_core_detach() invalidates the volume & open handles! */
    rd.write_calls = 0;
    rd.fail_write_errno = EPIPE;
    CHECK(fs_libc_write(fd2, "uncertain", 9) < 0 && errno == EPIPE,
          "write error propagates EPIPE");
    CHECK_EQ(rd.write_calls, 1, "failed write was NOT automatically retried (calls == 1)");
    CHECK(!SRV_VOL(srv2).mounted, "fssrv detached after fatal block loss");
    CHECK(fs_libc_read(fd2, checkbuf, 2) < 0 && errno == ENODEV,
          "subsequent read on detached volume fails ENODEV");
    CHECK_EQ(fs_libc_close(fd2), 0, "close after detach");

    /* 4d. Forged secret rejected directly at fssrv_core_handle. */
    rd.fail_write_errno = 0;
    CHECK_EQ(fssrv_core_mount(&srv2, &rd.dev, 0, 0), 0, "remount srv2");
    fssrv_reply_t rep;
    uint8_t pbuf[64];
    strcpy((char *)pbuf, "/crash.txt");
    uint64_t open_w[4] = {
        fs_v2_pack_op(FS_OP_OPEN, (uint32_t)strlen("/crash.txt") + 1),
        fs_v2_pack_pair(M_O_RDONLY, 100),
        fs_v2_pack_pair(0, 0),
        0,
    };
    cred_t caller;
    mock_caller_cred(&caller);
    fssrv_core_handle(&srv2, open_w, pbuf, sizeof(pbuf), &caller, &rep);
    CHECK(rep.status >= 0, "direct open ok");
    uint64_t bad_read[4] = {
        fs_v2_pack_op(FS_OP_READ, 2),
        rep.word1,
        rep.word2,
        rep.word3 ^ 1ULL, /* wrong secret */
    };
    fssrv_reply_t bad_rep;
    fssrv_core_handle(&srv2, bad_read, pbuf, sizeof(pbuf), &caller, &bad_rep);
    CHECK_EQ(bad_rep.status, -EBADF, "wrong capability secret rejected with -EBADF");

    g_active_srv = NULL;
    ram_disk_free(&rd);
}

/*
 * Shutdown primitives (plan 0.10-03 B6c, §3.8/B21): SYNC must reach the
 * block flush acknowledgement, UNMOUNT must report open handles with
 * -EBUSY, refuse new opens from then on, and detach on success; data stays
 * on the volume for the next mount.
 */
static void test_sync_and_unmount(void)
{
    printf("5. FS_OP_SYNC flush acknowledgement and FS_OP_UNMOUNT\n");

    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);

    fssrv_state_t srv;
    CHECK_EQ(fssrv_core_init(&srv, "/disk", &g_mock_ops, &rd), 0, "init sync");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount sync");
    g_active_srv = &srv;
    mock_os_reset();

    const uint32_t vid = SRV_VOL(srv).id;
    int fd = fs_libc_open("/disk/sync.txt", M_O_CREAT | M_O_RDWR);
    CHECK(fd >= 0, "create sync.txt");
    CHECK_EQ(fs_libc_write(fd, "durable", 7), 7, "write sync.txt");
    CHECK_EQ(fs_libc_mkdir("/disk/dir"), 0, "mkdir dir");

    /* The file-token form flushes the volume's block transport. */
    int before = rd.flush_calls;
    CHECK_EQ(fs_libc_fsync(fd), 0, "fsync(token) succeeds");
    CHECK(rd.flush_calls > before, "SYNC issued BLOCK_V2_OP_FLUSH");

    /* A failed block flush is a failed SYNC: no silent success. */
    g_mock_flush_fail = 1;
    CHECK(fs_libc_fsync(fd) < 0 && errno == EIO,
          "SYNC reports the block flush failure");
    g_mock_flush_fail = 0;

    fs_client_t c;
    const int ep = alloc_kfd(MFD_EP, 1);
    CHECK(fs_client_init(&c, ep) == 0, "explicit client init");
    c.vol_gen = vid;

    /* The volume-wide form needs no file token. */
    before = rd.flush_calls;
    CHECK_EQ(fs_client_sync_volume(&c, vid), 0, "volume-wide SYNC succeeds");
    CHECK(rd.flush_calls > before, "volume-wide SYNC issued the block flush");

    /* Open handles keep the volume busy but already block new opens. */
    uint32_t handles = 0;
    CHECK(fs_client_unmount(&c, vid, &handles) < 0 && errno == EBUSY,
          "UNMOUNT with open handles is -EBUSY");
    CHECK(handles >= 1, "EBUSY reply reports the open handle count");
    CHECK(fs_client_open(&c, "/late.txt", M_O_CREAT | M_O_RDWR) < 0 &&
              errno == ENODEV,
          "OPEN rejected while the unmount is pending");

    CHECK_EQ(fs_libc_close(fd), 0, "close the last handle");
    CHECK_EQ(fs_client_unmount(&c, vid, &handles), 0,
             "UNMOUNT succeeds after the handles drain");
    CHECK_EQ(handles, 0, "successful UNMOUNT reports no handles");
    CHECK(fs_client_open(&c, "/sync.txt", M_O_RDONLY) < 0 &&
              errno == ENODEV,
          "OPEN after UNMOUNT is -ENODEV");

    /* Mount the same device again: everything survived on the volume. */
    uint32_t vid2 = 0;
    CHECK_EQ(fssrv_core_open_volume(&srv, &rd.dev, 0, 0, NULL, "startup", NULL,
                                   &vid2),
             0, "remount the volume");
    CHECK(vid2 != vid, "remount gets a fresh volume id");
    c.vol_gen = vid2;
    int rfd = fs_client_open(&c, "/sync.txt", M_O_RDONLY);
    CHECK(rfd >= 0, "open sync.txt after remount");
    char buf[16] = {0};
    CHECK_EQ(fs_client_read(&c, rfd, buf, 7), 7, "read after remount");
    CHECK(memcmp(buf, "durable", 7) == 0, "data persisted across unmount/remount");
    CHECK_EQ(fs_client_close(&c, rfd), 0, "close after remount");
    fs_client_destroy(&c);

    fssrv_core_detach(&srv);
    g_active_srv = NULL;
    ram_disk_free(&rd);
}

/* Fix mupix_mmap/munmap to allocate real buffers (declared above). */

/* ------------------------------------------------------------------ */
/* userfs protocol front end (task 02 V5)                              */
/* ------------------------------------------------------------------ */

static void ufs_set_path(ufs_req_t *req, uint8_t *payload, const char *path)
{
    req->path_off = 0;
    req->path_len = (uint32_t)strlen(path) + 1;
    memcpy(payload, path, req->path_len);
}

static void ufs_set_name(ufs_req_t *req, uint8_t *payload, const char *name)
{
    req->data_off = req->path_len;
    req->data_len = (uint32_t)strlen(name) + 1;
    memcpy(payload + req->data_off, name, req->data_len);
}

static void test_userfs_protocol(void)
{
    printf("6. userfs provider protocol front end\n");

    ram_disk_t rd;
    ram_disk_init(&rd, TEST_FAT32_SECS, 0);
    format_fat32(rd.data, 0, TEST_FAT32_SECS);

    fssrv_state_t srv;
    CHECK_EQ(fssrv_core_init(&srv, "/ufs", &g_mock_ops, &rd), 0, "init ufs");
    CHECK_EQ(fssrv_core_mount(&srv, &rd.dev, 0, 0), 0, "mount ufs");
    mock_os_reset();

    cred_t caller;
    memset(&caller, 0, sizeof(caller));
    caller.uid = caller.euid = caller.suid = 0;
    caller.gid = caller.egid = caller.sgid = 0;

    ufs_req_t req;
    ufs_rep_t rep;
    uint8_t payload[512];
    uint8_t out[512];

    /* CREATE /hello.txt */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_CREATE;
    ufs_set_path(&req, payload, "/");
    ufs_set_name(&req, payload, "hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.data_off + req.data_len,
                          &caller, &rep, out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS create hello.txt");
    CHECK_EQ(rep.type, UFS_TYPE_FILE, "created a file");

    /* STAT */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_STAT;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS stat hello.txt");
    CHECK_EQ(rep.size, 0, "new file is empty");

    /* OPEN for write, WRITE, RELEASE */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_OPEN;
    req.flags = UFS_O_WRONLY;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS open for write");
    const uint32_t token = rep.file_id;

    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_WRITE;
    req.file_id = token;
    req.data_off = 0;
    req.data_len = 5;
    memcpy(payload, "hello", 5);
    fssrv_core_handle_ufs(&srv, &req, payload, 5, &caller, &rep, out,
                          sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS write");
    CHECK_EQ(rep.data_len, 5, "five bytes written");

    memset(&req, 0, sizeof(req));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_RELEASE;
    req.file_id = token;
    fssrv_core_handle_ufs(&srv, &req, payload, 0, &caller, &rep, out,
                          sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS release");

    /* OPEN for read and READ back */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_OPEN;
    req.flags = UFS_O_RDONLY;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS open for read");
    const uint32_t read_token = rep.file_id;

    memset(&req, 0, sizeof(req));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_READ;
    req.file_id = read_token;
    req.data_len = 16;
    fssrv_core_handle_ufs(&srv, &req, payload, 0, &caller, &rep, out,
                          sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS read");
    CHECK_EQ(rep.data_len, 5, "read five bytes");
    CHECK(memcmp(out, "hello", 5) == 0, "read content matches");
    {
        memset(&req, 0, sizeof(req));
        req.magic = UFS_MAGIC;
        req.version = UFS_VERSION;
        req.op = UFS_OP_RELEASE;
        req.file_id = read_token;
        fssrv_core_handle_ufs(&srv, &req, payload, 0, &caller, &rep, out,
                              sizeof(out));
    }

    /* GETSEC: synthesized owner/mode plus the mode ACL */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_GETSEC;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS getsec");
    CHECK_EQ(rep.mode & 0777, 0644, "synthesized file mode");
    CHECK_EQ(rep.n_acl, 3u, "mode-derived ACL has three entries");

    /* ACL_SET is ENOTSUP on FAT32 */
    memset(&req, 0, sizeof(req));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_ACL_SET;
    fssrv_core_handle_ufs(&srv, &req, payload, 0, &caller, &rep, out,
                          sizeof(out));
    CHECK_EQ(rep.status, -ENOTSUP, "UFS acl_set is ENOTSUP");

    /* SETATTR with the same synthesized mode succeeds, another mode EPERM */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_SETATTR;
    req.flags = UFS_ATTR_MODE;
    req.mode = 0644;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS setattr same mode is a no-op");
    req.mode = 0600;
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, -EPERM, "UFS setattr other mode is EPERM");

    /* RENAME across directories, then LOOKUP of the old name fails */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_MKDIR;
    ufs_set_path(&req, payload, "/");
    ufs_set_name(&req, payload, "sub");
    fssrv_core_handle_ufs(&srv, &req, payload, req.data_off + req.data_len,
                          &caller, &rep, out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS mkdir sub");

    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_RENAME;
    req.path_off = 0;
    req.path_len = 2;
    memcpy(payload, "/\0", 2);
    req.path2_off = req.path_len;
    req.path2_len = 5;
    memcpy(payload + req.path2_off, "/sub\0", 5);
    req.data_off = req.path2_off + req.path2_len;
    memcpy(payload + req.data_off, "hello.txt\0moved.txt", 20);
    req.data_len = 20;
    fssrv_core_handle_ufs(&srv, &req, payload, req.data_off + req.data_len,
                          &caller, &rep, out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS rename into a subdirectory");

    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_LOOKUP;
    ufs_set_path(&req, payload, "/hello.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.path_len, &caller, &rep,
                          out, sizeof(out));
    CHECK_EQ(rep.status, -ENOENT, "UFS lookup of the old name is ENOENT");

    /* UNLINK */
    memset(&req, 0, sizeof(req));
    memset(payload, 0, sizeof(payload));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = UFS_OP_UNLINK;
    ufs_set_path(&req, payload, "/sub");
    ufs_set_name(&req, payload, "moved.txt");
    fssrv_core_handle_ufs(&srv, &req, payload, req.data_off + req.data_len,
                          &caller, &rep, out, sizeof(out));
    CHECK_EQ(rep.status, 0, "UFS unlink");

    /* Unknown operation */
    memset(&req, 0, sizeof(req));
    req.magic = UFS_MAGIC;
    req.version = UFS_VERSION;
    req.op = 0xFFFFu;
    fssrv_core_handle_ufs(&srv, &req, payload, 0, &caller, &rep, out,
                          sizeof(out));
    CHECK_EQ(rep.status, -ENOSYS, "UFS unknown op is ENOSYS");

    fssrv_core_detach(&srv);
    g_active_srv = NULL;
}

int main(void)
{
    printf("MUPIX 0.9-C userspace filesystem tests\n");
    printf("--------------------------------------\n");

    test_partition_formats();
    test_ro_and_permissions();
    test_append_two_handles();
    test_posix_lifecycle_and_custom_mount();
    test_crash_stale_gen_and_no_write_retry();
    test_sync_and_unmount();
    test_userfs_protocol();

    printf("--------------------------------------\n");
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
