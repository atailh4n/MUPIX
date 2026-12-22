// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the VFS core.
 *
 * These compile the REAL kernel/fs/vfs.c (see scripts/run_tests.sh) against
 * a small in-memory filesystem defined here.  The test provides counting
 * kmalloc/kfree wrappers, so the suite can check both the inode reference
 * balance (filesystem counters) and the raw allocation balance (VFS
 * superblocks, inodes and open-file handles).
 */

#include <kernel/vfs.h>
#include <kernel/sched.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(actual, expected, msg) \
    do { \
        long long a_ = (long long)(actual); \
        long long e_ = (long long)(expected); \
        if (a_ == e_) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld)\n", msg, a_, e_); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Counting allocator (the kernel symbols vfs.c needs)                 */
/* ------------------------------------------------------------------ */

static size_t alloc_blocks = 0;
static size_t free_blocks = 0;

void *kmalloc(size_t size)
{
    size_t *block = malloc(sizeof(size_t) + size);

    if (!block)
        return NULL;

    *block = size;
    alloc_blocks++;
    return block + 1;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;

    free_blocks++;
    free((size_t *)ptr - 1);
}

/* ------------------------------------------------------------------ */
/* Scheduler stub                                                     */
/* ------------------------------------------------------------------ */

/*
 * vfs.c reads the current task's effective uid/gid for permission
 * checks.  The kernel provides sched_get_current(); this host test
 * provides the same symbol backed by one mutable task, so a test can
 * change credentials with the very helpers the setuid syscall uses.
 */
static process_t test_proc;
static sched_task_t test_task;

sched_task_t *sched_get_current(void)
{
    /* The shared state (uid/gid, cwd, ...) now lives in the process. */
    test_task.proc = &test_proc;
    return &test_task;
}

/* cred.c's process-side helpers for the host build. */
process_t *current_proc(void)
{
    return &test_proc;
}

void panic(const char *msg)
{
    fprintf(stderr, "unexpected kernel panic: %s\n", msg ? msg : "(null)");
    abort();
}

/*
 * The permission tests act as an identity with an explicit capability set.
 * The process mirror (test_proc.uid/gid) is kept in sync by cred_commit(),
 * so the legacy helpers below still see the same values.
 */
static void test_set_identity(uint32_t uid, uint32_t gid)
{
    cred_t *next;

    if (!test_proc.cred)
    {
        test_proc.cred = cred_alloc_initial();
        if (!test_proc.cred)
            return;
    }

    next = cred_prepare(test_proc.cred);
    if (!next)
        return;
    next->uid = next->euid = next->suid = uid;
    next->gid = next->egid = next->sgid = gid;
    cred_commit(&test_proc, next);
}

static void test_set_caps(cap_t caps)
{
    cred_t *next;

    if (!test_proc.cred)
        return;
    next = cred_prepare(test_proc.cred);
    if (!next)
        return;
    cred_set_caps(next, caps, caps, 0);
    cred_commit(&test_proc, next);
}

/* ------------------------------------------------------------------ */
/* A tiny RAM filesystem                                              */
/* ------------------------------------------------------------------ */

#define RAM_MAX_CHILDREN 8
#define RAM_DATA_MAX 128

typedef struct ram_node {
    const char *name;
    bool is_dir;
    bool io_error; /* read/write return VFS_ERR_IO */
    char data[RAM_DATA_MAX];
    uint32_t size;
    uint32_t id;
    /* Ownership and mode the inode is built with (permission tests). */
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    struct ram_node *children[RAM_MAX_CHILDREN];
    int nchildren;
} ram_node_t;

static uint32_t next_node_id = 1;
static uint32_t next_inode_ino = 1;
static uint32_t inodes_created = 0;
static uint32_t inodes_destroyed = 0;

/* Which tree each test filesystem type mounts. */
static ram_node_t *mount_a_root = NULL;
static ram_node_t *mount_b_root = NULL;

static ram_node_t *node_init(ram_node_t *node, const char *name, bool is_dir)
{
    memset(node, 0, sizeof(*node));
    node->name = name;
    node->is_dir = is_dir;
    node->id = next_node_id++;
    node->uid = 0;
    node->gid = 0;
    node->mode = is_dir ? 0555u : 0666u;
    return node;
}

static ram_node_t *node_file(ram_node_t *node, const char *name,
                             const char *content, bool io_error)
{
    size_t len = content ? strlen(content) : 0;

    node_init(node, name, false);
    node->io_error = io_error;
    node->size = (uint32_t)len;
    if (len > RAM_DATA_MAX)
        len = RAM_DATA_MAX;
    if (content)
        memcpy(node->data, content, len);
    return node;
}

static void node_add(ram_node_t *dir, ram_node_t *child)
{
    if (dir->nchildren >= RAM_MAX_CHILDREN) {
        fprintf(stderr, "RAM filesystem: too many children\n");
        exit(2);
    }
    dir->children[dir->nchildren++] = child;
}

static ram_node_t *ram_find(ram_node_t *dir, const char *name)
{
    for (int i = 0; i < dir->nchildren; i++)
        if (strcmp(dir->children[i]->name, name) == 0)
            return dir->children[i];
    return NULL;
}

/*
 * Nodes created through the writable ops are heap-allocated (the mount
 * trees above are fixed stack arrays) and tracked so each test can release
 * them.  The names are copied because the VFS only guarantees the name
 * buffer for the duration of the call.
 */
#define RAM_MAX_DYNAMIC 64
static ram_node_t *dynamic_nodes[RAM_MAX_DYNAMIC];
static char *dynamic_names[RAM_MAX_DYNAMIC];
static int dynamic_count = 0;

static void ram_dynamic_cleanup(void)
{
    for (int i = 0; i < dynamic_count; i++) {
        free(dynamic_names[i]);
        free(dynamic_nodes[i]);
    }
    dynamic_count = 0;
}

static ram_node_t *node_new_dynamic(const char *name, bool is_dir)
{
    ram_node_t *node;
    char *copy;

    if (dynamic_count >= RAM_MAX_DYNAMIC) {
        fprintf(stderr, "RAM filesystem: too many dynamic nodes\n");
        exit(2);
    }

    node = calloc(1, sizeof(*node));
    copy = malloc(strlen(name) + 1);
    if (!node || !copy) {
        free(node);
        free(copy);
        exit(2);
    }
    strcpy(copy, name);
    node_init(node, copy, is_dir);
    dynamic_nodes[dynamic_count] = node;
    dynamic_names[dynamic_count] = copy;
    dynamic_count++;
    return node;
}

/* ---------------------------- inode ops ---------------------------- */

static vfs_inode_t *ram_make_inode(mount_t *sb, ram_node_t *node)
{
    vfs_inode_t *inode = kmalloc(sizeof(*inode));

    if (!inode)
        return NULL;

    memset(inode, 0, sizeof(*inode));
    inode->ino = next_inode_ino++;
    inode->type = node->is_dir ? VFS_DIR : VFS_FILE;
    inode->size = node->is_dir ? 0 : node->size;
    object_security_init(&inode->security, node->uid, node->gid, node->mode);
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = sb;
    inode->data = node;
    inodes_created++;
    return inode;
}

static int ram_lookup(vfs_inode_t *dir, const char *name, vfs_inode_t **out)
{
    ram_node_t *node;
    vfs_inode_t *inode;

    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    node = ram_find(dir->data, name);
    if (!node)
        return VFS_ERR_NOT_FOUND;

    inode = ram_make_inode(dir->sb, node);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = dir->ops;
    *out = inode;
    return VFS_OK;
}

static int ram_readdir(vfs_inode_t *dir, uint32_t index, char *name,
                       size_t cap, uint32_t *ino)
{
    ram_node_t *node = dir->data;
    size_t len;

    if (!dir || !name || !ino)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;
    if (index >= (uint32_t)node->nchildren)
        return VFS_ERR_NOT_FOUND;

    len = strlen(node->children[index]->name);
    if (len + 1 > cap)
        return VFS_ERR_NAME;
    memcpy(name, node->children[index]->name, len + 1);
    *ino = node->children[index]->id;
    return VFS_OK;
}

static int ram_read(vfs_inode_t *inode, void *buf, size_t len, uint32_t pos,
                    size_t *done)
{
    ram_node_t *node = inode->data;
    size_t want;

    if (!inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (node->is_dir)
        return VFS_ERR_IS_DIR;
    if (node->io_error)
        return VFS_ERR_IO;
    if (pos >= node->size || len == 0)
        return VFS_OK;

    want = node->size - pos;
    if (want > len)
        want = len;
    memcpy(buf, node->data + pos, want);
    *done = want;
    return VFS_OK;
}

static int ram_write(vfs_inode_t *inode, const void *buf, size_t len,
                     uint32_t pos, size_t *done)
{
    ram_node_t *node = inode->data;
    size_t want;

    if (!inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (node->is_dir)
        return VFS_ERR_IS_DIR;
    if (node->io_error)
        return VFS_ERR_IO;
    if (pos > RAM_DATA_MAX)
        return VFS_ERR_INVALID;

    want = RAM_DATA_MAX - pos;
    if (want > len)
        want = len;
    memcpy(node->data + pos, buf, want);
    if (pos + want > node->size)
        node->size = pos + (uint32_t)want;
    inode->size = node->size;
    *done = want;
    return VFS_OK;
}

static int ram_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
    if (!inode || !out)
        return VFS_ERR_INVALID;

    out->ino = inode->ino;
    out->type = inode->type;
    out->size = inode->size;
    out->mode = inode->security.mode;
    out->nlink = inode->nlink;
    return VFS_OK;
}

static int ram_create(vfs_inode_t *dir, const char *name, uint32_t mode,
                      vfs_inode_t **out)
{
    ram_node_t *node;
    vfs_inode_t *inode;

    (void)mode;
    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    node = dir->data;
    if (ram_find(node, name))
        return VFS_ERR_EXISTS;
    if (node->nchildren >= RAM_MAX_CHILDREN)
        return VFS_ERR_NO_MEMORY;

    node = node_new_dynamic(name, false);
    node_add(dir->data, node);

    inode = ram_make_inode(dir->sb, node);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = dir->ops;
    *out = inode;
    return VFS_OK;
}

static int ram_mkdir(vfs_inode_t *dir, const char *name, uint32_t mode,
                     vfs_inode_t **out)
{
    ram_node_t *node;
    vfs_inode_t *inode;

    (void)mode;
    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    node = dir->data;
    if (ram_find(node, name))
        return VFS_ERR_EXISTS;
    if (node->nchildren >= RAM_MAX_CHILDREN)
        return VFS_ERR_NO_MEMORY;

    node = node_new_dynamic(name, true);
    node_add(dir->data, node);

    inode = ram_make_inode(dir->sb, node);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = dir->ops;
    *out = inode;
    return VFS_OK;
}

static int ram_unlink(vfs_inode_t *dir, const char *name)
{
    ram_node_t *node;

    if (!dir || !name)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    node = dir->data;
    for (int i = 0; i < node->nchildren; i++) {
        if (strcmp(node->children[i]->name, name) != 0)
            continue;
        if (node->children[i]->is_dir)
            return VFS_ERR_IS_DIR;
        for (int j = i; j + 1 < node->nchildren; j++)
            node->children[j] = node->children[j + 1];
        node->nchildren--;
        return VFS_OK;
    }
    return VFS_ERR_NOT_FOUND;
}

static int ram_truncate(vfs_inode_t *inode)
{
    ram_node_t *node;

    if (!inode)
        return VFS_ERR_INVALID;
    node = inode->data;
    if (node->is_dir)
        return VFS_ERR_IS_DIR;

    node->size = 0;
    inode->size = 0;
    memset(node->data, 0, sizeof(node->data));
    return VFS_OK;
}

static const vfs_inode_ops_t ram_inode_ops = {
    .lookup = ram_lookup,
    .readdir = ram_readdir,
    .read = ram_read,
    .write = ram_write,
    .stat = ram_stat,
    .create = ram_create,
    .unlink = ram_unlink,
    .mkdir = ram_mkdir,
    .truncate = ram_truncate,
};

/* The same tree mounted without any mutation op: a read-only filesystem. */
static const vfs_inode_ops_t ram_inode_ops_ro = {
    .lookup = ram_lookup,
    .readdir = ram_readdir,
    .read = ram_read,
    .write = NULL,
    .stat = ram_stat,
    .create = NULL,
    .unlink = NULL,
    .mkdir = NULL,
    .truncate = NULL,
};

static void ram_destroy_inode(vfs_inode_t *inode)
{
    (void)inode; /* the tree is test-owned; the VFS frees the struct */
    inodes_destroyed++;
}

static void ram_destroy_super(mount_t *sb)
{
    (void)sb;
}

static const vfs_super_ops_t ram_super_ops = {
    .destroy_inode = ram_destroy_inode,
    .destroy_super = ram_destroy_super,
};

static int ram_mount_common(mount_t *sb, ram_node_t *root)
{
    vfs_inode_t *inode;

    if (!sb || !root)
        return VFS_ERR_INVALID;

    inode = ram_make_inode(sb, root);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = &ram_inode_ops;

    sb->root = inode;
    sb->ops = &ram_super_ops;
    sb->data = root;
    return VFS_OK;
}

static int ram_mount_a(mount_t *sb, void *dev)
{
    (void)dev;
    return ram_mount_common(sb, mount_a_root);
}

static int ram_mount_b(mount_t *sb, void *dev)
{
    (void)dev;
    return ram_mount_common(sb, mount_b_root);
}

/* Mount tree A read-only: no write/create/unlink/mkdir/truncate ops. */
static int ram_mount_ro(mount_t *sb, void *dev)
{
    int rc = ram_mount_common(sb, mount_a_root);

    (void)dev;
    if (rc == VFS_OK)
        sb->root->ops = &ram_inode_ops_ro;
    return rc;
}

static const vfs_fs_type_t ram_fs_a = { "ramfs", ram_mount_a };
static const vfs_fs_type_t ram_fs_b = { "ramfs", ram_mount_b };
static const vfs_fs_type_t ram_fs_ro = { "ramfs-ro", ram_mount_ro };

/* ------------------------------------------------------------------ */
/* Tree builders                                                       */
/* ------------------------------------------------------------------ */

/* 10 nodes. */
static ram_node_t *build_tree_a(ram_node_t *n)
{
    ram_node_t *root = node_init(&n[0], "/", true);
    ram_node_t *hello = node_file(&n[1], "hello.txt", "hello world", false);
    ram_node_t *dir1 = node_init(&n[2], "dir1", true);
    ram_node_t *nested = node_file(&n[3], "nested.txt", "nested", false);
    ram_node_t *sub = node_init(&n[4], "sub", true);
    ram_node_t *deep = node_file(&n[5], "deep.txt", "deep", false);
    ram_node_t *mnt = node_init(&n[6], "mnt", true);
    ram_node_t *ioerr = node_file(&n[7], "ioerr.txt", "", true);
    ram_node_t *wfile = node_file(&n[8], "wfile.txt", "", false);

    node_add(root, hello);
    node_add(root, dir1);
    node_add(root, mnt);
    node_add(root, ioerr);
    node_add(root, wfile);
    node_add(dir1, nested);
    node_add(dir1, sub);
    node_add(sub, deep);
    return root;
}

/* 4 nodes. */
static ram_node_t *build_tree_b(ram_node_t *n)
{
    ram_node_t *root = node_init(&n[0], "/", true);
    ram_node_t *mfile = node_file(&n[1], "mfile.txt", "mounted", false);
    ram_node_t *mdir = node_init(&n[2], "mdir", true);
    ram_node_t *inner = node_file(&n[3], "inner.txt", "inner", false);

    node_add(root, mfile);
    node_add(root, mdir);
    node_add(mdir, inner);
    return root;
}

/* 9 nodes: a tree with explicit owners and modes for the DAC tests. */
static ram_node_t *build_tree_perm(ram_node_t *n)
{
    ram_node_t *root = node_init(&n[0], "/", true);
    ram_node_t *f640 = node_file(&n[1], "f640", "owned", false);
    ram_node_t *d700 = node_init(&n[2], "d700", true);
    ram_node_t *inside = node_file(&n[3], "inside", "in700", false);
    ram_node_t *d644 = node_init(&n[4], "d644", true);
    ram_node_t *inside2 = node_file(&n[5], "inside2", "in644", false);
    ram_node_t *d500 = node_init(&n[6], "d500", true);
    ram_node_t *target = node_file(&n[7], "target", "t", false);
    ram_node_t *d400 = node_init(&n[8], "d400", true);

    root->mode = 0755;

    f640->uid = f640->gid = 1000;
    f640->mode = 0640;

    d700->uid = d700->gid = 1000;
    d700->mode = 0700;

    d644->uid = d644->gid = 1000;
    d644->mode = 0644;

    d500->uid = d500->gid = 1000;
    d500->mode = 0500;

    d400->uid = d400->gid = 1000;
    d400->mode = 0400;

    node_add(root, f640);
    node_add(root, d700);
    node_add(root, d644);
    node_add(root, d500);
    node_add(root, d400);
    node_add(d700, inside);
    node_add(d644, inside2);
    node_add(d500, target);
    return root;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void test_begin(void)
{
    vfs_init();
    mount_a_root = NULL;
    mount_b_root = NULL;
    ram_dynamic_cleanup();
    /*
     * Every test starts as the privileged boot identity: uid/gid 0 with
     * CAP_DAC_OVERRIDE (the old "root bypasses DAC" behavior, now expressed
     * as a capability).  Permission tests clear the capability to exercise
     * pure DAC.
     */
    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE);
}

static bool same_inode(const char *a, const char *b)
{
    vfs_inode_t *ia = NULL;
    vfs_inode_t *ib = NULL;
    bool same = false;

    /*
     * The RAM filesystem creates a fresh inode struct per lookup, exactly
     * like the real adapters, so identity is compared through the
     * filesystem-private node pointer rather than the inode address.
     */
    if (vfs_lookup(a, &ia) == VFS_OK && vfs_lookup(b, &ib) == VFS_OK)
        same = (ia->data == ib->data) && (ia->type == ib->type);

    vfs_inode_dereference(ia);
    vfs_inode_dereference(ib);
    return same;
}

static int read_all(const char *path, char *buf, size_t cap, size_t *out)
{
    vfs_file_t *file = NULL;
    size_t total = 0;
    int rc = vfs_open(path, VFS_O_RDONLY, &file);

    if (rc != VFS_OK)
        return rc;

    for (;;) {
        size_t got = 0;

        rc = vfs_read(file, buf + total, cap - total, &got);
        total += got;
        if (rc != VFS_OK || got == 0)
            break;
    }

    vfs_close(file);
    *out = total;
    return rc;
}

/* Blocks allocated before the test run (the process cred) stay live. */
static size_t baseline_alloc;
static size_t baseline_free;

static void expect_balance(const char *msg)
{
    TEST_ASSERT_EQ(alloc_blocks - baseline_alloc,
                   free_blocks - baseline_free, msg);
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

/* 1. Mount boundary, lookup across it, readdir on both sides. */
static void test_mount_boundary(void)
{
    ram_node_t a[10];
    ram_node_t b[4];
    vfs_file_t *dir = NULL;
    char name[VFS_NAME_MAX + 1];
    uint32_t ino = 0;
    bool saw_mnt = false;
    bool saw_mfile = false;
    char buf[64];
    size_t got = 0;

    printf("\n=== Test: mount boundary ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    mount_b_root = build_tree_b(b);

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_b, NULL), VFS_OK,
                   "mount second filesystem");

    TEST_ASSERT_EQ(vfs_lookup("/hello.txt", NULL), VFS_ERR_INVALID,
                   "lookup rejects a NULL out pointer");

    TEST_ASSERT_EQ(read_all("/hello.txt", buf, sizeof(buf), &got), VFS_OK,
                   "read through the root filesystem");
    TEST_ASSERT_EQ(got, 11, "root file length");
    TEST_ASSERT(memcmp(buf, "hello world", 11) == 0, "root file content");

    TEST_ASSERT_EQ(read_all("/mnt/mfile.txt", buf, sizeof(buf), &got), VFS_OK,
                   "read across the mount boundary");
    TEST_ASSERT_EQ(got, 7, "mounted file length");
    TEST_ASSERT(memcmp(buf, "mounted", 7) == 0, "mounted file content");

    TEST_ASSERT_EQ(read_all("/dir1/sub/deep.txt", buf, sizeof(buf), &got),
                   VFS_OK, "nested lookup in the root filesystem");
    TEST_ASSERT(memcmp(buf, "deep", 4) == 0, "nested content");

    /* readdir at "/" shows "mnt" as a directory. */
    TEST_ASSERT_EQ(vfs_open("/", VFS_O_RDONLY, &dir), VFS_OK, "open root dir");
    while (vfs_readdir(dir, name, sizeof(name), &ino) == VFS_OK) {
        if (strcmp(name, "mnt") == 0)
            saw_mnt = true;
    }
    TEST_ASSERT(saw_mnt, "readdir at / lists mnt");
    vfs_close(dir);
    {
        vfs_inode_t *mnt = NULL;

        TEST_ASSERT_EQ(vfs_lookup("/mnt", &mnt), VFS_OK, "lookup /mnt");
        TEST_ASSERT(mnt && mnt->type == VFS_DIR, "/mnt is a directory");
        vfs_inode_dereference(mnt);
    }

    /* The mounted root has its own listing. */
    TEST_ASSERT_EQ(vfs_open("/mnt", VFS_O_RDONLY, &dir), VFS_OK,
                   "open mounted root");
    while (vfs_readdir(dir, name, sizeof(name), &ino) == VFS_OK)
        if (strcmp(name, "mfile.txt") == 0)
            saw_mfile = true;
    TEST_ASSERT(saw_mfile, "readdir at /mnt lists the mounted root");
    vfs_close(dir);

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount second filesystem");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced after unmounts");
}

/* 2. ".." at a mount root returns to the mount point's parent. */
static void test_mount_dotdot(void)
{
    ram_node_t a[10];
    ram_node_t b[4];

    printf("\n=== Test: '..' at a mount root ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    mount_b_root = build_tree_b(b);

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_b, NULL), VFS_OK,
                   "mount second filesystem");

    TEST_ASSERT(same_inode("/mnt/..", "/"),
                "/mnt/.. is the root filesystem's /");
    TEST_ASSERT(same_inode("/mnt/mdir/../..", "/"),
                "two levels up from the mounted tree is /");
    TEST_ASSERT(same_inode("/mnt/mdir/..", "/mnt"),
                ".. inside the mounted tree stays at its root");

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount second filesystem");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 3. open/read/write/close, positions, directories. */
static void test_file_io(void)
{
    ram_node_t a[10];
    vfs_file_t *file = NULL;
    char buf[64];
    size_t done = 0;
    char name[VFS_NAME_MAX + 1];
    uint32_t ino = 0;
    int entries = 0;

    printf("\n=== Test: file I/O and positions ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    /* Write with positions. */
    TEST_ASSERT_EQ(vfs_open("/wfile.txt", VFS_O_RDWR, &file), VFS_OK,
                   "open writable file");
    TEST_ASSERT_EQ(vfs_write(file, "abc", 3, &done), VFS_OK, "write abc");
    TEST_ASSERT_EQ(done, 3, "wrote 3 bytes");
    TEST_ASSERT_EQ(file->pos, 3, "position advanced by 3");
    TEST_ASSERT_EQ(vfs_write(file, "XY", 2, &done), VFS_OK, "write XY");
    TEST_ASSERT_EQ(done, 2, "wrote 2 bytes");
    TEST_ASSERT_EQ(file->pos, 5, "position advanced to 5");
    vfs_close(file);

    /* Read back from independent handles. */
    TEST_ASSERT_EQ(vfs_open("/wfile.txt", VFS_O_RDONLY, &file), VFS_OK,
                   "reopen for reading");
    TEST_ASSERT_EQ(vfs_read(file, buf, 3, &done), VFS_OK, "read 3");
    TEST_ASSERT_EQ(done, 3, "read 3 bytes");
    TEST_ASSERT(memcmp(buf, "abc", 3) == 0, "first chunk content");
    TEST_ASSERT_EQ(vfs_read(file, buf + 3, 2, &done), VFS_OK, "read 2");
    TEST_ASSERT(memcmp(buf, "abcXY", 5) == 0, "second chunk content");
    TEST_ASSERT_EQ(vfs_read(file, buf, sizeof(buf), &done), VFS_OK,
                   "read at EOF");
    TEST_ASSERT_EQ(done, 0, "EOF returns zero bytes");
    TEST_ASSERT_EQ(vfs_write(file, "z", 1, &done), VFS_ERR_INVALID,
                   "write on a read-only handle is rejected");
    vfs_close(file);

    /* Directory handles. */
    TEST_ASSERT_EQ(vfs_open("/dir1", VFS_O_RDONLY, &file), VFS_OK,
                   "open a directory");
    TEST_ASSERT_EQ(vfs_read(file, buf, sizeof(buf), &done), VFS_ERR_IS_DIR,
                   "reading a directory fails");
    while (vfs_readdir(file, name, sizeof(name), &ino) == VFS_OK)
        entries++;
    TEST_ASSERT_EQ(entries, 2, "readdir iterated every entry");
    TEST_ASSERT_EQ(file->pos, 2, "readdir advanced pos per entry");
    TEST_ASSERT_EQ(vfs_readdir(file, name, sizeof(name), &ino),
                   VFS_ERR_NOT_FOUND, "readdir past the end");
    vfs_close(file);

    TEST_ASSERT_EQ(vfs_open("/hello.txt", VFS_O_RDONLY, &file), VFS_OK,
                   "open a file for readdir");
    TEST_ASSERT_EQ(vfs_readdir(file, name, sizeof(name), &ino),
                   VFS_ERR_NOT_DIR, "readdir on a file fails");
    vfs_close(file);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 4. open_files accounting and inode references block unmount. */
static void test_umount_busy(void)
{
    ram_node_t a[10];
    vfs_file_t *file = NULL;
    vfs_inode_t *inode = NULL;

    printf("\n=== Test: unmount is busy while in use ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    TEST_ASSERT_EQ(vfs_open("/hello.txt", VFS_O_RDONLY, &file), VFS_OK,
                   "open a file");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_ERR_BUSY, "busy while a file is open");
    TEST_ASSERT_EQ(vfs_close(file), VFS_OK, "close the file");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount after close");

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount again");
    TEST_ASSERT_EQ(vfs_lookup("/", &inode), VFS_OK, "hold the root inode");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_ERR_BUSY,
                   "busy while an inode reference is held");
    vfs_inode_dereference(inode);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount after the reference");
    expect_balance("allocator balanced");
}

/* 5. Mount table rules. */
static void test_mount_rules(void)
{
    ram_node_t a[10];
    ram_node_t b[4];

    printf("\n=== Test: mount table rules ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    mount_b_root = build_tree_b(b);

    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_b, NULL), VFS_ERR_NO_MOUNT,
                   "no mount before the root mount exists");

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_b, NULL), VFS_ERR_EXISTS,
                   "root cannot be mounted twice");

    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_b, NULL), VFS_OK,
                   "mount under root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_ERR_EXISTS,
                   "duplicate mount path rejected");

    TEST_ASSERT_EQ(vfs_mount("/missing/mnt", &ram_fs_a, NULL),
                   VFS_ERR_NOT_FOUND, "missing parent rejected");
    TEST_ASSERT_EQ(vfs_mount("/hello.txt/x", &ram_fs_a, NULL),
                   VFS_ERR_NOT_DIR, "file parent rejected");

    TEST_ASSERT_EQ(vfs_umount("/nope"), VFS_ERR_NO_MOUNT,
                   "unmounting an unmounted path rejected");

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount /");
    expect_balance("allocator balanced");
}

/* 6. Path normalization and limits. */
static void test_paths(void)
{
    ram_node_t a[10];
    char deep[256];
    char long_component[VFS_NAME_MAX + 3];
    char long_path[VFS_PATH_MAX + 2];
    size_t pos = 0;

    printf("\n=== Test: path normalization ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    TEST_ASSERT(same_inode("//", "/"), "double slash collapses");
    TEST_ASSERT(same_inode("/dir1/", "/dir1"), "trailing slash collapses");
    TEST_ASSERT(same_inode("/dir1/.", "/dir1"), "'.' is skipped");
    TEST_ASSERT(same_inode("/dir1/./nested.txt", "/dir1/nested.txt"),
                "'.' inside a path");
    TEST_ASSERT(same_inode("/dir1/../hello.txt", "/hello.txt"),
                "'..' pops a component");
    TEST_ASSERT(same_inode("/dir1//sub///deep.txt", "/dir1/sub/deep.txt"),
                "repeated slashes");
    TEST_ASSERT(same_inode("/../..", "/"), "'..' never goes above /");
    TEST_ASSERT(same_inode("/.", "/"), "'.' at /");
    TEST_ASSERT(same_inode("/..", "/"), "'..' at /");

    /* 33 components exceed VFS_MAX_DEPTH. */
    for (int i = 0; i < 33; i++) {
        pos += (size_t)sprintf(deep + pos, "/c%d", i);
    }
    {
        vfs_inode_t *inode = NULL;

        TEST_ASSERT_EQ(vfs_lookup(deep, &inode), VFS_ERR_TOO_DEEP,
                       "33 components exceed the depth limit");
    }

    long_component[0] = '/';
    memset(long_component + 1, 'a', VFS_NAME_MAX + 1);
    long_component[VFS_NAME_MAX + 2] = '\0';
    {
        vfs_inode_t *inode = NULL;

        TEST_ASSERT_EQ(vfs_lookup(long_component, &inode), VFS_ERR_NAME,
                       "a component longer than 255 is rejected");
    }

    /* Fill exactly VFS_PATH_MAX bytes with '/'-separated components. */
    pos = 0;
    while (pos < VFS_PATH_MAX) {
        size_t chunk = VFS_PATH_MAX - pos - 1;

        long_path[pos++] = '/';
        if (chunk > VFS_NAME_MAX)
            chunk = VFS_NAME_MAX;
        memset(long_path + pos, 'b', chunk);
        pos += chunk;
    }
    long_path[pos] = '\0';
    {
        vfs_inode_t *inode = NULL;

        TEST_ASSERT_EQ(pos, VFS_PATH_MAX, "path is exactly VFS_PATH_MAX bytes");
        TEST_ASSERT_EQ(vfs_lookup(long_path, &inode), VFS_ERR_NAME,
                       "a path that does not fit is rejected");
    }

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 7. Every inode is destroyed exactly once after unmount. */
static void test_reference_balance(void)
{
    ram_node_t a[10];
    uint32_t created_before = inodes_created;
    uint32_t destroyed_before = inodes_destroyed;
    vfs_inode_t *inode = NULL;
    char buf[32];
    size_t got = 0;

    printf("\n=== Test: reference balance ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQ(vfs_lookup("/dir1/sub/deep.txt", &inode), VFS_OK,
                       "lookup for balance");
        vfs_inode_dereference(inode);
        TEST_ASSERT_EQ(read_all("/hello.txt", buf, sizeof(buf), &got), VFS_OK,
                       "read for balance");
    }

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    TEST_ASSERT_EQ(inodes_created - created_before,
                   inodes_destroyed - destroyed_before,
                   "every inode created was destroyed exactly once");
    expect_balance("allocator balanced");
}

/* 8. Error propagation from inode operations. */
static void test_errors(void)
{
    ram_node_t a[10];
    vfs_inode_t *inode = NULL;
    vfs_file_t *file = NULL;
    char buf[16];
    size_t got = 0;

    printf("\n=== Test: error propagation ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    TEST_ASSERT_EQ(vfs_lookup("/nope", &inode), VFS_ERR_NOT_FOUND,
                   "lookup propagates NOT_FOUND");
    TEST_ASSERT_EQ(vfs_lookup("/hello.txt/x", &inode), VFS_ERR_NOT_DIR,
                   "a file cannot continue a path");

    TEST_ASSERT_EQ(vfs_open("/ioerr.txt", VFS_O_RDONLY, &file), VFS_OK,
                   "open the failing file");
    TEST_ASSERT_EQ(vfs_read(file, buf, sizeof(buf), &got), VFS_ERR_IO,
                   "read propagates IO errors");
    vfs_close(file);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 9. Writable namespace and open flags on the RAM filesystem. */
static void test_writable_vfs(void)
{
    ram_node_t a[10];
    vfs_file_t *file = NULL;
    vfs_inode_t *inode = NULL;
    char buf[64];
    size_t done = 0;

    printf("\n=== Test: writable VFS ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    /* O_CREAT on a missing path. */
    TEST_ASSERT_EQ(vfs_open("/created.txt", VFS_O_WRONLY | VFS_O_CREAT, &file),
                   VFS_OK, "O_CREAT creates a missing file");
    TEST_ASSERT_EQ(vfs_write(file, "abc", 3, &done), VFS_OK,
                   "write to the created file");
    TEST_ASSERT_EQ(done, 3, "wrote 3 bytes");
    vfs_close(file);

    /* O_CREAT on an existing path is a no-op. */
    TEST_ASSERT_EQ(vfs_open("/created.txt", VFS_O_RDONLY | VFS_O_CREAT, &file),
                   VFS_OK, "O_CREAT on an existing file");
    TEST_ASSERT_EQ(vfs_read(file, buf, sizeof(buf), &done), VFS_OK,
                   "read the existing file");
    TEST_ASSERT_EQ(done, 3, "existing content is preserved");
    TEST_ASSERT(memcmp(buf, "abc", 3) == 0, "existing content matches");
    vfs_close(file);

    /* O_TRUNC. */
    TEST_ASSERT_EQ(vfs_open("/created.txt", VFS_O_WRONLY | VFS_O_TRUNC, &file),
                   VFS_OK, "O_TRUNC opens");
    TEST_ASSERT_EQ(file->inode->size, 0, "O_TRUNC zeroes the size");
    vfs_close(file);

    /* O_APPEND. */
    TEST_ASSERT_EQ(vfs_open("/created.txt", VFS_O_WRONLY | VFS_O_APPEND,
                            &file), VFS_OK, "open with O_APPEND");
    TEST_ASSERT_EQ(vfs_write(file, "one", 3, &done), VFS_OK, "append one");
    TEST_ASSERT_EQ(vfs_write(file, "two", 3, &done), VFS_OK, "append two");
    TEST_ASSERT_EQ(file->pos, 6, "append advanced the position");
    vfs_close(file);
    TEST_ASSERT_EQ(read_all("/created.txt", buf, sizeof(buf), &done), VFS_OK,
                   "read the appended file");
    TEST_ASSERT_EQ(done, 6, "appended length");
    TEST_ASSERT(memcmp(buf, "onetwo", 6) == 0, "appended content");

    /* create / mkdir / unlink through the VFS entry points. */
    TEST_ASSERT_EQ(vfs_create("/vfile.txt", 0666, &inode), VFS_OK,
                   "vfs_create");
    vfs_inode_dereference(inode);
    TEST_ASSERT_EQ(vfs_create("/vfile.txt", 0666, NULL), VFS_ERR_EXISTS,
                   "create of an existing name");
    TEST_ASSERT_EQ(vfs_mkdir("/vdir", 0777), VFS_OK, "vfs_mkdir");
    TEST_ASSERT_EQ(vfs_unlink("/vdir"), VFS_ERR_IS_DIR,
                   "unlink of a directory is rejected");
    TEST_ASSERT_EQ(vfs_unlink("/vfile.txt"), VFS_OK, "vfs_unlink a file");
    TEST_ASSERT_EQ(vfs_unlink("/vfile.txt"), VFS_ERR_NOT_FOUND,
                   "unlink of a missing name");

    /* A non-directory parent. */
    TEST_ASSERT_EQ(vfs_create("/hello.txt/x", 0666, NULL), VFS_ERR_NOT_DIR,
                   "create under a file");
    TEST_ASSERT_EQ(vfs_mkdir("/hello.txt/x", 0777), VFS_ERR_NOT_DIR,
                   "mkdir under a file");
    TEST_ASSERT_EQ(vfs_unlink("/hello.txt/x"), VFS_ERR_NOT_DIR,
                   "unlink under a file");

    /* The root has no parent entry. */
    TEST_ASSERT_EQ(vfs_create("/", 0666, NULL), VFS_ERR_INVALID,
                   "cannot create the root");

    /* vfs_truncate directly. */
    TEST_ASSERT_EQ(vfs_lookup("/wfile.txt", &inode), VFS_OK,
                   "lookup for truncate");
    TEST_ASSERT_EQ(vfs_truncate(inode), VFS_OK, "vfs_truncate");
    TEST_ASSERT_EQ(inode->size, 0, "truncate zeroes the inode size");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 10. Every mutation on a read-only filesystem is refused by the VFS. */
static void test_read_only_vfs(void)
{
    ram_node_t a[10];
    vfs_file_t *file = NULL;
    vfs_inode_t *inode = NULL;

    printf("\n=== Test: read-only VFS ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_ro, NULL), VFS_OK,
                   "mount a read-only filesystem");

    TEST_ASSERT_EQ(vfs_create("/x", 0666, NULL), VFS_ERR_READ_ONLY,
                   "create is refused");
    TEST_ASSERT_EQ(vfs_mkdir("/d", 0777), VFS_ERR_READ_ONLY,
                   "mkdir is refused");
    TEST_ASSERT_EQ(vfs_unlink("/hello.txt"), VFS_ERR_READ_ONLY,
                   "unlink is refused");
    TEST_ASSERT_EQ(vfs_open("/missing", VFS_O_WRONLY | VFS_O_CREAT, &file),
                   VFS_ERR_READ_ONLY, "O_CREAT is refused");
    TEST_ASSERT_EQ(vfs_open("/hello.txt", VFS_O_WRONLY, &file),
                   VFS_ERR_READ_ONLY, "a writable open is refused");
    TEST_ASSERT_EQ(vfs_open("/hello.txt", VFS_O_RDONLY | VFS_O_TRUNC, &file),
                   VFS_ERR_INVALID, "O_TRUNC needs a writable open");
    TEST_ASSERT_EQ(vfs_open("/hello.txt", VFS_O_WRONLY | VFS_O_TRUNC, &file),
                   VFS_ERR_READ_ONLY, "O_TRUNC on a read-only inode");

    TEST_ASSERT_EQ(vfs_lookup("/hello.txt", &inode), VFS_OK,
                   "lookup for truncate");
    TEST_ASSERT_EQ(vfs_truncate(inode), VFS_ERR_READ_ONLY,
                   "truncate is refused");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 11. Owner/group/other matrix on a 0640 file owned by 1000/1000. */
static void test_permissions(void)
{
    ram_node_t n[9];
    vfs_file_t *file = NULL;

    printf("\n=== Test: permission matrix ===\n");
    test_begin();
    mount_a_root = build_tree_perm(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    test_set_caps(0);
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDONLY, &file), VFS_OK,
                   "owner may read");
    vfs_close(file);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDWR, &file), VFS_OK,
                   "owner may write");
    vfs_close(file);

    test_set_identity(2000, 1000); /* same group, group bits are r-- */
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDONLY, &file), VFS_OK,
                   "group may read");
    vfs_close(file);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_WRONLY, &file), VFS_ERR_ACCESS,
                   "group may not write");

    test_set_identity(2000, 2000); /* neither owner nor group: other is --- */
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDONLY, &file), VFS_ERR_ACCESS,
                   "other is denied");

    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDWR, &file), VFS_OK,
                   "CAP_DAC_OVERRIDE bypasses DAC");
    vfs_close(file);
    test_set_caps(0);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 12. Directory search permission on every traversed component. */
static void test_permission_traversal(void)
{
    ram_node_t n[9];
    vfs_inode_t *inode = NULL;

    printf("\n=== Test: directory traversal ===\n");
    test_begin();
    mount_a_root = build_tree_perm(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    test_set_caps(0);
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_lookup("/d700/inside", &inode), VFS_OK,
                   "owner traverses a 0700 directory");
    vfs_inode_dereference(inode);

    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_lookup("/d700/inside", &inode), VFS_ERR_ACCESS,
                   "another uid is denied 0700 traversal");

    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_lookup("/d644/inside2", &inode), VFS_ERR_ACCESS,
                   "0644 denies traversal (no x) even for read");

    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE);
    TEST_ASSERT_EQ(vfs_lookup("/d644/inside2", &inode), VFS_OK,
                   "CAP_DAC_OVERRIDE traverses a 0644 directory");
    vfs_inode_dereference(inode);
    test_set_caps(0);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 13. create/unlink/mkdir require write AND search on the parent. */
static void test_permission_mutation(void)
{
    ram_node_t n[9];

    printf("\n=== Test: namespace mutation needs w+x ===\n");
    test_begin();
    mount_a_root = build_tree_perm(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    test_set_caps(0);
    test_set_identity(1000, 1000);

    /* d500 is r-x for its owner: write is missing. */
    TEST_ASSERT_EQ(vfs_create("/d500/new", 0666, NULL), VFS_ERR_ACCESS,
                   "create needs write on the parent");
    TEST_ASSERT_EQ(vfs_unlink("/d500/target"), VFS_ERR_ACCESS,
                   "unlink needs write on the parent");

    /* d400 is r-- for its owner: search is missing. */
    TEST_ASSERT_EQ(vfs_mkdir("/d400/newdir", 0777), VFS_ERR_ACCESS,
                   "mkdir needs search on the parent");

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 14. A read-only filesystem still reports READ_ONLY; DAC reports ACCESS. */
static void test_permission_vs_read_only(void)
{
    ram_node_t a[10];
    ram_node_t n[9];

    printf("\n=== Test: READ_ONLY vs ACCESS ===\n");
    test_begin();
    mount_a_root = build_tree_a(a);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_ro, NULL), VFS_OK,
                   "mount a read-only filesystem");
    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE);
    TEST_ASSERT_EQ(vfs_create("/x", 0666, NULL), VFS_ERR_READ_ONLY,
                   "a DAC-authorized create on a read-only fs gets READ_ONLY");
    test_set_caps(0);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");

    test_begin();
    mount_a_root = build_tree_perm(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK,
                   "mount a writable filesystem");
    test_set_caps(0);
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_create("/d500/x", 0666, NULL), VFS_ERR_ACCESS,
                   "a permission failure is ACCESS");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 15. setuid/setgid rules, and the check reads the current task. */
static void test_credentials(void)
{
    ram_node_t n[9];
    vfs_file_t *file = NULL;
    cred_t *cur;
    cred_t *next;

    printf("\n=== Test: credential changes ===\n");
    test_begin();
    mount_a_root = build_tree_perm(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    test_set_caps(0);
    test_set_identity(0, 0);
    cur = test_proc.cred;

    /* Without CAP_SETUID only an identity-preserving change is allowed. */
    next = cred_prepare(cur);
    TEST_ASSERT_EQ(security_check_setuid_family(cur, SEC_SETUID, 1000, next),
                   -EPERM, "setuid(1000) without CAP_SETUID is refused");
    cred_put(next);

    /* With the capability any value is allowed, including the way back. */
    test_set_caps(CAP_SETUID | CAP_SETGID);
    cur = test_proc.cred;
    next = cred_prepare(cur);
    TEST_ASSERT_EQ(security_check_setuid_family(cur, SEC_SETUID, 1000, next),
                   0, "CAP_SETUID allows setuid(1000)");
    TEST_ASSERT_EQ(security_check_setuid_family(next, SEC_SETUID, 0, NULL),
                   0, "CAP_SETUID still allows going back");
    cred_commit(&test_proc, next);
    TEST_ASSERT_EQ(test_proc.cred->euid, 1000, "effective uid is 1000");
    TEST_ASSERT_EQ(test_proc.cred->uid, 1000, "real uid moved too");

    test_set_caps(0);
    next = cred_prepare(test_proc.cred);
    TEST_ASSERT_EQ(security_check_setuid_family(test_proc.cred, SEC_SETUID, 0,
                                                next),
                   -EPERM, "without CAP_SETUID the old id is unreachable");
    cred_put(next);

    /* The VFS check reads the current process credential. */
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDONLY, &file), VFS_OK,
                   "uid 1000 may read the 0640 file");
    vfs_close(file);
    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_open("/f640", VFS_O_RDONLY, &file), VFS_ERR_ACCESS,
                   "the same open is denied for uid 2000");

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* 15b. chmod / chown / ACL metadata through the VFS helpers (Auth-A A8). */
static void test_vfs_metadata(void)
{
    ram_node_t n[9];
    vfs_file_t *file = NULL;
    vfs_inode_t *inode;
    acl_t *acl = NULL;
    acl_t *mask_acl = NULL;
    size_t done = 0;

    printf("\n=== Test: chmod / chown / ACL metadata ===\n");
    test_begin();
    mount_a_root = build_tree_a(n);
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    test_set_identity(0, 0);
    test_set_caps(CAP_ALL_AUTH_A);

    TEST_ASSERT_EQ(vfs_open("/wfile.txt", VFS_O_RDWR, &file), VFS_OK,
                   "open the writable file");
    inode = file->inode;

    TEST_ASSERT_EQ(vfs_chmod(inode, 04755), 0, "the owner may chmod");
    TEST_ASSERT_EQ(inode->security.mode, 04755, "the mode is applied");

    /* K12: a write drops S_ISUID and, with group-exec set, S_ISGID. */
    TEST_ASSERT_EQ(vfs_chmod(inode, 06755), 0, "mode 06755");
    TEST_ASSERT_EQ(vfs_write(file, "x", 1, &done), VFS_OK, "write one byte");
    TEST_ASSERT_EQ(inode->security.mode & 06000, 0,
                   "a write clears the set-id bits");

    /* K12: chown always clears both set-id bits on a regular file. */
    TEST_ASSERT_EQ(vfs_chmod(inode, 06755), 0, "mode 06755 again");
    TEST_ASSERT_EQ(vfs_chown(inode, 1000, 1000), 0, "CAP_CHOWN may chown");
    TEST_ASSERT_EQ(inode->security.owner_uid, 1000, "owner changed");
    TEST_ASSERT_EQ(inode->security.owner_gid, 1000, "group changed");
    TEST_ASSERT_EQ(inode->security.mode & 06000, 0, "chown clears both bits");

    /* A no-op chown (both ids -1) is still a chown: it clears the bits. */
    TEST_ASSERT_EQ(vfs_chmod(inode, 04755), 0, "mode 04755");
    TEST_ASSERT_EQ(vfs_chown(inode, (uid_t)-1, (gid_t)-1), 0,
                   "a no-op chown succeeds for the owner");
    TEST_ASSERT_EQ(inode->security.mode & 04000, 0,
                   "the no-op chown cleared S_ISUID");

    TEST_ASSERT_EQ(vfs_chown(inode, 0, 0), 0, "back to the boot owner");

    /* ACL: get derives from the mode, set is COW and resyncs the mode. */
    TEST_ASSERT_EQ(vfs_acl_get(inode, &acl), 0, "acl_get succeeds");
    TEST_ASSERT(acl != NULL && acl->n == 3, "an ACL-less file yields 3 entries");
    acl_put(acl);
    acl = NULL;

    TEST_ASSERT_EQ(acl_from_mode(0644, &mask_acl), 0, "build a mode ACL");
    TEST_ASSERT_EQ(acl_set_entry(mask_acl, ACL_USER, 1234, ACL_READ), 0,
                   "add a named user");
    TEST_ASSERT_EQ(acl_set_entry(mask_acl, ACL_MASK, 0,
                                 ACL_READ | ACL_WRITE), 0, "add a mask");
    TEST_ASSERT_EQ(vfs_acl_set(inode, mask_acl), 0, "acl_set succeeds");
    TEST_ASSERT_EQ(inode->security.mode & 0777, 0664,
                   "acl_set resyncs the mode (group = mask)");
    acl_put(mask_acl);
    mask_acl = NULL;

    TEST_ASSERT_EQ(vfs_acl_get(inode, &acl), 0, "acl_get reads it back");
    TEST_ASSERT(acl != NULL && acl->n == 5, "the stored ACL has 5 entries");
    acl_put(acl);
    acl = NULL;

    TEST_ASSERT_EQ(vfs_acl_delete(inode), 0, "acl_delete succeeds");
    TEST_ASSERT(inode->security.acl == NULL, "the ACL is gone");

    /* chmod on a foreign file needs CAP_FOWNER (-EPERM otherwise). */
    test_set_identity(1000, 1000);
    test_set_caps(0);
    TEST_ASSERT_EQ(vfs_chmod(inode, 0644), -EPERM,
                   "a foreign chmod without CAP_FOWNER is EPERM");
    TEST_ASSERT_EQ(vfs_chown(inode, 5000, 0), -EPERM,
                   "a foreign chown without CAP_CHOWN is EPERM");
    test_set_identity(0, 0);
    test_set_caps(CAP_ALL_AUTH_A);

    vfs_close(file);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
    expect_balance("allocator balanced");
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

int main(void)
{
    printf("VFS Core Tests\n");
    printf("==============\n");

    /* The process identity lives in one cred for the whole run. */
    test_proc.cred = cred_alloc_initial();
    if (!test_proc.cred)
        return 2;
    test_task.proc = &test_proc;
    baseline_alloc = alloc_blocks;
    baseline_free = free_blocks;

    test_mount_boundary();
    test_mount_dotdot();
    test_file_io();
    test_umount_busy();
    test_mount_rules();
    test_paths();
    test_reference_balance();
    test_errors();
    test_writable_vfs();
    test_read_only_vfs();
    test_permissions();
    test_permission_traversal();
    test_permission_mutation();
    test_permission_vs_read_only();
    test_credentials();
    test_vfs_metadata();

    cred_put(test_proc.cred);
    test_proc.cred = NULL;

    printf("\n==============\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
