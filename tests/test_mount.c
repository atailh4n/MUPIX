// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the VFS mount tree (V1).
 *
 * Compiles the REAL kernel/fs/vfs.c against a small in-memory filesystem
 * defined here.  The suite covers mount ids and st_dev, nested mount
 * traversal, ".." semantics at a mount root, the mount depth limit,
 * cross-mount EXDEV, unmount rules (children, open inodes) and the mount
 * table validation rules.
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

static process_t test_proc;
static sched_task_t test_task;

sched_task_t *sched_get_current(void)
{
    test_task.proc = &test_proc;
    return &test_task;
}

process_t *current_proc(void)
{
    return &test_proc;
}

void panic(const char *msg)
{
    fprintf(stderr, "unexpected kernel panic: %s\n", msg ? msg : "(null)");
    abort();
}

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

#define RAM_MAX_CHILDREN 16

typedef struct ram_node {
    const char *name;
    bool is_dir;
    uint32_t id;
    struct ram_node *children[RAM_MAX_CHILDREN];
    char child_names[RAM_MAX_CHILDREN][32];
    int nchildren;
} ram_node_t;

static uint32_t next_node_id = 1;
static uint32_t next_inode_ino = 1;
static uint32_t inodes_created = 0;
static uint32_t inodes_destroyed = 0;

static ram_node_t *tree_a_root = NULL;

static ram_node_t *node_init(ram_node_t *node, const char *name, bool is_dir)
{
    memset(node, 0, sizeof(*node));
    node->name = name;
    node->is_dir = is_dir;
    node->id = next_node_id++;
    return node;
}

static void node_add(ram_node_t *dir, ram_node_t *child, const char *name)
{
    if (dir->nchildren >= RAM_MAX_CHILDREN) {
        fprintf(stderr, "RAM filesystem: too many children\n");
        exit(2);
    }
    snprintf(dir->child_names[dir->nchildren],
             sizeof(dir->child_names[dir->nchildren]), "%s", name);
    dir->children[dir->nchildren++] = child;
}

static ram_node_t *ram_find(ram_node_t *dir, const char *name)
{
    for (int i = 0; i < dir->nchildren; i++)
        if (strcmp(dir->child_names[i], name) == 0)
            return dir->children[i];
    return NULL;
}

static vfs_inode_t *ram_make_inode(mount_t *m, ram_node_t *node)
{
    vfs_inode_t *inode = kmalloc(sizeof(*inode));

    if (!inode)
        return NULL;

    memset(inode, 0, sizeof(*inode));
    inode->ino = next_inode_ino++;
    inode->type = node->is_dir ? VFS_DIR : VFS_FILE;
    inode->size = 0;
    object_security_init(&inode->security, 0, 0, node->is_dir ? 0755u : 0644u);
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = m;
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

    len = strlen(node->child_names[index]);
    if (len + 1 > cap)
        return VFS_ERR_NAME;
    memcpy(name, node->child_names[index], len + 1);
    *ino = node->children[index]->id;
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

    /* Static storage keeps the test free of dynamic node bookkeeping. */
    static ram_node_t pool[64];
    static int pool_used = 0;
    static char names[64][32];

    if (pool_used >= 64)
        return VFS_ERR_NO_MEMORY;
    snprintf(names[pool_used], sizeof(names[pool_used]), "%s", name);
    node_init(&pool[pool_used], names[pool_used], false);
    node_add(dir->data, &pool[pool_used], name);
    pool_used++;

    inode = ram_make_inode(dir->sb, &pool[pool_used - 1]);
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

    static ram_node_t pool[64];
    static int pool_used = 0;
    static char names[64][32];

    if (pool_used >= 64)
        return VFS_ERR_NO_MEMORY;
    snprintf(names[pool_used], sizeof(names[pool_used]), "%s", name);
    node_init(&pool[pool_used], names[pool_used], true);
    node_add(dir->data, &pool[pool_used], name);
    pool_used++;

    inode = ram_make_inode(dir->sb, &pool[pool_used - 1]);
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
    node = dir->data;

    for (int i = 0; i < node->nchildren; i++) {
        if (strcmp(node->child_names[i], name) != 0)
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

static int ram_rename(vfs_inode_t *old_dir, const char *old_name,
                      vfs_inode_t *new_dir, const char *new_name)
{
    ram_node_t *src;
    ram_node_t *node;

    if (!old_dir || !new_dir || !old_name || !new_name)
        return VFS_ERR_INVALID;
    src = old_dir->data;
    node = ram_find(src, old_name);
    if (!node)
        return VFS_ERR_NOT_FOUND;
    if (ram_find(new_dir->data, new_name))
        return VFS_ERR_EXISTS;
    if (((ram_node_t *)new_dir->data)->nchildren >= RAM_MAX_CHILDREN)
        return VFS_ERR_NO_MEMORY;
    for (int i = 0; i < src->nchildren; i++) {
        if (src->children[i] != node)
            continue;
        for (int j = i; j + 1 < src->nchildren; j++) {
            src->children[j] = src->children[j + 1];
            memcpy(src->child_names[j], src->child_names[j + 1],
                   sizeof(src->child_names[j]));
        }
        src->nchildren--;
        break;
    }
    node_add(new_dir->data, node, new_name);
    return VFS_OK;
}

static int ram_link(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
    if (!dir || !name || !target)
        return VFS_ERR_INVALID;
    if (ram_find(dir->data, name))
        return VFS_ERR_EXISTS;
    node_add(dir->data, target->data, name);
    return VFS_OK;
}

static const vfs_inode_ops_t ram_inode_ops = {
    .lookup = ram_lookup,
    .readdir = ram_readdir,
    .stat = ram_stat,
    .create = ram_create,
    .mkdir = ram_mkdir,
    .unlink = ram_unlink,
    .rename = ram_rename,
    .link = ram_link,
};

static void ram_destroy_inode(vfs_inode_t *inode)
{
    (void)inode; /* the tree is test-owned; the VFS frees the struct */
    inodes_destroyed++;
}

static void ram_destroy_super(mount_t *m)
{
    (void)m;
}

static const vfs_super_ops_t ram_super_ops = {
    .destroy_inode = ram_destroy_inode,
    .destroy_super = ram_destroy_super,
};

static int ram_mount(mount_t *m, void *dev)
{
    vfs_inode_t *inode;

    (void)dev;
    if (!m || !tree_a_root)
        return VFS_ERR_INVALID;

    inode = ram_make_inode(m, tree_a_root);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = &ram_inode_ops;

    m->root = inode;
    m->ops = &ram_super_ops;
    m->data = tree_a_root;
    return VFS_OK;
}

static const vfs_fs_type_t ram_fs_a = { "ramfs", ram_mount };

/* ------------------------------------------------------------------ */
/* Tree builders                                                       */
/* ------------------------------------------------------------------ */

/*
 * One small tree:
 *
 *   /            dir
 *   file.txt     file
 *   mnt/         dir
 *
 * Mounting it repeatedly at "/mnt", "/mnt/mnt", ... exercises traversal
 * and the mount depth limit.
 */
static ram_node_t tree_pool[8];

static ram_node_t *build_tree(void)
{
    ram_node_t *root = node_init(&tree_pool[0], "/", true);
    ram_node_t *file = node_init(&tree_pool[1], "file.txt", false);
    ram_node_t *mnt = node_init(&tree_pool[2], "mnt", true);

    node_add(root, file, "file.txt");
    node_add(root, mnt, "mnt");
    return root;
}

/* "/mnt" repeated @n times into @out. */
static void nested_mount_path(int n, char *out, size_t cap)
{
    size_t pos = 0;

    out[0] = '\0';
    for (int i = 0; i < n && pos + 4 < cap; i++)
        pos += (size_t)snprintf(out + pos, cap - pos, "/mnt");
    if (pos < cap)
        out[pos] = '\0';
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void test_begin(void)
{
    if (test_proc.root)
    {
        vfs_root_put(test_proc.root);
        test_proc.root = NULL;
    }
    test_proc.cwd[0] = '/';
    test_proc.cwd[1] = '\0';
    vfs_init();
    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE | CAP_MOUNT);
}

static uint32_t stat_dev(const char *path)
{
    vfs_inode_t *inode = NULL;
    vfs_stat_t st;
    uint32_t dev = 0;

    if (vfs_lookup(path, &inode) == VFS_OK) {
        if (vfs_stat(inode, &st) == VFS_OK)
            dev = st.dev;
        vfs_inode_dereference(inode);
    }
    return dev;
}

static bool same_inode(const char *a, const char *b)
{
    vfs_inode_t *ia = NULL;
    vfs_inode_t *ib = NULL;
    bool same = false;

    if (vfs_lookup(a, &ia) == VFS_OK && vfs_lookup(b, &ib) == VFS_OK)
        same = (ia->data == ib->data) && (ia->type == ib->type);

    vfs_inode_dereference(ia);
    vfs_inode_dereference(ib);
    return same;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_mount_ids_and_dev(void)
{
    ram_node_t *tree;

    printf("\n=== Test: mount ids and st_dev ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");

    vfs_inode_t *root = NULL;
    vfs_inode_t *mnt = NULL;
    TEST_ASSERT_EQ(vfs_lookup("/", &root), VFS_OK, "lookup /");
    TEST_ASSERT_EQ(vfs_lookup("/mnt", &mnt), VFS_OK, "lookup /mnt");
    TEST_ASSERT(root->sb != mnt->sb, "each mount has its own record");
    TEST_ASSERT(root->sb->id != mnt->sb->id, "mount ids are unique");
    TEST_ASSERT_EQ(mnt->sb->parent, root->sb, "child mount points at its parent");
    TEST_ASSERT_EQ(mnt->sb->depth, 1, "child mount depth is 1");
    TEST_ASSERT(vfs_mount_by_id(root->sb->id) == root->sb,
                "mount lookup by id");
    vfs_inode_dereference(root);
    vfs_inode_dereference(mnt);

    TEST_ASSERT(stat_dev("/") != stat_dev("/mnt"),
                "st_dev differs per mount");
    TEST_ASSERT_EQ(stat_dev("/mnt/file.txt"), stat_dev("/mnt"),
                   "a file inherits its mount's st_dev");
    TEST_ASSERT_EQ(stat_dev("/file.txt"), stat_dev("/"),
                   "root files keep the root st_dev");

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount /");
}

static void test_mount_traversal(void)
{
    ram_node_t *tree;
    char name[VFS_NAME_MAX + 1];
    uint32_t ino = 0;
    bool saw_mnt = false;
    bool saw_file = false;
    vfs_file_t *dir = NULL;

    printf("\n=== Test: mount traversal ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");
    TEST_ASSERT_EQ(vfs_mount("/mnt/mnt", &ram_fs_a, NULL), VFS_OK,
                   "nested mount");

    TEST_ASSERT(same_inode("/mnt/file.txt", "/file.txt"),
                "nested mount re-exposes the same tree");
    TEST_ASSERT(same_inode("/mnt/mnt/file.txt", "/file.txt"),
                "two levels of mount traversal");
    TEST_ASSERT(same_inode("/mnt/..", "/"), "'..' at a mount root goes up");
    TEST_ASSERT(same_inode("/mnt/mnt/../..", "/"),
                "'..' twice crosses two mount roots");

    TEST_ASSERT_EQ(vfs_open("/mnt", VFS_O_RDONLY, &dir), VFS_OK,
                   "open the mounted root");
    while (vfs_readdir(dir, name, sizeof(name), &ino) == VFS_OK) {
        if (strcmp(name, "mnt") == 0)
            saw_mnt = true;
        if (strcmp(name, "file.txt") == 0)
            saw_file = true;
    }
    vfs_close(dir);
    TEST_ASSERT(saw_mnt, "readdir of the mounted root lists mnt");
    TEST_ASSERT(saw_file, "readdir of the mounted root lists file.txt");

    TEST_ASSERT_EQ(vfs_umount("/mnt/mnt"), VFS_OK, "unmount the deepest");
    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount the middle");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
}

static void test_mount_depth_limit(void)
{
    ram_node_t *tree;
    char path[VFS_PATH_MAX];

    printf("\n=== Test: mount depth limit ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");

    /* Root is depth 0; VFS_MOUNT_MAX_DEPTH nested mounts are allowed. */
    for (int i = 0; i < VFS_MOUNT_MAX_DEPTH; i++) {
        char msg[64];

        nested_mount_path(i + 1, path, sizeof(path));
        snprintf(msg, sizeof(msg), "mount at depth %d", i + 1);
        TEST_ASSERT_EQ(vfs_mount(path, &ram_fs_a, NULL), VFS_OK, msg);
    }

    nested_mount_path(VFS_MOUNT_MAX_DEPTH + 1, path, sizeof(path));
    TEST_ASSERT_EQ(vfs_mount(path, &ram_fs_a, NULL), VFS_ERR_TOO_DEEP,
                   "one mount too deep is ELOOP");

    /* Tear down from the deepest mount up. */
    for (int i = VFS_MOUNT_MAX_DEPTH; i >= 1; i--) {
        nested_mount_path(i, path, sizeof(path));
        TEST_ASSERT_EQ(vfs_umount(path), VFS_OK, "unmount the depth chain");
    }
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
}

static void test_mount_exdev(void)
{
    ram_node_t *tree;

    printf("\n=== Test: cross-mount EXDEV ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");

    TEST_ASSERT_EQ(vfs_rename("/file.txt", "/mnt/moved.txt"), VFS_ERR_EXDEV,
                   "rename across mounts is EXDEV");
    TEST_ASSERT_EQ(vfs_link("/file.txt", "/mnt/hard.txt"), VFS_ERR_EXDEV,
                   "link across mounts is EXDEV");

    /* The same operations inside one mount still reach the filesystem. */
    TEST_ASSERT_EQ(vfs_rename("/file.txt", "/renamed.txt"), VFS_OK,
                   "rename inside one mount");
    TEST_ASSERT_EQ(vfs_link("/renamed.txt", "/linked.txt"), VFS_OK,
                   "link inside one mount");

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
}

static void test_umount_rules(void)
{
    ram_node_t *tree;
    vfs_inode_t *inode = NULL;

    printf("\n=== Test: unmount rules ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_ERR_NO_MOUNT, "nothing mounted yet");
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_ERR_BUSY,
                   "a mount with a child is busy");
    TEST_ASSERT_EQ(vfs_lookup("/mnt", &inode), VFS_OK, "hold an inode");
    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_ERR_BUSY,
                   "a mount with a live inode is busy");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount /");
    TEST_ASSERT_EQ(inodes_created, inodes_destroyed,
                   "every inode was destroyed exactly once");
}

static void test_mount_table_rules(void)
{
    ram_node_t *tree;

    printf("\n=== Test: mount table rules ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_ERR_NO_MOUNT,
                   "no mount before the root exists");
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_ERR_EXISTS,
                   "root cannot be mounted twice");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");
    TEST_ASSERT_EQ(vfs_mount("/mnt/", &ram_fs_a, NULL), VFS_ERR_EXISTS,
                   "the path is normalized before the duplicate check");
    TEST_ASSERT_EQ(vfs_mount("/missing/x", &ram_fs_a, NULL), VFS_ERR_NOT_FOUND,
                   "a missing parent is rejected");
    TEST_ASSERT_EQ(vfs_mount("/file.txt/x", &ram_fs_a, NULL), VFS_ERR_NOT_DIR,
                   "a file parent is rejected");
    TEST_ASSERT_EQ(vfs_mount("/file.txt", &ram_fs_a, NULL), VFS_ERR_NOT_DIR,
                   "an existing file cannot be a mount point");

    TEST_ASSERT_EQ(vfs_umount("/nope"), VFS_ERR_NO_MOUNT,
                   "unmounting an unmounted path is rejected");
    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount /");
}

static void test_mount_on_missing_point(void)
{
    ram_node_t *tree;

    printf("\n=== Test: absent mount point ===\n");
    test_begin();
    tree = build_tree();
    tree_a_root = tree;

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/does-not-exist", &ram_fs_a, NULL), VFS_OK,
                   "a mount point may be absent (created later by init)");
    TEST_ASSERT(same_inode("/does-not-exist/file.txt", "/file.txt"),
                "the mounted tree is reachable at the absent path");
    TEST_ASSERT_EQ(vfs_umount("/does-not-exist"), VFS_OK, "unmount it");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
}

static int mount_with_flags(const char *path, uint32_t flags)
{
    mount_sec_t sec = MOUNT_SEC_INITIALIZER;

    sec.flags = flags;
    return vfs_mount_ex(path, &ram_fs_a, NULL, &sec);
}

static void test_bind_flags(void)
{
    vfs_inode_t *inode = NULL;
    vfs_file_t *file = NULL;

    printf("\n=== Test: bind mounts inherit and narrow flags ===\n");
    test_begin();
    tree_a_root = build_tree();

    TEST_ASSERT_EQ(mount_with_flags("/", MS_NOSUID), VFS_OK, "mount root nosuid");
    TEST_ASSERT_EQ(mount_with_flags("/mnt", 0), VFS_OK, "mount /mnt unrestricted");
    TEST_ASSERT_EQ(vfs_mount_bind("/bind", "/mnt", MS_RDONLY), VFS_OK,
                   "bind /mnt on /bind ro");
    TEST_ASSERT_EQ(vfs_mount_bind("/bind2", "/bind", MS_NOEXEC), VFS_OK,
                   "bind /bind on /bind2 noexec");

    TEST_ASSERT_EQ(vfs_lookup("/bind", &inode), VFS_OK, "lookup /bind");
    TEST_ASSERT_EQ(inode->sb->mount_sec.flags, MS_RDONLY,
                   "the bind mount has only its own plus inherited flags");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_lookup("/bind2", &inode), VFS_OK, "lookup /bind2");
    TEST_ASSERT_EQ(inode->sb->mount_sec.flags, MS_RDONLY | MS_NOEXEC,
                   "a bind of a bind inherits the ro flag");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_open("/bind/file.txt", VFS_O_WRONLY, &file),
                   VFS_ERR_READ_ONLY, "write through a ro bind is EROFS");
    TEST_ASSERT(!file, "no file was installed");

    TEST_ASSERT_EQ(vfs_lookup("/bind2/file.txt", &inode), VFS_OK,
                   "lookup a file in the noexec bind");
    TEST_ASSERT_EQ(vfs_permission(inode, VFS_MAY_EXEC), VFS_ERR_ACCESS,
                   "exec through MS_NOEXEC is denied");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_mount_bind("/bind3", "/mnt", MS_NODEV), VFS_ERR_INVALID,
                   "MS_NODEV cannot be added by a bind");

    TEST_ASSERT_EQ(vfs_umount("/bind2"), VFS_OK, "unmount /bind2");
    TEST_ASSERT_EQ(vfs_umount("/bind"), VFS_OK, "unmount /bind");
    TEST_ASSERT_EQ(vfs_umount("/mnt"), VFS_OK, "unmount /mnt");
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount root");
}

static void test_root_switch(void)
{
    vfs_inode_t *inode = NULL;
    vfs_file_t *dir = NULL;
    char name[VFS_NAME_MAX + 1];
    uint32_t ino = 0;
    mount_t *switched;

    printf("\n=== Test: root_switch re-roots the caller ===\n");
    test_begin();
    tree_a_root = build_tree();

    TEST_ASSERT_EQ(vfs_mount("/", &ram_fs_a, NULL), VFS_OK, "mount root");
    TEST_ASSERT_EQ(vfs_mount("/mnt", &ram_fs_a, NULL), VFS_OK, "mount /mnt");
    TEST_ASSERT_EQ(vfs_mount("/mnt/mnt", &ram_fs_a, NULL), VFS_OK,
                   "mount /mnt/mnt");

    TEST_ASSERT_EQ(vfs_open("/", VFS_O_RDONLY, &dir), VFS_OK,
                   "open the old root as a directory handle");

    strcpy(test_proc.cwd, "/missing");
    TEST_ASSERT_EQ(vfs_root_switch("/mnt"), VFS_OK, "switch to /mnt");
    switched = test_proc.root;
    TEST_ASSERT_EQ(strcmp(test_proc.cwd, "/"), 0,
                   "an unresolvable cwd is reset to /");
    TEST_ASSERT_EQ(vfs_lookup("/", &inode), VFS_OK, "lookup the new root");
    TEST_ASSERT_EQ(inode->sb, switched, "the caller resolves at the new root");
    vfs_inode_dereference(inode);

    TEST_ASSERT_EQ(vfs_readdir(dir, name, sizeof(name), &ino), VFS_OK,
                   "the old root directory handle still works");
    vfs_close(dir);

    TEST_ASSERT_EQ(vfs_root_switch("/does-not-exist"), VFS_ERR_NOT_FOUND,
                   "a missing target is ENOENT");
    TEST_ASSERT_EQ(test_proc.root, switched, "the root did not change");

    strcpy(test_proc.cwd, "/mnt");
    TEST_ASSERT_EQ(vfs_root_switch("/mnt"), VFS_OK, "switch again");
    TEST_ASSERT_EQ(strcmp(test_proc.cwd, "/mnt"), 0,
                   "a cwd that resolves in the new root is kept");

    TEST_ASSERT_EQ(vfs_umount2("/", MNT_DETACH), VFS_OK,
                   "detach the current root");
}

int main(void)
{
    size_t baseline_alloc;
    size_t baseline_free;

    printf("VFS Mount Tree Tests\n");
    printf("====================\n");

    test_proc.cred = cred_alloc_initial();
    if (!test_proc.cred)
        return 2;
    test_task.proc = &test_proc;
    baseline_alloc = alloc_blocks;
    baseline_free = free_blocks;

    test_mount_ids_and_dev();
    test_mount_traversal();
    test_mount_depth_limit();
    test_mount_exdev();
    test_umount_rules();
    test_mount_table_rules();
    test_mount_on_missing_point();
    test_bind_flags();
    test_root_switch();

    if (test_proc.root)
    {
        vfs_root_put(test_proc.root);
        test_proc.root = NULL;
    }

    TEST_ASSERT_EQ(alloc_blocks - baseline_alloc,
                   free_blocks - baseline_free,
                   "allocator balanced (mounts and inodes)");

    cred_put(test_proc.cred);
    test_proc.cred = NULL;

    printf("\n====================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
