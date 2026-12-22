// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the VFS provider framework (V2).
 *
 * Compiles the REAL kernel/fs/vfs.c against a fake provider defined here.
 * The provider owns node descriptors under its own lock, exactly like a
 * real filesystem, so the suite can prove:
 *
 *  - the VFS cannot be made to skip security_check() for mutations or ACL
 *    changes (the provider op is not reached on denial),
 *  - a provider without a security() operation is not mountable,
 *  - the security() snapshot is a consistent, fully-owned copy: every ACL
 *    the provider hands out comes back with exactly one put,
 *  - a concurrent setattr cannot corrupt the snapshot's lifetime or
 *    deadlock the VFS (stress threads with a watchdog).
 */

#include <kernel/kstat.h>
#include <kernel/sched.h>
#include <kernel/vfs.h>

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
/* Counting allocator                                                 */
/* ------------------------------------------------------------------ */

static size_t alloc_calls = 0;
static size_t free_calls = 0;

void *kmalloc(size_t size)
{
    size_t *block = malloc(sizeof(size_t) + size);

    if (!block)
        return NULL;
    block[0] = size;
    __atomic_add_fetch(&alloc_calls, 1, __ATOMIC_RELAXED);
    return block + 1;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;
    __atomic_add_fetch(&free_calls, 1, __ATOMIC_RELAXED);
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
        return;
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
/* Fake provider                                                      */
/* ------------------------------------------------------------------ */

struct prov_node {
    const char *name;
    uint32_t ino;
    uint8_t is_dir;
    struct prov_node *children[8];
    int nchildren;
    object_security_t sec;
    pthread_mutex_t lock;
};

struct prov_file {
    struct prov_node *node;
    uint64_t cookie;
};

static struct prov_node root_node;
static struct prov_node dir_d;
static struct prov_node file_f;
static struct prov_node dir_tmp;
static struct prov_node tmp_owned;
static struct prov_node dir_s;
static struct prov_node s_file;

static uint32_t next_ino = 1;
static int create_calls;
static int mkdir_calls;
static int unlink_calls;
static int rmdir_calls;
static int rename_calls;
static int link_calls;
static int setattr_calls;
static int acl_set_calls;
static int acl_delete_calls;
static int security_calls;

static void node_reset(struct prov_node *n, const char *name, uint8_t is_dir,
                       uint32_t uid, uint32_t gid, uint16_t mode)
{
    memset(n, 0, sizeof(*n));
    n->name = name;
    n->ino = next_ino++;
    n->is_dir = is_dir;
    pthread_mutex_init(&n->lock, NULL);
    object_security_init(&n->sec, uid, gid, mode);
}

static void node_add(struct prov_node *dir, struct prov_node *child)
{
    if (dir->nchildren < 8)
        dir->children[dir->nchildren++] = child;
}

static struct prov_node *node_find(struct prov_node *dir, const char *name)
{
    for (int i = 0; i < dir->nchildren; i++)
        if (strcmp(dir->children[i]->name, name) == 0)
            return dir->children[i];
    return NULL;
}

static void fake_tree_init(void)
{
    next_ino = 1;
    create_calls = mkdir_calls = unlink_calls = rmdir_calls = 0;
    rename_calls = link_calls = setattr_calls = 0;
    acl_set_calls = acl_delete_calls = security_calls = 0;

    node_reset(&root_node, "/", 1, 0, 0, 0755);
    node_reset(&dir_d, "d", 1, 0, 0, 0555);
    node_reset(&file_f, "f", 0, 1000, 1000, 0644);
    node_reset(&dir_tmp, "tmp", 1, 0, 0, 01777);
    node_reset(&tmp_owned, "owned", 0, 1000, 1000, 0644);
    node_reset(&dir_s, "s", 1, 0, 0, 0777);
    node_reset(&s_file, "file", 0, 0, 0, 0666);

    node_add(&root_node, &dir_d);
    node_add(&root_node, &file_f);
    node_add(&root_node, &dir_tmp);
    node_add(&root_node, &dir_s);
    node_add(&dir_tmp, &tmp_owned);
    node_add(&dir_s, &s_file);
}

static int fake_security(prov_node_t *pn, object_security_t *out)
{
    struct prov_node *n = pn;

    if (!n || !out)
        return VFS_ERR_INVALID;
    pthread_mutex_lock(&n->lock);
    out->owner_uid = n->sec.owner_uid;
    out->owner_gid = n->sec.owner_gid;
    out->mode = n->sec.mode;
    out->acl = acl_get(n->sec.acl);
    pthread_mutex_unlock(&n->lock);
    __atomic_add_fetch(&security_calls, 1, __ATOMIC_RELAXED);
    return VFS_OK;
}

static int fake_lookup(prov_node_t *pn, const char *name, size_t len,
                       prov_node_t **out)
{
    struct prov_node *dir = pn;
    char buf[VFS_NAME_MAX + 1];

    if (!dir || !name || !out || len >= sizeof(buf))
        return VFS_ERR_INVALID;
    memcpy(buf, name, len);
    buf[len] = '\0';

    pthread_mutex_lock(&dir->lock);
    struct prov_node *child = node_find(dir, buf);
    pthread_mutex_unlock(&dir->lock);

    if (!child)
        return VFS_ERR_NOT_FOUND;
    *out = child;
    return VFS_OK;
}

static int fake_stat(prov_node_t *pn, vfs_stat_t *st)
{
    struct prov_node *n = pn;

    if (!n || !st)
        return VFS_ERR_INVALID;
    memset(st, 0, sizeof(*st));
    pthread_mutex_lock(&n->lock);
    st->ino = n->ino;
    st->type = n->is_dir ? VFS_DIR : VFS_FILE;
    st->mode = n->sec.mode;
    st->nlink = 1;
    pthread_mutex_unlock(&n->lock);
    return VFS_OK;
}

static int fake_open(prov_node_t *pn, unsigned flags, const cred_t *c,
                     prov_file_t **out)
{
    struct prov_file *f;

    (void)flags;
    (void)c;
    if (!pn || !out)
        return VFS_ERR_INVALID;
    f = kmalloc(sizeof(*f));
    if (!f)
        return VFS_ERR_NO_MEMORY;
    f->node = pn;
    f->cookie = 0;
    *out = f;
    return VFS_OK;
}

static int fake_release(prov_file_t *pf)
{
    kfree(pf);
    return VFS_OK;
}

static intptr_t fake_read(prov_file_t *pf, void *buf, size_t n, int64_t off)
{
    (void)pf;
    (void)off;
    if (!buf)
        return VFS_ERR_INVALID;
    memset(buf, 0, n);
    return (intptr_t)n;
}

static int fake_readdir(prov_file_t *pf, dirent_t *out, uint64_t *cookie)
{
    struct prov_node *dir = pf->node;
    uint32_t index = (uint32_t)*cookie;

    pthread_mutex_lock(&dir->lock);
    if (index >= (uint32_t)dir->nchildren)
    {
        pthread_mutex_unlock(&dir->lock);
        return VFS_ERR_NOT_FOUND;
    }
    struct prov_node *child = dir->children[index];
    snprintf(out->name, sizeof(out->name), "%s", child->name);
    out->ino = child->ino;
    out->type = child->is_dir ? VFS_DIR : VFS_FILE;
    pthread_mutex_unlock(&dir->lock);

    *cookie = (uint64_t)index + 1;
    return VFS_OK;
}

static int fake_create(prov_node_t *pn, const char *name, size_t len,
                       unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)pn;
    (void)name;
    (void)len;
    (void)mode;
    (void)c;
    (void)out;
    __atomic_add_fetch(&create_calls, 1, __ATOMIC_RELAXED);
    return VFS_ERR_NO_SPACE;
}

static int fake_mkdir(prov_node_t *pn, const char *name, size_t len,
                      unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)pn;
    (void)name;
    (void)len;
    (void)mode;
    (void)c;
    (void)out;
    __atomic_add_fetch(&mkdir_calls, 1, __ATOMIC_RELAXED);
    return VFS_ERR_NO_SPACE;
}

static int fake_unlink(prov_node_t *pn, const char *name, size_t len,
                       const cred_t *c)
{
    struct prov_node *dir = pn;
    char buf[VFS_NAME_MAX + 1];

    (void)c;
    memcpy(buf, name, len);
    buf[len] = '\0';
    __atomic_add_fetch(&unlink_calls, 1, __ATOMIC_RELAXED);

    pthread_mutex_lock(&dir->lock);
    for (int i = 0; i < dir->nchildren; i++)
    {
        if (strcmp(dir->children[i]->name, buf) == 0)
        {
            for (int j = i; j + 1 < dir->nchildren; j++)
                dir->children[j] = dir->children[j + 1];
            dir->nchildren--;
            pthread_mutex_unlock(&dir->lock);
            return VFS_OK;
        }
    }
    pthread_mutex_unlock(&dir->lock);
    return VFS_ERR_NOT_FOUND;
}

static int fake_rmdir(prov_node_t *pn, const char *name, size_t len,
                      const cred_t *c)
{
    (void)pn;
    (void)name;
    (void)len;
    (void)c;
    __atomic_add_fetch(&rmdir_calls, 1, __ATOMIC_RELAXED);
    return VFS_OK;
}

static int fake_rename(prov_node_t *old_dir, const char *old_name,
                       size_t old_len, prov_node_t *new_dir,
                       const char *new_name, size_t new_len,
                       const cred_t *c)
{
    (void)old_dir;
    (void)old_name;
    (void)old_len;
    (void)new_dir;
    (void)new_name;
    (void)new_len;
    (void)c;
    __atomic_add_fetch(&rename_calls, 1, __ATOMIC_RELAXED);
    return VFS_OK;
}

static int fake_link(prov_node_t *dir, const char *name, size_t len,
                     prov_node_t *target, const cred_t *c)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)target;
    (void)c;
    __atomic_add_fetch(&link_calls, 1, __ATOMIC_RELAXED);
    return VFS_OK;
}

static int fake_setattr(prov_node_t *pn, const attr_change_t *ch,
                        const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *old = NULL;

    (void)c;
    if (!n || !ch)
        return VFS_ERR_INVALID;

    pthread_mutex_lock(&n->lock);
    if (ch->mask & VFS_ATTR_MODE)
        old = object_security_set_mode(&n->sec, ch->mode);
    if (ch->mask & VFS_ATTR_UID)
        n->sec.owner_uid = ch->uid;
    if (ch->mask & VFS_ATTR_GID)
        n->sec.owner_gid = ch->gid;
    pthread_mutex_unlock(&n->lock);

    acl_put(old);
    __atomic_add_fetch(&setattr_calls, 1, __ATOMIC_RELAXED);
    return VFS_OK;
}

static int fake_acl_get(prov_node_t *pn, acl_t **out)
{
    struct prov_node *n = pn;
    acl_t *acl;
    uint16_t mode;

    if (!n || !out)
        return -EINVAL;
    *out = NULL;

    pthread_mutex_lock(&n->lock);
    acl = acl_get(n->sec.acl);
    mode = n->sec.mode;
    pthread_mutex_unlock(&n->lock);

    if (acl)
    {
        *out = acl;
        return 0;
    }
    return acl_from_mode(mode, out);
}

static int fake_acl_set(prov_node_t *pn, const acl_t *acl, const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *copy;
    acl_t *old;

    (void)c;
    copy = acl_clone(acl);
    if (!copy)
        return -ENOMEM;

    pthread_mutex_lock(&n->lock);
    old = n->sec.acl;
    n->sec.acl = copy;
    n->sec.mode = acl_mode_sync(copy, n->sec.mode);
    pthread_mutex_unlock(&n->lock);

    acl_put(old);
    __atomic_add_fetch(&acl_set_calls, 1, __ATOMIC_RELAXED);
    return 0;
}

static int fake_acl_delete(prov_node_t *pn, const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *old;

    (void)c;
    pthread_mutex_lock(&n->lock);
    old = n->sec.acl;
    n->sec.acl = NULL;
    pthread_mutex_unlock(&n->lock);
    acl_put(old);
    __atomic_add_fetch(&acl_delete_calls, 1, __ATOMIC_RELAXED);
    return 0;
}

static const vfs_provider_ops_t fake_ops = {
    .security = fake_security,
    .lookup = fake_lookup,
    .create = fake_create,
    .mkdir = fake_mkdir,
    .unlink = fake_unlink,
    .rmdir = fake_rmdir,
    .rename = fake_rename,
    .link = fake_link,
    .open = fake_open,
    .release = fake_release,
    .read = fake_read,
    .write = NULL,
    .readdir = fake_readdir,
    .stat = fake_stat,
    .setattr = fake_setattr,
    .acl_get = fake_acl_get,
    .acl_set = fake_acl_set,
    .acl_delete = fake_acl_delete,
};

/* A provider with no security snapshot: mounting it must be refused. */
static const vfs_provider_ops_t fake_ops_insecure = {
    .lookup = fake_lookup,
    .stat = fake_stat,
};

static void fake_release_nodes(void)
{
    struct prov_node *all[] = {
        &root_node, &dir_d, &file_f, &dir_tmp, &tmp_owned, &dir_s, &s_file,
    };

    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
    {
        object_security_release(&all[i]->sec);
        pthread_mutex_destroy(&all[i]->lock);
    }
}

static void fake_destroy_super(mount_t *m)
{
    (void)m;
    fake_release_nodes();
}

static const vfs_super_ops_t fake_super_ops = {
    .destroy_inode = NULL,
    .destroy_super = fake_destroy_super,
};

static int fake_mount(mount_t *m, void *dev)
{
    (void)dev;
    fake_tree_init();
    m->pops = &fake_ops;
    m->ops = &fake_super_ops;
    m->root = vfs_provider_inode(m, &root_node);
    return m->root ? VFS_OK : VFS_ERR_NO_MEMORY;
}

static int insecure_mount(mount_t *m, void *dev)
{
    (void)dev;
    fake_tree_init();
    m->pops = &fake_ops_insecure;
    m->ops = &fake_super_ops;
    m->root = vfs_provider_inode(m, &root_node);
    return m->root ? VFS_OK : VFS_ERR_NO_MEMORY;
}

static const vfs_fs_type_t fake_fs = { "fakefs", fake_mount };
static const vfs_fs_type_t insecure_fs = { "insecure", insecure_mount };

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static void test_begin(void)
{
    vfs_init();
    test_set_identity(0, 0);
    test_set_caps(CAP_ALL_AUTH_A);
}

static int mount_fake(void)
{
    return vfs_mount("/", &fake_fs, NULL);
}

static int64_t acl_live(void)
{
    return kstat_read(KSTAT_ACL_LIVE);
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_mount_requires_security(void)
{
    printf("\n=== Test: a provider must expose security() ===\n");
    test_begin();

    TEST_ASSERT_EQ(vfs_mount("/", &insecure_fs, NULL), VFS_ERR_INVALID,
                   "mount without a security operation is refused");
    TEST_ASSERT_EQ(vfs_lookup("/", NULL), VFS_ERR_INVALID,
                   "nothing is mounted");
}

static void test_security_snapshot(void)
{
    vfs_inode_t *f = NULL;
    vfs_inode_t *d = NULL;
    int64_t acl_before;
    int calls_before;

    printf("\n=== Test: security snapshot drives DAC ===\n");
    test_begin();
    TEST_ASSERT_EQ(mount_fake(), VFS_OK, "mount the fake provider");

    TEST_ASSERT_EQ(vfs_lookup("/f", &f), VFS_OK, "lookup /f");
    TEST_ASSERT_EQ(vfs_lookup("/d", &d), VFS_OK, "lookup /d");

    test_set_caps(0);
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_permission(f, VFS_MAY_WRITE), VFS_OK,
                   "owner may write /f");
    TEST_ASSERT_EQ(vfs_permission(d, VFS_MAY_WRITE), VFS_ERR_ACCESS,
                   "non-owner is denied write on /d");

    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_permission(f, VFS_MAY_WRITE), VFS_ERR_ACCESS,
                   "another uid is denied write on /f");
    TEST_ASSERT_EQ(vfs_permission(f, VFS_MAY_READ), VFS_OK,
                   "other may read /f");

    /* An ACL added by the owner is honoured by the same check. */
    acl_t *acl = NULL;
    acl_t *mask = NULL;

    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(acl_from_mode(0644, &acl), 0, "build the base ACL");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_USER, 2000, ACL_READ | ACL_WRITE),
                   0, "grant 2000 read+write");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_MASK, 0, ACL_READ | ACL_WRITE),
                   0, "set the mask");
    TEST_ASSERT_EQ(vfs_acl_set(f, acl), 0, "owner sets the ACL");
    acl_put(acl);

    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_permission(f, VFS_MAY_WRITE), VFS_OK,
                   "the named ACL user may write");

    /* Snapshot references are always returned: repeated checks do not
     * grow the live ACL count. */
    acl_before = acl_live();
    calls_before = security_calls;
    for (int i = 0; i < 100; i++)
        (void)vfs_permission(f, VFS_MAY_READ);
    TEST_ASSERT(security_calls - calls_before >= 100,
                "each check asks the provider for a snapshot");
    TEST_ASSERT_EQ(acl_live(), acl_before,
                   "snapshot ACLs are released (no leak)");

    TEST_ASSERT_EQ(vfs_acl_get(f, &mask), 0, "acl_get returns a reference");
    acl_put(mask);

    vfs_inode_dereference(f);
    vfs_inode_dereference(d);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount");
}

static void test_vfs_checks_mutation(void)
{
    vfs_inode_t *out = NULL;

    printf("\n=== Test: VFS cannot be made to skip the check ===\n");
    test_begin();
    TEST_ASSERT_EQ(mount_fake(), VFS_OK, "mount the fake provider");

    test_set_caps(0);
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_create("/d/x", 0644, &out), VFS_ERR_ACCESS,
                   "create in a 0555 directory is denied");
    TEST_ASSERT_EQ(create_calls, 0,
                   "the provider create was never called");
    TEST_ASSERT_EQ(vfs_mkdir("/d/y", 0755), VFS_ERR_ACCESS,
                   "mkdir in a 0555 directory is denied");
    TEST_ASSERT_EQ(mkdir_calls, 0,
                   "the provider mkdir was never called");
    TEST_ASSERT_EQ(vfs_unlink("/d/z"), VFS_ERR_ACCESS,
                   "unlink in a 0555 directory is denied");
    TEST_ASSERT_EQ(unlink_calls, 0,
                   "the provider unlink was never called");

    /* CAP_DAC_OVERRIDE lets the VFS proceed, and only then does the
     * provider see the request. */
    test_set_identity(0, 0);
    test_set_caps(CAP_DAC_OVERRIDE);
    TEST_ASSERT_EQ(vfs_create("/d/x", 0644, &out), VFS_ERR_NO_SPACE,
                   "authorized create reaches the provider");
    TEST_ASSERT_EQ(create_calls, 1, "provider create ran once");
    vfs_inode_dereference(out);

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount");
}

static void test_sticky_rule(void)
{
    printf("\n=== Test: sticky-bit ownership rule ===\n");
    test_begin();
    TEST_ASSERT_EQ(mount_fake(), VFS_OK, "mount the fake provider");

    test_set_caps(0);

    /* The entry owner may remove it from a 01777 directory. */
    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_unlink("/tmp/owned"), VFS_OK,
                   "entry owner may unlink");
    TEST_ASSERT_EQ(unlink_calls, 1, "provider unlink ran once");

    /* Put it back for the denial cases. */
    node_add(&dir_tmp, &tmp_owned);

    /* A foreign user without CAP_FOWNER is refused by the VFS. */
    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_unlink("/tmp/owned"), VFS_ERR_PERM,
                   "foreign user is denied by the sticky bit");
    TEST_ASSERT_EQ(unlink_calls, 1,
                   "the provider never saw the denied unlink");

    /* CAP_FOWNER overrides the sticky rule. */
    test_set_caps(CAP_FOWNER);
    TEST_ASSERT_EQ(vfs_unlink("/tmp/owned"), VFS_OK,
                   "CAP_FOWNER overrides the sticky bit");
    TEST_ASSERT_EQ(unlink_calls, 2, "provider unlink ran again");

    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount");
}

static void test_acl_authority(void)
{
    vfs_inode_t *f = NULL;
    acl_t *acl = NULL;
    acl_t *got = NULL;

    printf("\n=== Test: ACL changes need R_SETATTR ===\n");
    test_begin();
    TEST_ASSERT_EQ(mount_fake(), VFS_OK, "mount the fake provider");
    TEST_ASSERT_EQ(vfs_lookup("/f", &f), VFS_OK, "lookup /f");

    TEST_ASSERT_EQ(acl_from_mode(0640, &acl), 0, "build an ACL");

    test_set_caps(0);
    test_set_identity(2000, 2000);
    TEST_ASSERT_EQ(vfs_acl_set(f, acl), -EPERM,
                   "foreign acl_set is denied");
    TEST_ASSERT_EQ(acl_set_calls, 0, "the provider acl_set was not called");
    TEST_ASSERT_EQ(vfs_acl_delete(f), -EPERM,
                   "foreign acl_delete is denied");
    TEST_ASSERT_EQ(acl_delete_calls, 0,
                   "the provider acl_delete was not called");
    TEST_ASSERT_EQ(vfs_acl_get(f, &got), 0, "acl_get is stat-like");
    acl_put(got);

    test_set_identity(1000, 1000);
    TEST_ASSERT_EQ(vfs_acl_set(f, acl), 0, "the owner may acl_set");
    TEST_ASSERT_EQ(acl_set_calls, 1, "provider acl_set ran once");
    TEST_ASSERT_EQ(vfs_acl_delete(f), 0, "the owner may acl_delete");
    TEST_ASSERT_EQ(acl_delete_calls, 1, "provider acl_delete ran once");

    acl_put(acl);
    vfs_inode_dereference(f);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount");
}

/* --- concurrency: setattr vs security snapshot vs ACL updates --- */

#define STRESS_THREADS 3
#define STRESS_ITERS   3000

static vfs_inode_t *stress_inode;
static acl_t *stress_acl_ref;
static volatile int stress_stop;
static int stress_failures;

static void *stress_chmod(void *arg)
{
    (void)arg;
    for (int i = 0; i < STRESS_ITERS; i++)
    {
        int rc = vfs_chmod(stress_inode, (i & 1) ? 0640u : 0600u);

        if (rc != 0)
            __atomic_add_fetch(&stress_failures, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void *stress_check(void *arg)
{
    (void)arg;
    for (int i = 0; i < STRESS_ITERS && !stress_stop; i++)
    {
        int rc = vfs_permission(stress_inode, VFS_MAY_READ);

        if (rc != VFS_OK)
            __atomic_add_fetch(&stress_failures, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void *stress_acl_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < STRESS_ITERS; i++)
    {
        int rc = (i & 1) ? vfs_acl_delete(stress_inode)
                        : vfs_acl_set(stress_inode, stress_acl_ref);

        if (rc != 0)
            __atomic_add_fetch(&stress_failures, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static volatile int stress_done;

static void *watchdog(void *arg)
{
    (void)arg;
    for (int i = 0; i < 120; i++)
    {
        if (__atomic_load_n(&stress_done, __ATOMIC_ACQUIRE))
            return NULL;
        sleep(1);
    }
    static const char msg[] = "  FAIL: provider stress test deadlocked\n";

    write(2, msg, sizeof(msg) - 1);
    _exit(3);
}

static void test_concurrent_setattr_security(void)
{
    pthread_t threads[STRESS_THREADS];
    pthread_t watchdog_thread;
    int64_t acl_before;
    uint32_t refcnt;

    printf("\n=== Test: concurrent setattr / security / ACL ===\n");
    test_begin();
    TEST_ASSERT_EQ(mount_fake(), VFS_OK, "mount the fake provider");
    TEST_ASSERT_EQ(vfs_lookup("/s", &stress_inode), VFS_OK, "lookup /s");

    test_set_identity(0, 0);
    test_set_caps(CAP_ALL_AUTH_A);
    TEST_ASSERT_EQ(acl_from_mode(0644, &stress_acl_ref), 0,
                   "build the stress ACL");
    TEST_ASSERT_EQ(acl_set_entry(stress_acl_ref, ACL_USER, 1234,
                                 ACL_READ | ACL_WRITE), 0, "add a named user");
    TEST_ASSERT_EQ(acl_set_entry(stress_acl_ref, ACL_MASK, 0,
                                 ACL_READ | ACL_WRITE), 0, "add the mask");

    acl_before = acl_live();
    stress_stop = 0;
    stress_failures = 0;
    stress_done = 0;
    pthread_create(&watchdog_thread, NULL, watchdog, NULL);

    pthread_create(&threads[0], NULL, stress_chmod, NULL);
    pthread_create(&threads[1], NULL, stress_check, NULL);
    pthread_create(&threads[2], NULL, stress_acl_worker, NULL);
    for (int i = 0; i < STRESS_THREADS; i++)
        pthread_join(threads[i], NULL);
    __atomic_store_n(&stress_done, 1, __ATOMIC_RELEASE);
    pthread_join(watchdog_thread, NULL);

    TEST_ASSERT_EQ(stress_failures, 0,
                   "every concurrent operation succeeded");

    /*
     * The node still owns exactly one reference to its ACL (or has none):
     * a snapshot that was over-put would have freed it under the node,
     * which the reference count exposes.
     */
    pthread_mutex_lock(&dir_s.lock);
    if (dir_s.sec.acl)
    {
        refcnt = __atomic_load_n(&dir_s.sec.acl->refcnt, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&dir_s.lock);
        TEST_ASSERT_EQ(refcnt, 1,
                       "the node ACL was never dropped by a snapshot");
        TEST_ASSERT_EQ(acl_live(), acl_before + 1,
                       "only the test's own stress ACL and the node ACL remain");
    }
    else
    {
        pthread_mutex_unlock(&dir_s.lock);
        TEST_ASSERT(1, "the node has no ACL left (alternating delete)");
        TEST_ASSERT_EQ(acl_live(), acl_before,
                       "only the test's own stress ACL remains");
    }
    acl_put(stress_acl_ref);

    vfs_inode_dereference(stress_inode);
    TEST_ASSERT_EQ(vfs_umount("/"), VFS_OK, "unmount");
    stress_inode = NULL;
    stress_acl_ref = NULL;
}

int main(void)
{
    size_t alloc_before;
    size_t free_before;
    int64_t acl_before;

    printf("VFS Provider Framework Tests\n");
    printf("============================\n");

    alloc_before = alloc_calls;
    free_before = free_calls;
    acl_before = acl_live();

    test_proc.cred = cred_alloc_initial();
    if (!test_proc.cred)
        return 2;
    test_task.proc = &test_proc;

    test_mount_requires_security();
    test_security_snapshot();
    test_vfs_checks_mutation();
    test_sticky_rule();
    test_acl_authority();
    test_concurrent_setattr_security();

    TEST_ASSERT_EQ(acl_live(), acl_before, "every ACL was released");

    cred_put(test_proc.cred);
    test_proc.cred = NULL;
    TEST_ASSERT_EQ(alloc_calls - alloc_before, free_calls - free_before,
                   "allocator balanced (mounts, inodes, files, creds)");

    printf("\n============================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
