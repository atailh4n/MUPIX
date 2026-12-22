// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fssrv/fssrv.c - Userspace FAT32 filesystem server (MUPIX 0.9-C).
 *
 * Connects to a profile-selected block.v2 provider (/services/block or a
 * standalone modular driver /services/block.<dev>), scans partitions
 * (superfloppy/MBR/GPT via libblock/partition.h), mounts FAT32 via libfat32,
 * and serves VFS operations over IPC v2 (FS_V2_IPC_PROTO) at /services/fs.
 *
 * USAGE:
 *   fssrv <endpoint-fd> [ready-fd]
 *         [--mount <path>] [--device <spec>] [--partition <n>] [--ro]
 *
 *   --mount <path>     mount prefix reported to clients (default: /disk)
 *   --device <spec>    auto | block | block.<dev> | dev:<dev> (default: auto)
 *   --partition <n>    0 = auto (superfloppy/first FAT32), >=1 = 1-based index
 *   --ro               mount volume read-only (all mutations return -EROFS)
 */
#include "fssrv_core.h"

#include <block_ipc.h>
#include <blockclient.h>
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <fs_ipc.h>
#include <fsclient.h>
#include <ipc.h>
#include <libblock/block.h>
#include <log.h>
#include <log_service.h>
#include <mupix_ids.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <userfs.h>

#define FSSRV_WINDOW_MAX (1024u * 1024u) /* SHM_MAX_SIZE */

static fssrv_state_t g_state;
static int g_last_blk_errno;
static void *g_window;
static void *g_token_window;
static log_service_t g_log;

/* ------------------------------------------------------------------ */
/* Block device transports: one block.v2 client per open volume        */
/* ------------------------------------------------------------------ */

/*
 * The core owns the FAT32 mount and its policy; a backend here owns the
 * transport of one volume.  It is attached to the volume so the core's
 * flush/error hooks reach the right device even with several mounts.
 */
typedef struct fs_backend {
    int used;
    uint32_t refs;
    char spec[FSSRV_VOL_DEV_MAX];
    block_client_t client;
    block_device_t dev;
} fs_backend_t;

static fs_backend_t g_backends[FSSRV_MAX_VOLUMES];

static fs_backend_t *backend_find(const char *spec)
{
    for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES; i++)
    {
        fs_backend_t *b = &g_backends[i];

        if (b->used && strcmp(b->spec, spec) == 0)
            return b;
    }
    return NULL;
}

static int backend_read(block_device_t *dev, uint64_t lba, uint32_t count,
                        void *buf)
{
    fs_backend_t *b = dev->driver_data;

    errno = 0;
    if (block_client_read(&b->client, lba, count, buf) == 0)
        return 0;
    g_last_blk_errno = errno ? -errno : -EIO;
    return -1;
}

static int backend_write(block_device_t *dev, uint64_t lba, uint32_t count,
                         const void *buf)
{
    fs_backend_t *b = dev->driver_data;

    errno = 0;
    if (block_client_write(&b->client, lba, count, buf) == 0)
        return 0;
    g_last_blk_errno = errno ? -errno : -EIO;
    return -1;
}

static int backend_flush(void *ctx)
{
    fs_backend_t *b = ctx;

    if (!b || !b->used)
        return -ENODEV;
    errno = 0;
    if (block_client_flush(&b->client) < 0)
        return errno ? -errno : -EIO;
    return 0;
}

static int backend_take_errno(void *ctx)
{
    const int e = g_last_blk_errno;

    (void)ctx;
    g_last_blk_errno = 0;
    return e;
}

/*
 * Connect (or share) a transport to @spec.  One transport serves the whole
 * disk; partitions are windows the core builds on top of it.  Sharing
 * matters: init may be blocked in a call to this server, so a probe must
 * never need a fresh registry lookup.
 */
static fs_backend_t *backend_open(const char *spec)
{
    fs_backend_t *b = backend_find(spec);

    if (b)
    {
        b->refs++;
        return b;
    }

    for (uint32_t i = 0; i < FSSRV_MAX_VOLUMES; i++)
    {
        if (!g_backends[i].used)
        {
            b = &g_backends[i];
            break;
        }
    }
    if (!b)
        return NULL;

    memset(b, 0, sizeof(*b));
    if (block_client_init_v2(&b->client, spec) < 0)
        return NULL;

    b->used = 1;
    b->refs = 1;
    size_t n = 0;
    while (spec[n] && n + 1 < sizeof(b->spec))
    {
        b->spec[n] = spec[n];
        n++;
    }
    b->spec[n] = '\0';

    b->dev.name = b->spec;
    b->dev.sector_size = b->client.sector_size;
    b->dev.sector_count = b->client.sector_count;
    b->dev.read = backend_read;
    b->dev.write = (b->client.flags & BLOCK_V2_FLAG_RO) ? NULL : backend_write;
    b->dev.driver_data = b;
    return b;
}

static void backend_close(fs_backend_t *b)
{
    if (!b || !b->used || b->refs == 0)
        return;
    b->refs--;
    if (b->refs > 0)
        return;
    block_client_close(&b->client);
    memset(b, 0, sizeof(*b));
}

static uint64_t os_rand64(void *ctx)
{
    uint64_t v = 0;
    (void)ctx;
    if (getrandom(&v, sizeof(v)) == (int)sizeof(v) && v != 0)
        return v;
    return 0;
}

static int os_pid_alive(void *ctx, int pid)
{
    (void)ctx;
    if (pid <= 0)
        return 0;
    errno = 0;
    if (kill(pid, 0) == 0)
        return 1;
    return errno != ESRCH;
}

static void backend_release(void *ctx, void *backend)
{
    (void)ctx;
    backend_close(backend);
}

static const fssrv_ops_t g_os_ops = {
    .rand64           = os_rand64,
    .flush            = backend_flush,
    .pid_alive        = os_pid_alive,
    .take_block_errno = backend_take_errno,
    .release_backend  = backend_release,
};

/* ------------------------------------------------------------------ */
/* Shared-memory windows                                               */
/* ------------------------------------------------------------------ */

static void *reserve_window(size_t size)
{
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, size) < 0)
        return 0;
    return hint;
}

static int op_writes_client_buf(uint32_t op)
{
    return op == FS_OP_READ || op == FS_OP_READDIR || op == FS_OP_STAT ||
           op == FS_OP_FSTAT || op == FS_OP_MOUNT_INFO ||
           op == FS_OP_PROBE_VOLUME || op == FS_OP_LIST_VOLUMES;
}

static int make_token_cap(const fs_fd_token_t *tok)
{
    int rw_fd = shm_create(FS_IPC_BUF_SIZE);
    if (rw_fd < 0)
        return -1;

    if (!g_token_window || shm_map(rw_fd, g_token_window, SHM_WRITABLE) < 0)
    {
        close(rw_fd);
        return -1;
    }

    memset(g_token_window, 0, FS_IPC_BUF_SIZE);
    memcpy(g_token_window, tok, sizeof(*tok));
    (void)shm_unmap(g_token_window);

    /* Read-only capability so clients can inspect & inherit, never forge. */
    int ro_fd = cap_restrict(rw_fd, ACCESS_READ | ACCESS_TRANSFER);
    close(rw_fd);
    return ro_fd;
}

/* ------------------------------------------------------------------ */
/* userfs front end (task 02 V5)                                       */
/* ------------------------------------------------------------------ */

/*
 * The v2 protocol and the userfs protocol share one endpoint and one
 * fssrv core state.  The core was written for a single server thread, so
 * both loops serialize around it with this flag (yielding while busy
 * instead of spinning).
 */
static volatile int g_fs_busy;
static void *g_ufs_window;

static void fs_core_lock(void)
{
    while (__atomic_test_and_set(&g_fs_busy, __ATOMIC_ACQUIRE))
        (void)syscall(3, 0, 0, 0); /* SYS_YIELD */
}

static void fs_core_unlock(void)
{
    __atomic_clear(&g_fs_busy, __ATOMIC_RELEASE);
}

static void ufs_cred_to_cred(const ufs_cred_t *in, cred_t *out)
{
    memset(out, 0, sizeof(*out));
    out->uid = in->uid;
    out->euid = in->euid;
    out->suid = in->suid;
    out->gid = in->gid;
    out->egid = in->egid;
    out->sgid = in->sgid;
    out->ngroups = (uint8_t)(in->ngroups > 32 ? 32 : in->ngroups);
    for (uint32_t i = 0; i < out->ngroups; i++)
        out->groups[i] = in->groups[i];
    out->cap_permitted = (cap_t)in->cap_permitted_lo |
                         ((cap_t)in->cap_permitted_hi << 32);
    out->cap_effective = (cap_t)in->cap_effective_lo |
                         ((cap_t)in->cap_effective_hi << 32);
    out->cap_inheritable = (cap_t)in->cap_inheritable_lo |
                           ((cap_t)in->cap_inheritable_hi << 32);
}

static void ufs_server_thread(void *arg)
{
    const int ep = (int)(intptr_t)arg;

    for (;;)
    {
        uintptr_t words[4];
        ufs_req_t req;
        ufs_rep_t rep;
        cred_t caller;
        int cap = -1;
        uint8_t payload[UFS_REQ_DATA_MAX];
        uint8_t rep_buf[UFS_REP_DATA_MAX];
        uint32_t payload_len = 0;

        if (recv(ep, words, &cap) < 0)
        {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return;
        }

        memset(&rep, 0, sizeof(rep));
        rep.magic = UFS_REP_MAGIC;
        rep.status = -EINVAL;

        if (cap < 0 || shm_map(cap, g_ufs_window,
                              SHM_WRITABLE) < 0)
        {
            if (cap >= 0)
                close(cap);
            rep.status = -EINVAL;
        }
        else
        {
            uint8_t *win = g_ufs_window;

            memcpy(&req, win, sizeof(req));
            /*
             * The request has three payload regions (two paths and the
             * data area) and each op uses a subset, so the used length is
             * the furthest end, not just data_off + data_len.
             */
            uint32_t used = 0;
            int ranges_ok = 1;
            const uint32_t offs[3] = { req.path_off, req.path2_off,
                                       req.data_off };
            const uint32_t lens[3] = { req.path_len, req.path2_len,
                                       req.data_len };

            for (int r = 0; r < 3; r++)
            {
                if (offs[r] > UFS_REQ_DATA_MAX ||
                    lens[r] > UFS_REQ_DATA_MAX - offs[r])
                {
                    ranges_ok = 0;
                    break;
                }
                if (offs[r] + lens[r] > used)
                    used = offs[r] + lens[r];
            }

            if (req.magic == UFS_MAGIC && ranges_ok && used <= sizeof(payload))
            {
                payload_len = used;
                memcpy(payload, win + sizeof(req), payload_len);
            }
            else
            {
                req.magic = 0;
            }
            ufs_cred_to_cred(&req.cred, &caller);

            fs_core_lock();
            fssrv_core_handle_ufs(&g_state, &req, payload, payload_len,
                                  &caller, &rep, rep_buf, sizeof(rep_buf));
            fs_core_unlock();

            if (rep.magic != UFS_REP_MAGIC)
            {
                memset(&rep, 0, sizeof(rep));
                rep.magic = UFS_REP_MAGIC;
            }
            memcpy(win, &rep, sizeof(rep));
            if (rep.data_len > sizeof(rep_buf))
                rep.data_len = 0;
            if (rep.data_len)
                memcpy(win + sizeof(rep), rep_buf, rep.data_len);
            (void)shm_unmap(win);
            close(cap);
        }

        (void)reply(rep.status, rep.data_len, 0, 0);
    }
}

/*
 * Static thread stack: an mmap()'d stack can land where the libc heap wants
 * to grow and starve FAT32 allocations.
 */
static uint8_t g_ufs_stack[64u * 1024u] __attribute__((aligned(16)));

static int start_ufs_server(int ep)
{
    if (mupix_thread_start(ufs_server_thread, (void *)(intptr_t)ep,
                           (uintptr_t)g_ufs_stack + sizeof(g_ufs_stack), 0, 0,
                           0, 0) < 0)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Block device discovery & startup mount                              */
/* ------------------------------------------------------------------ */

static void make_v2_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = BLOCK_V2_SVC_PREFIX;
    size_t pos = 0;

    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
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

static void copy_text(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    while (src && src[n] && n + 1 < cap)
    {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

/* A standalone block driver for the next user-owned block device. */
static fs_backend_t *open_standalone_backend(int iters)
{
    static mupix_device_info_t devices[DEVICE_MAX];

    for (int iter = 0; iter <= iters; iter++)
    {
        const int count = device_list(devices, DEVICE_MAX, 0);
        int saw_block = 0;

        for (int i = 0; i < count; i++)
        {
            char svc[64];
            fs_backend_t *b;

            if (devices[i].kind != DEVICE_KIND_BLOCK)
                continue;
            saw_block = 1;
            if (devices[i].owner_kind != DEVICE_OWNER_USER)
                continue;
            make_v2_name(svc, sizeof(svc), devices[i].name);
            b = backend_open(svc);
            if (b)
                return b;
        }
        if (!saw_block || iter == iters)
            break;
        sleep(5);
    }
    return NULL;
}

/*
 * Connect the volume backend for @dev_spec.  "auto" (or empty) prefers the
 * default block server and falls back to a standalone block driver;
 * "block", "block.<dev>", "dev:<name>" and a bare name are used as given;
 * "none" has no backend.
 */
static fs_backend_t *open_backend(const char *dev_spec)
{
    if (!dev_spec || !dev_spec[0] || strcmp(dev_spec, "auto") == 0)
    {
        fs_backend_t *b = backend_open("block");

        return b ? b : open_standalone_backend(20);
    }
    if (strcmp(dev_spec, "block") == 0 ||
        strcmp(dev_spec, "service:block") == 0)
        return backend_open("block");
    if (starts_with(dev_spec, "block."))
        return backend_open(dev_spec);
    if (starts_with(dev_spec, "dev:"))
    {
        char svc[64];

        make_v2_name(svc, sizeof(svc), dev_spec + 4);
        return backend_open(svc);
    }
    return backend_open(dev_spec);
}

static int mount_volume(const char *dev_spec, uint32_t part_idx, int force_ro,
                        const mount_sec_t *sec)
{
    fs_backend_t *b;
    uint32_t volume_id = 0;
    int rc;

    errno = 0;
    b = open_backend(dev_spec);
    if (!b)
    {
        if (errno == ENODEV)
            printf("fssrv: block server has no block device; serving errors\n");
        else
            printf("fssrv: no block service '%s' (errno %d); serving errors\n",
                   dev_spec ? dev_spec : "auto", errno);
        (void)log_service_note(&g_log, LOG_SEV_WARN, LOG_EVENT_BLOCK_IO_ERROR,
                               errno ? -errno : -ENODEV,
                               "no block service for mount");
        return -1;
    }

    rc = fssrv_core_open_volume(&g_state, &b->dev, part_idx, force_ro, sec,
                               b->spec, b, &volume_id);
    if (rc < 0)
    {
        backend_close(b);
        printf("fssrv: %s mount failed (errno %d); serving errors\n",
               g_state.mount_path, -rc);
        (void)log_service_event(&g_log, LOG_EVENT_VFS_MOUNT, rc,
                                "mount failed at %s", g_state.mount_path);
        return -1;
    }

    fssrv_volume_t *v = fssrv_core_select(&g_state, volume_id);
    printf("fssrv: FAT32 mounted at %s (%s, %d-byte sectors, %d clusters%s)\n",
           g_state.mount_path, v ? v->desc : "?",
           v ? (int)v->fat.bytes_per_sector : 0,
           v ? (int)v->fat.cluster_count : 0,
           (v && v->read_only) ? ", ro" : "");
    (void)log_service_event(&g_log, LOG_EVENT_VFS_MOUNT, 0,
                            "mounted %s (%s)", g_state.mount_path,
                            v ? v->desc : "?");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Volume probe/open requests (plan 0.10-03 B5)                        */
/* ------------------------------------------------------------------ */

/*
 * FS_OP_PROBE_VOLUME / FS_OP_OPEN_VOLUME carry fs_volume_req_t in the
 * client page.  The core owns the FAT32 policy; this function supplies the
 * transport and records the reply.
 */
static void handle_volume_request(uint32_t op, uint8_t *buf,
                                  uint32_t buf_size, fssrv_reply_t *rep)
{
    fs_volume_req_t req;
    fs_backend_t *b;
    int rc;

    if (!buf || buf_size < sizeof(req))
    {
        rep->status = -EINVAL;
        return;
    }
    memcpy(&req, buf, sizeof(req));
    int terminated = 0;
    for (size_t i = 0; i < sizeof(req.dev); i++)
    {
        if (req.dev[i] == '\0')
        {
            terminated = 1;
            break;
        }
    }
    if (req.size != sizeof(req) || !terminated)
    {
        rep->status = -EINVAL;
        return;
    }
    if (req.dev[0] == '\0')
    {
        rep->status = -ENODEV;
        return;
    }

    b = open_backend(req.dev);
    if (!b)
    {
        rep->status = -ENODEV;
        return;
    }

    if (op == FS_OP_PROBE_VOLUME)
    {
        fat32_probe_t probe;
        partition_t part;
        partition_disk_t disk;
        fs_volume_rep_t out;

        rc = fssrv_core_probe(&b->dev, req.partition, &probe, &part, &disk);
        if (rc == 0)
        {
            if (buf_size < sizeof(out))
            {
                rc = -EINVAL;
            }
            else
            {
                memset(&out, 0, sizeof(out));
                out.size = sizeof(out);
                out.fstype = FS_VOL_FS_FAT32;
                out.volume_id = probe.volume_id;
                out.sector_size = probe.bytes_per_sector;
                out.cluster_count = probe.cluster_count;
                out.root_cluster = probe.root_cluster;
                out.total_sectors = probe.total_sectors;
                out.partition = req.partition;
                out.part_start = part.start_lba;
                out.part_nsect = part.sector_count;
                out.disk_signature = part.disk_signature;
                out.part_index = part.part_index;
                memcpy(out.part_guid, part.part_guid, sizeof(out.part_guid));
                memcpy(buf, &out, sizeof(out));
            }
        }
        rep->status = rc;
        backend_close(b);
        return;
    }

    mount_sec_t sec;

    memset(&sec, 0, sizeof(sec));
    sec.uid = req.uid;
    sec.gid = req.gid;
    sec.file_mode = MOUNT_MODE_FROM_MASK((uint16_t)req.fmask);
    sec.dir_mode = MOUNT_MODE_FROM_MASK((uint16_t)req.dmask);
    sec.flags = req.mount_flags & MS_VALID_FLAGS;

    uint32_t volume_id = 0;
    rc = fssrv_core_open_volume(&g_state, &b->dev, req.partition,
                                (req.flags & FS_VOL_F_READONLY) != 0, &sec,
                                req.dev, b, &volume_id);
    if (rc < 0)
    {
        backend_close(b);
        rep->status = rc;
        return;
    }
    rep->status = 0;
    rep->word1 = (uint64_t)volume_id;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static int parse_uint(const char *s, uint32_t *out)
{
    uint32_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10u + (uint32_t)(*s - '0');
    }
    *out = v;
    return 0;
}

/* A numeric id or a symbolic name from libc/include/mupix_ids.h. */
static int parse_id(const char *s, uint32_t *out,
                    uint32_t (*from_name)(const char *))
{
    if (parse_uint(s, out) == 0)
        return 0;
    *out = from_name(s);
    return *out == MUPIX_ID_NONE ? -1 : 0;
}

/* fmask/dmask are traditionally written in octal (0133, 0022). */
static int parse_octal(const char *s, uint32_t *out)
{
    uint32_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '7')
            return -1;
        v = v * 8u + (uint32_t)(*s - '0');
    }
    *out = v;
    return 0;
}

int main(int argc, char **argv)
{
    uint32_t ep_u = 0;
    uint32_t ready_u = 0;
    int ep = -1;
    int ready_fd = -1;
    int arg_idx = 2;
    const char *mount_path = "/disk";
    const char *dev_spec = "auto";
    uint32_t part_idx = 0;
    int force_ro = 0;
    int no_mount = 0;
    uint32_t mount_uid = 0;
    uint32_t mount_gid = 0;
    uint32_t fmask = 0133;
    uint32_t dmask = 0022;
    uint32_t mount_flags = 0;

    /* Never route fssrv's own libc calls back to /services/fs. */
    fs_libc_bypass(1);

    if (argc < 2)
    {
        printf("fssrv: usage: fssrv <ep-fd> [ready-fd] [--mount <p>] "
               "[--device <d>] [--partition <n>] [--ro] "
               "[--uid <id>] [--gid <id>] [--fmask <oct>] [--dmask <oct>] "
               "[--flags <n>]\n");
        return 1;
    }

    if (parse_uint(argv[1], &ep_u) < 0)
    {
        write(2, "fssrv: bad endpoint fd\n", 23);
        return 1;
    }
    ep = (int)ep_u;

    if (argc > 2 && argv[2][0] != '-')
    {
        if (parse_uint(argv[2], &ready_u) < 0)
        {
            write(2, "fssrv: bad ready fd\n", 20);
            return 1;
        }
        ready_fd = (int)ready_u;
        arg_idx = 3;
    }

    for (int i = arg_idx; i < argc; i++)
    {
        if (strcmp(argv[i], "--mount") == 0 && i + 1 < argc)
        {
            mount_path = argv[++i];
        }
        else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc)
        {
            dev_spec = argv[++i];
        }
        else if (strcmp(argv[i], "--partition") == 0 && i + 1 < argc)
        {
            if (parse_uint(argv[++i], &part_idx) < 0)
                part_idx = 0;
        }
        else if (strcmp(argv[i], "--ro") == 0)
        {
            force_ro = 1;
        }
        else if (strcmp(argv[i], "--no-mount") == 0)
        {
            no_mount = 1;
        }
        else if (strcmp(argv[i], "--uid") == 0 && i + 1 < argc)
        {
            if (parse_id(argv[++i], &mount_uid, mupix_uid_from_name) < 0)
                mount_uid = 0;
        }
        else if (strcmp(argv[i], "--gid") == 0 && i + 1 < argc)
        {
            if (parse_id(argv[++i], &mount_gid, mupix_gid_from_name) < 0)
                mount_gid = 0;
        }
        else if (strcmp(argv[i], "--fmask") == 0 && i + 1 < argc)
        {
            if (parse_octal(argv[++i], &fmask) < 0)
                fmask = 0133;
        }
        else if (strcmp(argv[i], "--dmask") == 0 && i + 1 < argc)
        {
            if (parse_octal(argv[++i], &dmask) < 0)
                dmask = 0022;
        }
        else if (strcmp(argv[i], "--flags") == 0 && i + 1 < argc)
        {
            if (parse_uint(argv[++i], &mount_flags) < 0)
                mount_flags = 0;
        }
        else
        {
            printf("fssrv: ignoring unknown option '%s'\n", argv[i]);
        }
    }

    if (fssrv_core_init(&g_state, mount_path, &g_os_ops, 0) < 0)
    {
        printf("fssrv: invalid mount path '%s'\n", mount_path);
        return 1;
    }

    /*
     * FAT32 stores no metadata: the mount record is the whole security
     * policy for the volume.  The defaults are uid=0 gid=0 fmask=0133
     * dmask=0022 flags=0 (files 0644, directories 0755).
     */
    mount_sec_t mount_sec;

    memset(&mount_sec, 0, sizeof(mount_sec));
    mount_sec.uid = mount_uid;
    mount_sec.gid = mount_gid;
    mount_sec.file_mode = MOUNT_MODE_FROM_MASK((uint16_t)fmask);
    mount_sec.dir_mode = MOUNT_MODE_FROM_MASK((uint16_t)dmask);
    mount_sec.flags = mount_flags & MS_VALID_FLAGS;

    (void)log_service_open(&g_log, "fssrv");

    /*
     * "none" starts idle; --no-mount keeps the block transport but waits
     * for FS_OP_OPEN_VOLUME (init selects root/usr itself).
     */
    if (dev_spec && strcmp(dev_spec, "none") == 0)
        ;
    else if (no_mount)
        (void)open_backend(dev_spec);
    else
        (void)mount_volume(dev_spec, part_idx, force_ro, &mount_sec);

    /* Reserve one contiguous region AFTER mount_volume() (whose block client
     * maps its own transfer buffer) so no later mmap overlaps either window. */
    g_window = reserve_window(FSSRV_WINDOW_MAX + FS_IPC_BUF_SIZE);
    if (!g_window)
    {
        printf("fssrv: cannot reserve shared-page windows\n");
        return 1;
    }
    g_token_window = (uint8_t *)g_window + FSSRV_WINDOW_MAX;
    g_ufs_window = reserve_window(UFS_WINDOW_SIZE);
    if (!g_ufs_window)
    {
        printf("fssrv: cannot reserve the userfs window\n");
        return 1;
    }
    (void)start_ufs_server(ep);

    if (ready_fd >= 0)
    {
        const char ready = 'R';
        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    for (;;)
    {
        mupix_ipc_msg_t req;
        mupix_ipc_msg_t rep_msg;
        fssrv_reply_t rep;
        cred_info_t peer_info;
        cred_t caller;
        uint8_t *buf = 0;
        uint32_t buf_size = 0;
        int token_cap = -1;

        ipc_msg_init(&req, 0);
        if (ipc_recv_v2(ep, &req) < 0)
        {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return 1;
        }

        /*
         * Authorize with the kernel-certified sender credential, never
         * with the uid the request declares (Auth-A A9).  No snapshot:
         * deny, fail closed.
         */
        if (ipc_peer_cred(&req, &peer_info) < 0)
        {
            ipc_msg_init(&rep_msg, req.proto);
            rep_msg.words[0] = (uint64_t)(int64_t)(-EACCES);
            if (req.cap_fd >= 0)
                close(req.cap_fd);
            (void)ipc_reply_v2(&rep_msg);
            continue;
        }
        memset(&caller, 0, sizeof(caller));
        cred_info_to_cred(&peer_info, &caller);

        ipc_msg_init(&rep_msg, FS_V2_IPC_PROTO);

        if (req.proto != FS_V2_IPC_PROTO)
        {
            rep_msg.words[0] = (uint64_t)(int64_t)(-EINVAL);
            if (req.cap_fd >= 0)
                close(req.cap_fd);
            (void)ipc_reply_v2(&rep_msg);
            continue;
        }

        const uint32_t op = fs_v2_req_op(req.words[0]);
        int cap_err = 0;
        if (req.cap_fd >= 0)
        {
            const int sz = shm_size(req.cap_fd);
            if (sz <= 0 || (uint32_t)sz > FSSRV_WINDOW_MAX)
            {
                cap_err = -EINVAL;
            }
            else
            {
                const unsigned int mflags =
                    op_writes_client_buf(op) ? SHM_WRITABLE : 0u;
                if (shm_map(req.cap_fd, g_window, mflags) < 0)
                    cap_err = errno ? -errno : -EACCES;
                else
                {
                    buf = (uint8_t *)g_window;
                    buf_size = (uint32_t)sz;
                }
            }
        }

        if (cap_err < 0)
        {
            rep_msg.words[0] = (uint64_t)(int64_t)cap_err;
            if (cap_err == -EACCES)
                (void)log_service_event(&g_log, LOG_EVENT_AUTH_DENIED,
                                        cap_err, "fs buffer mapping denied");
        }
        else
        {
            fs_core_lock();
            if (op == FS_OP_PROBE_VOLUME || op == FS_OP_OPEN_VOLUME)
                handle_volume_request(op, buf, buf_size, &rep);
            else
                fssrv_core_handle(&g_state, req.words, buf, buf_size, &caller,
                                  &rep);
            fs_core_unlock();
            if (rep.status < 0 && rep.status != -ENOENT && rep.status != -EBADF)
                (void)log_service_event(
                    &g_log,
                    (rep.status == -EACCES || rep.status == -EPERM)
                        ? LOG_EVENT_AUTH_DENIED
                        : LOG_EVENT_VFS_ACCESS_ERROR,
                    rep.status, "fs op %u failed", (unsigned)op);

            if (rep.status >= 0 && rep.emit_token)
            {
                token_cap = make_token_cap(&rep.token);
                if (token_cap < 0)
                {
                    /* Roll back the freshly opened slot on token OOM. */
                    uint64_t close_w[4] = {
                        fs_v2_pack_op(FS_OP_CLOSE, 0),
                        rep.word1,
                        rep.word2,
                        rep.word3,
                    };
                    fssrv_reply_t dummy;
                    fssrv_core_handle(&g_state, close_w, 0, 0, &caller, &dummy);
                    rep.status = -ENOMEM;
                }
            }

            rep_msg.words[0] = (uint64_t)(int64_t)rep.status;
            rep_msg.words[1] = rep.word1;
            rep_msg.words[2] = rep.word2;
            rep_msg.words[3] = rep.word3;
            if (token_cap >= 0)
            {
                rep_msg.cap_fd = token_cap;
                rep_msg.cap_rights = ACCESS_READ | ACCESS_TRANSFER;
            }
        }

        if (buf)
            (void)shm_unmap(buf);
        if (req.cap_fd >= 0)
            close(req.cap_fd);

        (void)ipc_reply_v2(&rep_msg);

        if (token_cap >= 0)
            close(token_cap);
    }
}
