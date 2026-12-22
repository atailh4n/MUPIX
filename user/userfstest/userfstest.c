// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/userfstest/userfstest.c - userfs provider test (task 02 V5).
 *
 * Forks a fake filesystem server over an endpoint, mounts it as a userfs at
 * /ufs and exercises the whole protocol path through the kernel VFS:
 * lookup/stat/open/read/write/create/mkdir/rename (including a server-side
 * EXDEV), chmod (setattr), ACL get/set/delete, directory listing, unmount
 * and server-death behaviour.
 */
#include <errno.h>
#include <fcntl.h>
#include <mount.h>
#include <query.h>
#include <security.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <userfs.h>

static int g_failures;

static void check(int ok, const char *what)
{
    if (ok)
        printf("PASS: %s\n", what);
    else
        printf("FAIL: %s (errno=%d)\n", what, errno);
    if (!ok)
        g_failures++;
}

/* ------------------------------------------------------------------ */
/* Fake server state                                                   */
/* ------------------------------------------------------------------ */

#define FAKE_MAX_NODES 32
#define FAKE_MAX_FILES 8
#define FAKE_DATA_MAX  512

typedef struct fake_node {
    int used;
    int is_dir;
    char path[128];
    uint32_t ino;
    uint32_t size;
    uint8_t data[FAKE_DATA_MAX];
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t n_acl;
    acl_entry_t acl[ACL_MAX_ENTRIES];
} fake_node_t;

typedef struct fake_file {
    int used;
    int node;
    uint32_t flags;
    uint32_t pos;
} fake_file_t;

static fake_node_t g_nodes[FAKE_MAX_NODES];
static fake_file_t g_files[FAKE_MAX_FILES];
static uint32_t g_next_ino = 1;

static fake_node_t *node_find(const char *path)
{
    for (int i = 0; i < FAKE_MAX_NODES; i++)
        if (g_nodes[i].used && strcmp(g_nodes[i].path, path) == 0)
            return &g_nodes[i];
    return 0;
}

static fake_node_t *node_add(const char *path, int is_dir, uint16_t mode)
{
    for (int i = 0; i < FAKE_MAX_NODES; i++)
    {
        if (g_nodes[i].used)
            continue;
        memset(&g_nodes[i], 0, sizeof(g_nodes[i]));
        g_nodes[i].used = 1;
        g_nodes[i].is_dir = is_dir;
        strcpy(g_nodes[i].path, path);
        g_nodes[i].ino = g_next_ino++;
        g_nodes[i].mode = mode;
        return &g_nodes[i];
    }
    return 0;
}

static void node_remove(fake_node_t *n)
{
    if (n)
        memset(n, 0, sizeof(*n));
}

/* Split "/a/b" into "/a" and "b" (in place copies). */
static int path_split(const char *path, char *dir, size_t dcap, char *name,
                      size_t ncap)
{
    size_t len = strlen(path);
    size_t slash;

    while (len > 1 && path[len - 1] == '/')
        len--;
    slash = len;
    while (slash > 0 && path[slash - 1] != '/')
        slash--;
    if (slash == len || len - slash + 1 > ncap)
        return -1;
    memcpy(name, path + slash, len - slash);
    name[len - slash] = '\0';
    if (slash == 0)
    {
        if (dcap < 2)
            return -1;
        dir[0] = '/';
        dir[1] = '\0';
    }
    else
    {
        if (slash + 1 > dcap)
            return -1;
        memcpy(dir, path, slash);
        dir[slash] = '\0';
    }
    return 0;
}

/* Join @dir and @name into @out ("/", "/a", "/a/b"). */
static int path_join(const char *dir, const char *name, char *out, size_t cap)
{
    size_t d = strlen(dir);
    size_t n = strlen(name);

    if (d + n + 2 > cap)
        return -1;
    if (d == 1 && dir[0] == '/')
    {
        out[0] = '/';
        memcpy(out + 1, name, n + 1);
    }
    else
    {
        memcpy(out, dir, d);
        out[d] = '/';
        memcpy(out + d + 1, name, n + 1);
    }
    return 0;
}

static int has_slash(const char *s)
{
    for (; *s; s++)
        if (*s == '/')
            return 1;
    return 0;
}

static int starts_with(const char *s, const char *prefix, size_t n)
{
    return memcmp(s, prefix, n) == 0;
}

static void fake_init(void)
{
    fake_node_t *root = node_add("/", 1, 0755);
    fake_node_t *hello = node_add("/hello.txt", 0, 0644);
    fake_node_t *dir = node_add("/dir", 1, 0755);

    (void)root;
    (void)dir;
    strcpy((char *)hello->data, "hello userfs\n");
    hello->size = 13;
    node_add("/dir/child.txt", 0, 0644);
}

static fake_node_t *dir_of(const char *path, const char *name)
{
    char dir[128];
    char leaf[128];

    if (path_split(path, dir, sizeof(dir), leaf, sizeof(leaf)) < 0)
        return 0;
    (void)name;
    return node_find(dir);
}

/* ------------------------------------------------------------------ */
/* Fake server request handling                                        */
/* ------------------------------------------------------------------ */

static int acl_from_node(fake_node_t *n, acl_entry_t *out, uint32_t *count)
{
    if (n->n_acl)
    {
        memcpy(out, n->acl, n->n_acl * sizeof(acl_entry_t));
        *count = n->n_acl;
        return 0;
    }
    out[0] = (acl_entry_t){ ACL_USER_OBJ, (uint8_t)((n->mode >> 6) & 7), 0 };
    out[1] = (acl_entry_t){ ACL_GROUP_OBJ, (uint8_t)((n->mode >> 3) & 7), 0 };
    out[2] = (acl_entry_t){ ACL_OTHER, (uint8_t)(n->mode & 7), 0 };
    *count = 3;
    return 0;
}

static void fake_serve(const ufs_req_t *req, const uint8_t *payload,
                       ufs_rep_t *rep, uint8_t *out, uint32_t out_cap)
{
    const char *path = (const char *)payload + req->path_off;
    const char *path2 = (const char *)payload + req->path2_off;
    const char *data = (const char *)payload + req->data_off;
    char full[192];
    char full2[192];

    rep->magic = UFS_REP_MAGIC;
    rep->file_id = 0xFFFFFFFFu;
    rep->nlink = 1;

    switch (req->op)
    {
    case UFS_OP_GETSEC:
    {
        fake_node_t *n = node_find(path);
        acl_entry_t acl[ACL_MAX_ENTRIES];
        uint32_t count = 0;

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        rep->uid = n->uid;
        rep->gid = n->gid;
        rep->mode = n->mode;
        rep->type = n->is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
        acl_from_node(n, acl, &count);
        if (count * sizeof(acl_entry_t) <= out_cap)
        {
            memcpy(out, acl, count * sizeof(acl_entry_t));
            rep->n_acl = count;
            rep->data_len = count * sizeof(acl_entry_t);
        }
        rep->status = 0;
        return;
    }

    case UFS_OP_LOOKUP:
    case UFS_OP_STAT:
    {
        fake_node_t *n = node_find(path);

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        rep->type = n->is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
        rep->ino = n->ino;
        rep->mode = n->mode;
        rep->size = n->size;
        rep->uid = n->uid;
        rep->gid = n->gid;
        rep->status = 0;
        return;
    }

    case UFS_OP_CREATE:
    case UFS_OP_MKDIR:
    {
        fake_node_t *parent = node_find(path);
        fake_node_t *n;

        if (!parent || !parent->is_dir)
        {
            rep->status = -ENOENT;
            return;
        }
        if (path_join(path, data, full, sizeof(full)) < 0)
        {
            rep->status = -ENAMETOOLONG;
            return;
        }
        if (node_find(full))
        {
            rep->status = -EEXIST;
            return;
        }
        n = node_add(full, req->op == UFS_OP_MKDIR, 0755);
        if (!n)
        {
            rep->status = -ENOSPC;
            return;
        }
        rep->type = n->is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
        rep->ino = n->ino;
        rep->status = 0;
        return;
    }

    case UFS_OP_UNLINK:
    case UFS_OP_RMDIR:
    {
        fake_node_t *n;

        if (path_join(path, data, full, sizeof(full)) < 0)
        {
            rep->status = -ENAMETOOLONG;
            return;
        }
        n = node_find(full);
        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        if (req->op == UFS_OP_RMDIR && !n->is_dir)
        {
            rep->status = -ENOTDIR;
            return;
        }
        if (req->op == UFS_OP_UNLINK && n->is_dir)
        {
            rep->status = -EISDIR;
            return;
        }
        node_remove(n);
        rep->status = 0;
        return;
    }

    case UFS_OP_RENAME:
    {
        size_t old_len = strlen(data);
        const char *new_name = data + old_len + 1;
        fake_node_t *n;

        if (path_join(path, data, full, sizeof(full)) < 0 ||
            path_join(path2, new_name, full2, sizeof(full2)) < 0)
        {
            rep->status = -ENAMETOOLONG;
            return;
        }
        n = node_find(full);
        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        /* The destination name decides EXDEV, like a split server volume. */
        if (strcmp(new_name, "exdev.txt") == 0)
        {
            rep->status = -EXDEV;
            return;
        }
        strcpy(n->path, full2);
        rep->status = 0;
        return;
    }

    case UFS_OP_LINK:
        rep->status = -ENOTSUP;
        return;

    case UFS_OP_OPEN:
    {
        fake_node_t *n = node_find(path);
        int slot = -1;

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        for (int i = 0; i < FAKE_MAX_FILES; i++)
            if (!g_files[i].used)
            {
                slot = i;
                break;
            }
        if (slot < 0)
        {
            rep->status = -EMFILE;
            return;
        }
        g_files[slot].used = 1;
        g_files[slot].node = (int)(n - g_nodes);
        g_files[slot].flags = req->flags;
        g_files[slot].pos = 0;
        rep->file_id = (uint32_t)slot;
        rep->type = n->is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
        rep->status = 0;
        return;
    }

    case UFS_OP_READ:
    {
        fake_file_t *f;
        fake_node_t *n;
        uint32_t off = req->offset_lo;
        uint32_t want = req->data_len;

        if (req->file_id >= FAKE_MAX_FILES || !g_files[req->file_id].used)
        {
            rep->status = -EBADF;
            return;
        }
        f = &g_files[req->file_id];
        n = &g_nodes[f->node];
        if (off >= n->size)
        {
            rep->data_len = 0;
            rep->status = 0;
            return;
        }
        if (want > n->size - off)
            want = n->size - off;
        if (want > out_cap)
            want = out_cap;
        memcpy(out, n->data + off, want);
        rep->data_len = want;
        rep->status = 0;
        return;
    }

    case UFS_OP_WRITE:
    {
        fake_file_t *f;
        fake_node_t *n;
        uint32_t off = req->offset_lo;
        uint32_t len = req->data_len;

        if (req->file_id >= FAKE_MAX_FILES || !g_files[req->file_id].used)
        {
            rep->status = -EBADF;
            return;
        }
        f = &g_files[req->file_id];
        n = &g_nodes[f->node];
        if (off + len > FAKE_DATA_MAX)
        {
            rep->status = -ENOSPC;
            return;
        }
        memcpy(n->data + off, data, len);
        if (off + len > n->size)
            n->size = off + len;
        rep->data_len = len;
        rep->status = 0;
        return;
    }

    case UFS_OP_READDIR:
    {
        fake_file_t *f;
        fake_node_t *dir;
        uint32_t cookie = req->offset_lo;
        uint32_t seen = 0;
        size_t plen;

        if (req->file_id >= FAKE_MAX_FILES || !g_files[req->file_id].used)
        {
            rep->status = -EBADF;
            return;
        }
        f = &g_files[req->file_id];
        dir = &g_nodes[f->node];
        plen = strlen(dir->path);

        for (int i = 0; i < FAKE_MAX_NODES; i++)
        {
            fake_node_t *c = &g_nodes[i];
            const char *rest;

            if (!c->used || c == dir)
                continue;
            if (plen == 1)
            {
                if (c->path[0] != '/' || has_slash(c->path + 1))
                    continue;
                rest = c->path + 1;
            }
            else
            {
                if (!starts_with(c->path, dir->path, plen) ||
                    c->path[plen] != '/' || has_slash(c->path + plen + 1))
                    continue;
                rest = c->path + plen + 1;
            }
            if (seen++ < cookie)
                continue;
            if (strlen(rest) + 1 > out_cap)
            {
                rep->status = -ERANGE;
                return;
            }
            memcpy(out, rest, strlen(rest) + 1);
            rep->data_len = (uint32_t)strlen(rest) + 1;
            rep->ino = c->ino;
            rep->type = c->is_dir ? UFS_TYPE_DIR : UFS_TYPE_FILE;
            rep->size = cookie + 1;
            rep->status = 0;
            return;
        }
        rep->status = -ENOENT;
        return;
    }

    case UFS_OP_SETATTR:
    {
        fake_node_t *n = node_find(path);

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        if (req->flags & UFS_ATTR_MODE)
            n->mode = (uint16_t)(req->mode & 07777u);
        if (req->flags & UFS_ATTR_UID)
            n->uid = req->uid;
        if (req->flags & UFS_ATTR_GID)
            n->gid = req->gid;
        if (req->flags & UFS_ATTR_SIZE)
            n->size = req->offset_lo;
        rep->status = 0;
        return;
    }

    case UFS_OP_ACL_GET:
    {
        fake_node_t *n = node_find(path);
        acl_entry_t acl[ACL_MAX_ENTRIES];
        uint32_t count = 0;

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        acl_from_node(n, acl, &count);
        if (count * sizeof(acl_entry_t) > out_cap)
        {
            rep->status = -ERANGE;
            return;
        }
        memcpy(out, acl, count * sizeof(acl_entry_t));
        rep->n_acl = count;
        rep->data_len = count * sizeof(acl_entry_t);
        rep->status = 0;
        return;
    }

    case UFS_OP_ACL_SET:
    {
        fake_node_t *n = node_find(path);
        uint32_t count = req->data_len / (uint32_t)sizeof(acl_entry_t);

        if (!n)
        {
            printf("[srv] acl_set: no node '%s'\n", path);
            rep->status = -ENOENT;
            return;
        }
        if (count > ACL_MAX_ENTRIES || req->data_len % sizeof(acl_entry_t))
        {
            rep->status = -EINVAL;
            return;
        }
        memcpy(n->acl, data, count * sizeof(acl_entry_t));
        n->n_acl = count;
        rep->status = 0;
        return;
    }

    case UFS_OP_ACL_DELETE:
    {
        fake_node_t *n = node_find(path);

        if (!n)
        {
            rep->status = -ENOENT;
            return;
        }
        n->n_acl = 0;
        rep->status = 0;
        return;
    }

    case UFS_OP_RELEASE:
        if (req->file_id < FAKE_MAX_FILES)
            memset(&g_files[req->file_id], 0, sizeof(g_files[0]));
        rep->status = 0;
        return;

    case UFS_OP_POLL:
        rep->flags = 0;
        rep->status = 0;
        return;

    case UFS_OP_CTL:
        if (req->cmd == 0x1234u && req->data_len <= out_cap)
        {
            memcpy(out, data, req->data_len);
            rep->data_len = req->data_len;
            rep->status = 0;
        }
        else
        {
            rep->status = -ENOTSUP;
        }
        return;

    default:
        rep->status = -ENOSYS;
        return;
    }
}

static void fake_server(int ep)
{
    void *win = mmap(0, UFS_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    fake_init();
    if (win == MAP_FAILED)
        return;
    if (munmap(win, UFS_WINDOW_SIZE) < 0)
        return;

    for (;;)
    {
        uintptr_t words[4];
        int cap = -1;
        ufs_req_t req;
        ufs_rep_t rep;
        uint8_t out[UFS_REP_DATA_MAX];

        if (recv(ep, words, &cap) < 0)
        {
            if (errno == EINTR)
                continue;
            return;
        }
        memset(&rep, 0, sizeof(rep));
        rep.magic = UFS_REP_MAGIC;
        rep.status = -EINVAL;

        if (cap >= 0 && shm_map(cap, win, SHM_WRITABLE) == 0)
        {
            memcpy(&req, win, sizeof(req));
            fake_serve(&req, (const uint8_t *)win + sizeof(req), &rep, out,
                       sizeof(out));
            memcpy(win, &rep, sizeof(rep));
            if (rep.data_len && rep.data_len <= sizeof(out))
                memcpy((uint8_t *)win + sizeof(rep), out, rep.data_len);
            shm_unmap(win);
        }
        if (cap >= 0)
            close(cap);
        reply((uintptr_t)rep.status, (uintptr_t)rep.data_len, 0, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Client checks                                                       */
/* ------------------------------------------------------------------ */

static int mount_userfs(int ep, uint32_t uid, uint32_t gid)
{
    mount_userfs_data_t data;

    memset(&data, 0, sizeof(data));
    data.ep_handle = ep;
    data.volume_id = 0;
    data.uid = uid;
    data.gid = gid;
    data.fmask = 0133;
    data.dmask = 0022;
    return mount("0", "/ufs", "userfs", 0, &data);
}

static void test_mount_listing(void)
{
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
            16 * sizeof(query_mount_info_t)];
    query_list_hdr_t hdr;
    const query_mount_info_t *recs;
    int found = 0;
    int n;

    memset(&hdr, 0, sizeof(hdr));
    memcpy(buf, &hdr, sizeof(hdr));
    n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, buf, sizeof(buf));
    check(n > 0, "MOUNT_LIST answers");
    memcpy(&hdr, buf, sizeof(hdr));
    recs = (const query_mount_info_t *)(buf + sizeof(hdr));
    for (uint32_t i = 0; i < hdr.count; i++)
        if (strcmp(recs[i].target, "/ufs") == 0 &&
            strcmp(recs[i].fstype, "userfs") == 0)
            found = 1;
    check(found, "MOUNT_LIST contains the userfs mount");
}

static void test_operations(void)
{
    char buf[128];
    struct mupix_stat st;
    acl_info_t acl;
    int fd;

    fd = open("/ufs/hello.txt", O_RDONLY);
    check(fd >= 0, "open hello.txt through userfs");
    if (fd >= 0)
    {
        int n = read(fd, buf, sizeof(buf) - 1);

        check(n == 13 && memcmp(buf, "hello userfs\n", 13) == 0,
              "read returns the server's bytes");
        close(fd);
    }

    check(stat("/ufs/hello.txt", &st) == 0 && st.size == 13,
          "stat through userfs");

    fd = open("/ufs/new.txt", O_CREAT | O_WRONLY);
    check(fd >= 0, "create new.txt");
    if (fd >= 0)
    {
        check(write(fd, "abc", 3) == 3, "write new.txt");
        close(fd);
    }
    fd = open("/ufs/new.txt", O_RDONLY);
    if (fd >= 0)
    {
        int n = read(fd, buf, sizeof(buf));

        check(n == 3 && memcmp(buf, "abc", 3) == 0, "read back new.txt");
        close(fd);
    }
    else
    {
        check(0, "reopen new.txt");
    }

    check(mkdir("/ufs/newdir") == 0, "mkdir newdir");
    check((int)syscall(139, (uintptr_t)"/ufs/new.txt",
                       (uintptr_t)"/ufs/newdir/moved.txt", 0) == 0,
          "rename within the mount");
    fd = open("/ufs/newdir/moved.txt", O_RDONLY);
    check(fd >= 0, "renamed file is at its new path");
    if (fd >= 0)
        close(fd);

    errno = 0;
    check((int)syscall(139, (uintptr_t)"/ufs/newdir/moved.txt",
                       (uintptr_t)"/ufs/exdev.txt", 0) < 0 &&
          errno == EXDEV, "a server-side split volume is EXDEV");

    check(chmod("/ufs/hello.txt", 0600) == 0, "chmod through userfs");
    check(stat("/ufs/hello.txt", &st) == 0 && (st.mode & 0777) == 0600,
          "the new mode is visible");

    memset(&acl, 0, sizeof(acl));
    check(acl_get_file("/ufs/hello.txt", &acl) == 0 && acl.n == 3,
          "acl_get_file derives the mode ACL");
    acl.e[0].perm = 6;
    acl.e[1].perm = 4;
    acl.e[2].perm = 4;
    check(acl_set_file("/ufs/hello.txt", &acl) == 0, "acl_set_file");
    memset(&acl, 0, sizeof(acl));
    check(acl_get_file("/ufs/hello.txt", &acl) == 0 && acl.n == 3 &&
          acl.e[0].perm == 6, "acl_get_file returns the stored ACL");
    check(acl_delete_file("/ufs/hello.txt") == 0, "acl_delete_file");
    memset(&acl, 0, sizeof(acl));
    check(acl_get_file("/ufs/hello.txt", &acl) == 0 && acl.n == 3,
          "acl_get_file falls back to the mode");

    fd = open("/ufs/dir", O_RDONLY);
    check(fd >= 0, "open dir for reading");
    if (fd >= 0)
    {
        char name[128];
        int saw_child = 0;

        while (readdir(fd, name, sizeof(name)) == 0)
            if (strcmp(name, "child.txt") == 0)
                saw_child = 1;
        check(saw_child, "readdir lists child.txt");
        close(fd);
    }
}

static void test_death(int ep, int server_pid)
{
    char buf[8];
    int status = 0;
    int fd;
    int rc;

    check(mount_userfs(ep, 0, 0) == 0, "mount again for the death test");
    fd = open("/ufs/hello.txt", O_RDONLY);
    check(fd >= 0, "open a handle before the server dies");

    kill(server_pid, 9);
    waitpid(server_pid, &status, 0);

    errno = 0;
    rc = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;
    check(rc < 0 && errno == EIO, "an existing handle fails with EIO");
    if (fd >= 0)
        close(fd);

    errno = 0;
    check(open("/ufs/hello.txt", O_RDONLY) < 0 && errno == ENODEV,
          "a new open fails with ENODEV");
    check(umount("/ufs") == 0, "the dead mount can still be unmounted");
}

int main(void)
{
    mount_userfs_data_t data;
    int ep;
    int pid;
    int status = 0;

    printf("userfstest: userfs provider test\n");

    ep = endpoint_create_mode(0600);
    if (ep < 0)
    {
        printf("userfstest: cannot create an endpoint\n");
        return 1;
    }

    pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0)
    {
        fake_server(ep);
        return 0;
    }

    memset(&data, 0, sizeof(data));
    data.ep_handle = ep;
    if (mount("0", "/ufs", "userfs", 0, &data) < 0)
    {
        printf("userfstest: mount failed (errno %d)\n", errno);
        kill(pid, 9);
        waitpid(pid, &status, 0);
        return 1;
    }

    test_mount_listing();
    test_operations();

    check(umount("/ufs") == 0, "unmount the userfs");
    test_death(ep, pid);
    close(ep);

    printf("userfstest: %s (%d failure(s))\n",
           g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
