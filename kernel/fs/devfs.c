// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/devfs.h>

#include <security.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/random.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

#include <arch/spinlock.h>
#include <string.h>

/*
 * /dev provider (task 02 V7).
 *
 * Nodes live until the mount is torn down: unregister only retires the
 * name (removed = 1), because a VFS inode wrapper or an open file may
 * still point at the provider node and the VFS provider contract keeps
 * nodes valid for the mount's lifetime.  A retired node's endpoint stays
 * referenced until destroy_super, so its rdev is never reused and an open
 * file keeps working (or sees EIO after the server dies).
 *
 * Locking: state->lock guards the node list and every mutable node field
 * (security descriptor, removed, dead).  It is never held across an IPC
 * call or a blocking operation.
 */

typedef struct devfs_state devfs_state_t;

typedef struct devfs_node {
    devfs_state_t *state;
    char name[DEVFS_NAME_MAX + 1];
    uint32_t ino;
    uint32_t rdev;
    uint32_t kind;   /* VFS_DIR (root) / VFS_CHR / VFS_BLK */
    uint32_t seq;    /* stable readdir position */
    uint8_t builtin;
    uint8_t removed;
    uint8_t dead;    /* the server endpoint died */
    uint8_t is_root;
    object_security_t sec;
    object_header_t *ep; /* dynamic node: the server endpoint (referenced) */
    struct devfs_node *next;
} devfs_node_t;

struct devfs_state {
    mount_t *mount;
    spinlock_t lock;
    devfs_node_t *nodes;
    devfs_node_t *tail;
    devfs_node_t *root;
    uint32_t next_ino;
    uint32_t next_minor;
    uint32_t next_seq;
};

struct prov_file {
    devfs_node_t *node;
    uint32_t token;
    uint32_t flags;
};

static const vfs_provider_ops_t devfs_provider_ops;

/* One call can block while a healthy server works; a dead endpoint is
 * detected before the call, so this deadline only covers a hung server. */
#define DEVFS_CALL_TIMEOUT_TICKS 500u

static const struct {
    const char *name;
    uint32_t kind;
    uint32_t minor;
} devfs_builtins[] = {
    { "null",    VFS_CHR, 1u },
    { "zero",    VFS_CHR, 2u },
    { "full",    VFS_CHR, 3u },
    { "random",  VFS_CHR, 4u },
    { "urandom", VFS_CHR, 5u },
    { "console", VFS_CHR, 6u },
};

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

int devfs_name_valid(const char *name)
{
    size_t len = 0;

    if (!name)
        return 0;
    for (; name[len]; len++)
    {
        const char c = name[len];

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return 0;
        if (len >= DEVFS_NAME_MAX)
            return 0;
    }
    return len > 0;
}

/* The devfs state behind @dir, or NULL when @dir is not on a devfs mount. */
static devfs_state_t *devfs_state_of(vfs_inode_t *dir)
{
    if (!dir || !dir->pnode || !dir->sb)
        return NULL;
    if (dir->sb->pops != &devfs_provider_ops)
        return NULL;
    return ((devfs_node_t *)dir->pnode)->state;
}

static devfs_node_t *devfs_find_locked(devfs_state_t *st, const char *name,
                                       size_t len)
{
    for (devfs_node_t *n = st->nodes; n; n = n->next)
    {
        if (n->removed)
            continue;
        if (strlen(n->name) == len && memcmp(n->name, name, len) == 0)
            return n;
    }
    return NULL;
}

/* Append one node; caller holds st->lock. */
static void devfs_append_locked(devfs_state_t *st, devfs_node_t *n)
{
    n->seq = st->next_seq++;
    n->next = NULL;
    if (st->tail)
        st->tail->next = n;
    else
        st->nodes = n;
    st->tail = n;
}

static devfs_node_t *devfs_node_alloc(devfs_state_t *st, const char *name,
                                      uint32_t kind, uint32_t ino,
                                      uint32_t rdev, uid_t uid, gid_t gid,
                                      uint16_t mode, int builtin)
{
    devfs_node_t *n = kmalloc(sizeof(*n));

    if (!n)
        return NULL;
    memset(n, 0, sizeof(*n));
    n->state = st;
    if (name)
    {
        size_t len = strlen(name);

        if (len > DEVFS_NAME_MAX)
            len = DEVFS_NAME_MAX;
        memcpy(n->name, name, len);
        n->name[len] = '\0';
    }
    n->kind = kind;
    n->ino = ino;
    n->rdev = rdev;
    n->builtin = (uint8_t)(builtin ? 1 : 0);
    object_security_init(&n->sec, uid, gid, mode);
    return n;
}

/* Map a server errno-style status to the VFS vocabulary. */
static int devfs_vfs_from_errno(int err)
{
    if (err >= 0)
        return VFS_OK;
    switch (-err)
    {
    case ENOENT:    return VFS_ERR_NOT_FOUND;
    case ENOTDIR:   return VFS_ERR_NOT_DIR;
    case EISDIR:    return VFS_ERR_IS_DIR;
    case EACCES:    return VFS_ERR_ACCESS;
    case EPERM:     return VFS_ERR_PERM;
    case EROFS:     return VFS_ERR_READ_ONLY;
    case EEXIST:    return VFS_ERR_EXISTS;
    case ENOSPC:    return VFS_ERR_NO_SPACE;
    case ENOTEMPTY: return VFS_ERR_NOT_EMPTY;
    case EXDEV:     return VFS_ERR_EXDEV;
    case ENAMETOOLONG: return VFS_ERR_NAME;
    case EBUSY:     return VFS_ERR_BUSY;
    case ENOMEM:    return VFS_ERR_NO_MEMORY;
    case EINVAL:    return VFS_ERR_INVALID;
    case EIO:
    case EPIPE:
    case ENODEV:
    default:        return VFS_ERR_IO;
    }
}

static void devfs_mark_dead(devfs_node_t *n)
{
    if (n)
        __atomic_store_n(&n->dead, 1u, __ATOMIC_RELEASE);
}

/* Fill the credential snapshot the server sees. */
static void devfs_fill_cred(devfs_cred_t *out, const cred_t *c)
{
    memset(out, 0, sizeof(*out));
    if (!c)
        return;
    out->uid = c->uid;
    out->euid = c->euid;
    out->suid = c->suid;
    out->gid = c->gid;
    out->egid = c->egid;
    out->sgid = c->sgid;
    out->ngroups = c->ngroups;
    for (uint32_t i = 0; i < c->ngroups && i < 32; i++)
        out->groups[i] = c->groups[i];
    out->cap_permitted_lo = (uint32_t)c->cap_permitted;
    out->cap_permitted_hi = (uint32_t)(c->cap_permitted >> 32);
    out->cap_effective_lo = (uint32_t)c->cap_effective;
    out->cap_effective_hi = (uint32_t)(c->cap_effective >> 32);
    out->cap_inheritable_lo = (uint32_t)c->cap_inheritable;
    out->cap_inheritable_hi = (uint32_t)(c->cap_inheritable >> 32);
}

/*
 * One device RPC.  @in/@in_len is the request payload, @out/@out_cap the
 * reply payload.  Returns a VFS status.
 */
static int devfs_rpc(devfs_node_t *n, uint32_t op, uint32_t flags,
                     uint32_t token, uint64_t off, uint32_t cmd,
                     const void *in, uint32_t in_len,
                     void *out, uint32_t out_cap, uint32_t *token_out,
                     uint32_t *data_out, uint16_t *revents)
{
    object_header_t *window = NULL;
    uint8_t *win;
    uintptr_t msg[4];
    uintptr_t reply[4];
    devfs_req_t *req;
    devfs_rep_t *rep;
    cred_t *cred;
    int wfd;
    int rc;

    if (!n || !n->ep)
        return VFS_ERR_INVALID;
    if (in_len > DEVFS_REQ_DATA_MAX)
        return VFS_ERR_INVALID;
    if (__atomic_load_n(&n->dead, __ATOMIC_ACQUIRE))
        return VFS_ERR_IO;

    /* A server that closed its last receive handle is gone: fail fast
     * instead of waiting for the call deadline. */
    if (ipc_endpoint_status(n->ep) < 0)
    {
        devfs_mark_dead(n);
        return VFS_ERR_IO;
    }

    rc = shm_kernel_create(DEVFS_WINDOW_SIZE, &window);
    if (rc < 0)
        return VFS_ERR_NO_MEMORY;
    win = shm_kernel_addr(window);
    if (!win)
    {
        object_dereference(window);
        return VFS_ERR_INVALID;
    }

    req = (devfs_req_t *)win;
    memset(req, 0, sizeof(*req));
    req->magic = DEVFS_MAGIC;
    req->version = DEVFS_VERSION;
    req->op = op;
    req->flags = flags;
    req->token = token;
    req->data_len = in_len;
    req->data_cap = (op == DEVFS_OP_READ) ? out_cap : in_len;
    req->cmd = cmd;
    req->offset = off;
    cred = cred_current_get();
    devfs_fill_cred(&req->cred, cred);
    if (cred)
        cred_put(cred);
    if (in_len && in)
        memcpy(win + sizeof(*req), in, in_len);

    /* The installed handle owns one reference; keep ours for the reply. */
    object_reference(window);
    wfd = fd_install_object_for_task(task_get_current(), window,
                                     OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE |
                                         OBJECT_ACCESS_TRANSFER);
    if (wfd < 0)
    {
        object_dereference(window);
        object_dereference(window);
        return VFS_ERR_NO_MEMORY;
    }

    msg[0] = DEVFS_MSG_REQ;
    msg[1] = n->rdev;
    msg[2] = 0;
    msg[3] = 0;
    rc = ipc_kernel_call_cap_timeout(n->ep, msg, (uintptr_t)wfd,
                                    DEVFS_CALL_TIMEOUT_TICKS, reply);
    fd_close(wfd);
    if (rc < 0)
    {
        devfs_mark_dead(n);
        object_dereference(window);
        return VFS_ERR_IO;
    }

    rep = (devfs_rep_t *)win;
    if (rep->magic != DEVFS_REP_MAGIC)
    {
        devfs_mark_dead(n);
        object_dereference(window);
        return VFS_ERR_IO;
    }

    rc = devfs_vfs_from_errno(rep->status);
    if (rc == VFS_OK)
    {
        if (token_out)
            *token_out = rep->token;
        if (data_out)
            *data_out = rep->data_len;
        if (revents)
            *revents = (uint16_t)rep->flags;
        if (out && out_cap && rep->data_len)
        {
            uint32_t copy = rep->data_len;

            if (copy > out_cap)
                copy = out_cap;
            memcpy(out, win + sizeof(*rep), copy);
        }
    }
    object_dereference(window);
    return rc;
}

/* Built-in node semantics. */
static intptr_t devfs_builtin_read(devfs_node_t *n, void *buf, size_t len)
{
    if (strcmp(n->name, "null") == 0)
        return 0;
    if (strcmp(n->name, "zero") == 0 || strcmp(n->name, "full") == 0)
    {
        memset(buf, 0, len);
        return (intptr_t)len;
    }
    if (strcmp(n->name, "random") == 0 || strcmp(n->name, "urandom") == 0)
    {
        random_bytes(buf, len);
        return (intptr_t)len;
    }
    if (strcmp(n->name, "console") == 0)
    {
        size_t done = 0;

        if (console_input_read(buf, len, &done) < 0)
            return VFS_ERR_IO;
        return (intptr_t)done;
    }
    return VFS_ERR_INVALID;
}

static intptr_t devfs_builtin_write(devfs_node_t *n, const void *buf,
                                   size_t len)
{
    if (strcmp(n->name, "null") == 0 || strcmp(n->name, "zero") == 0 ||
        strcmp(n->name, "random") == 0 || strcmp(n->name, "urandom") == 0)
        return (intptr_t)len;
    if (strcmp(n->name, "full") == 0)
        return VFS_ERR_NO_SPACE;
    if (strcmp(n->name, "console") == 0)
    {
        console_write(buf, len);
        return (intptr_t)len;
    }
    return VFS_ERR_INVALID;
}

/* ------------------------------------------------------------------ */
/* Provider operations                                                */
/* ------------------------------------------------------------------ */

static int devfs_security(prov_node_t *pn, object_security_t *out)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    uint32_t irq;

    if (!n || !out)
        return VFS_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    spin_lock_irqsave(&n->state->lock, &irq);
    out->owner_uid = n->sec.owner_uid;
    out->owner_gid = n->sec.owner_gid;
    out->mode = n->sec.mode;
    out->acl = acl_get(n->sec.acl);
    spin_unlock_irqrestore(&n->state->lock, irq);
    return VFS_OK;
}

static int devfs_stat(prov_node_t *pn, vfs_stat_t *st)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    uint32_t irq;

    if (!n || !st)
        return VFS_ERR_INVALID;
    memset(st, 0, sizeof(*st));
    spin_lock_irqsave(&n->state->lock, &irq);
    st->ino = n->ino;
    st->type = (vfs_node_type_t)n->kind;
    st->size = 0;
    st->nlink = n->is_root ? 2u : 1u;
    st->mode = n->sec.mode;
    st->uid = n->sec.owner_uid;
    st->gid = n->sec.owner_gid;
    st->rdev = n->is_root ? 0u : n->rdev;
    spin_unlock_irqrestore(&n->state->lock, irq);
    return VFS_OK;
}

static int devfs_lookup(prov_node_t *dir_pn, const char *name, size_t len,
                        prov_node_t **out)
{
    devfs_node_t *dir = (devfs_node_t *)dir_pn;
    devfs_node_t *found;
    uint32_t irq;

    if (!dir || !name || !out || len == 0 || len > DEVFS_NAME_MAX)
        return VFS_ERR_INVALID;
    if (!dir->is_root)
        return VFS_ERR_NOT_DIR;

    spin_lock_irqsave(&dir->state->lock, &irq);
    found = devfs_find_locked(dir->state, name, len);
    spin_unlock_irqrestore(&dir->state->lock, irq);
    if (!found)
        return VFS_ERR_NOT_FOUND;
    *out = (prov_node_t *)found;
    return VFS_OK;
}

static int devfs_create(prov_node_t *dir, const char *name, size_t len,
                        unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)mode;
    (void)c;
    (void)out;
    /* Device nodes are published by dev_register(), never by open(O_CREAT). */
    return VFS_ERR_PERM;
}

static int devfs_mkdir(prov_node_t *dir, const char *name, size_t len,
                       unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)mode;
    (void)c;
    (void)out;
    return VFS_ERR_PERM;
}

static int devfs_unlink(prov_node_t *dir_pn, const char *name, size_t len,
                        const cred_t *c)
{
    devfs_node_t *dir = (devfs_node_t *)dir_pn;
    devfs_node_t *n;
    uint32_t irq;

    if (!dir || !name || !c || len == 0 || len > DEVFS_NAME_MAX)
        return VFS_ERR_INVALID;
    if (!dir->is_root)
        return VFS_ERR_NOT_DIR;

    spin_lock_irqsave(&dir->state->lock, &irq);
    n = devfs_find_locked(dir->state, name, len);
    if (!n)
    {
        spin_unlock_irqrestore(&dir->state->lock, irq);
        return VFS_ERR_NOT_FOUND;
    }
    if (n->builtin)
    {
        spin_unlock_irqrestore(&dir->state->lock, irq);
        return VFS_ERR_PERM;
    }
    if (n->sec.owner_uid != c->euid && !cred_has_cap(c, CAP_FOWNER))
    {
        spin_unlock_irqrestore(&dir->state->lock, irq);
        return VFS_ERR_PERM;
    }
    n->removed = 1;
    spin_unlock_irqrestore(&dir->state->lock, irq);
    return VFS_OK;
}

static int devfs_rmdir(prov_node_t *dir, const char *name, size_t len,
                       const cred_t *c)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)c;
    return VFS_ERR_NOT_DIR;
}

static int devfs_rename(prov_node_t *old_dir, const char *old_name,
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
    return VFS_ERR_PERM;
}

static int devfs_link(prov_node_t *dir, const char *name, size_t len,
                      prov_node_t *target, const cred_t *c)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)target;
    (void)c;
    return VFS_ERR_PERM;
}

static int devfs_open(prov_node_t *pn, unsigned flags, const cred_t *c,
                      prov_file_t **out)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    struct prov_file *f;
    int rc;

    (void)c;
    if (!n || !out)
        return VFS_ERR_INVALID;

    f = kmalloc(sizeof(*f));
    if (!f)
        return VFS_ERR_NO_MEMORY;
    memset(f, 0, sizeof(*f));
    f->node = n;
    f->flags = flags;

    if (!n->builtin && !n->is_root)
    {
        rc = devfs_rpc(n, DEVFS_OP_OPEN, flags, 0, 0, 0, NULL, 0, NULL, 0,
                       &f->token, NULL, NULL);
        if (rc != VFS_OK)
        {
            kfree(f);
            return rc;
        }
    }
    *out = (prov_file_t *)f;
    return VFS_OK;
}

static int devfs_release(prov_file_t *pf)
{
    struct prov_file *f = (struct prov_file *)pf;

    if (!f)
        return VFS_OK;
    if (f->node && !f->node->builtin && !f->node->is_root)
        (void)devfs_rpc(f->node, DEVFS_OP_CLOSE, 0, f->token, 0, 0, NULL, 0,
                        NULL, 0, NULL, NULL, NULL);
    kfree(f);
    return VFS_OK;
}

static intptr_t devfs_read(prov_file_t *pf, void *buf, size_t n, int64_t off)
{
    struct prov_file *f = (struct prov_file *)pf;
    uint32_t done = 0;
    int rc;

    if (!f || (!buf && n))
        return VFS_ERR_INVALID;
    if (f->node->is_root)
        return VFS_ERR_IS_DIR;
    if (off < 0)
        return VFS_ERR_INVALID;
    if (f->node->builtin)
        return devfs_builtin_read(f->node, buf, n);
    if (n > DEVFS_REP_DATA_MAX)
        n = DEVFS_REP_DATA_MAX;
    rc = devfs_rpc(f->node, DEVFS_OP_READ, 0, f->token, (uint64_t)off, 0,
                   NULL, 0, buf, (uint32_t)n, NULL, &done, NULL);
    return rc == VFS_OK ? (intptr_t)done : rc;
}

static intptr_t devfs_write(prov_file_t *pf, const void *buf, size_t n,
                            int64_t off)
{
    struct prov_file *f = (struct prov_file *)pf;
    uint32_t done = 0;
    int rc;

    if (!f || (!buf && n))
        return VFS_ERR_INVALID;
    if (f->node->is_root)
        return VFS_ERR_IS_DIR;
    if (off < 0)
        return VFS_ERR_INVALID;
    if (f->node->builtin)
        return devfs_builtin_write(f->node, buf, n);
    if (n > DEVFS_REQ_DATA_MAX)
        n = DEVFS_REQ_DATA_MAX;
    rc = devfs_rpc(f->node, DEVFS_OP_WRITE, 0, f->token, (uint64_t)off, 0,
                   buf, (uint32_t)n, NULL, 0, NULL, &done, NULL);
    return rc == VFS_OK ? (intptr_t)done : rc;
}

static int devfs_readdir(prov_file_t *pf, dirent_t *out, uint64_t *cookie)
{
    struct prov_file *f = (struct prov_file *)pf;
    devfs_node_t *n;
    uint32_t irq;
    uint32_t pos = 0;

    if (!f || !out || !cookie)
        return VFS_ERR_INVALID;
    if (!f->node->is_root)
        return VFS_ERR_NOT_DIR;

    memset(out, 0, sizeof(*out));
    spin_lock_irqsave(&f->node->state->lock, &irq);
    for (n = f->node->state->nodes; n; n = n->next, pos++)
    {
        if (pos < (uint32_t)*cookie)
            continue;
        if (n->removed)
            continue;
        out->ino = n->ino;
        out->type = (uint8_t)n->kind;
        {
            size_t len = strlen(n->name);

            if (len > VFS_NAME_MAX)
                len = VFS_NAME_MAX;
            memcpy(out->name, n->name, len);
            out->name[len] = '\0';
        }
        *cookie = (uint64_t)pos + 1;
        spin_unlock_irqrestore(&f->node->state->lock, irq);
        return VFS_OK;
    }
    *cookie = pos;
    spin_unlock_irqrestore(&f->node->state->lock, irq);
    return VFS_ERR_NOT_FOUND;
}

static int devfs_setattr(prov_node_t *pn, const attr_change_t *ch,
                         const cred_t *c)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    acl_t *old = NULL;
    uint32_t irq;

    (void)c;
    if (!n || !ch)
        return VFS_ERR_INVALID;
    if (ch->mask & ~(VFS_ATTR_MODE | VFS_ATTR_UID | VFS_ATTR_GID))
        return VFS_ERR_INVALID;

    spin_lock_irqsave(&n->state->lock, &irq);
    if (ch->mask & VFS_ATTR_MODE)
        old = object_security_set_mode(&n->sec, ch->mode);
    if (ch->mask & VFS_ATTR_UID)
        n->sec.owner_uid = ch->uid;
    if (ch->mask & VFS_ATTR_GID)
        n->sec.owner_gid = ch->gid;
    spin_unlock_irqrestore(&n->state->lock, irq);

    acl_put(old);
    return VFS_OK;
}

static int devfs_acl_get(prov_node_t *pn, acl_t **out)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    acl_t *acl;
    uint16_t mode;
    uint32_t irq;

    if (!n || !out)
        return -EINVAL;
    *out = NULL;

    spin_lock_irqsave(&n->state->lock, &irq);
    acl = acl_get(n->sec.acl);
    mode = n->sec.mode;
    spin_unlock_irqrestore(&n->state->lock, irq);

    if (acl)
    {
        *out = acl;
        return 0;
    }
    return acl_from_mode(mode, out);
}

static int devfs_acl_set(prov_node_t *pn, const acl_t *acl, const cred_t *c)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    acl_t *copy;
    acl_t *old;
    uint32_t irq;

    (void)c;
    if (!n || !acl)
        return -EINVAL;
    copy = acl_clone(acl);
    if (!copy)
        return -ENOMEM;

    spin_lock_irqsave(&n->state->lock, &irq);
    old = n->sec.acl;
    n->sec.acl = copy;
    n->sec.mode = acl_mode_sync(copy, n->sec.mode);
    spin_unlock_irqrestore(&n->state->lock, irq);

    acl_put(old);
    return 0;
}

static int devfs_acl_delete(prov_node_t *pn, const cred_t *c)
{
    devfs_node_t *n = (devfs_node_t *)pn;
    acl_t *old;
    uint32_t irq;

    (void)c;
    if (!n)
        return -EINVAL;

    spin_lock_irqsave(&n->state->lock, &irq);
    old = n->sec.acl;
    n->sec.acl = NULL;
    spin_unlock_irqrestore(&n->state->lock, irq);

    acl_put(old);
    return 0;
}

static int devfs_ctl(prov_file_t *pf, unsigned cmd, void *arg, size_t len)
{
    struct prov_file *f = (struct prov_file *)pf;
    uint32_t out_len = 0;
    int rc;

    if (!f)
        return VFS_ERR_INVALID;
    if (f->node->builtin || f->node->is_root)
        return VFS_ERR_INVALID;
    rc = devfs_rpc(f->node, DEVFS_OP_CTL, 0, f->token, 0, cmd, arg,
                   (uint32_t)len, arg, (uint32_t)len, NULL, &out_len, NULL);
    return rc;
}

static short devfs_poll(prov_file_t *pf, short events, poll_table_t *pt)
{
    struct prov_file *f = (struct prov_file *)pf;
    uint16_t revents = 0;
    int rc;

    (void)pt;
    if (!f || f->node->builtin || f->node->is_root)
        return 0;
    rc = devfs_rpc(f->node, DEVFS_OP_POLL, (uint32_t)(uint16_t)events,
                   f->token, 0, 0, NULL, 0, NULL, 0, NULL, NULL, &revents);
    return rc == VFS_OK ? (short)revents : 0;
}

static const vfs_provider_ops_t devfs_provider_ops = {
    .security = devfs_security,
    .lookup = devfs_lookup,
    .create = devfs_create,
    .mkdir = devfs_mkdir,
    .unlink = devfs_unlink,
    .rmdir = devfs_rmdir,
    .rename = devfs_rename,
    .link = devfs_link,
    .open = devfs_open,
    .release = devfs_release,
    .read = devfs_read,
    .write = devfs_write,
    .readdir = devfs_readdir,
    .stat = devfs_stat,
    .setattr = devfs_setattr,
    .acl_get = devfs_acl_get,
    .acl_set = devfs_acl_set,
    .acl_delete = devfs_acl_delete,
    .ctl = devfs_ctl,
    .poll = devfs_poll,
};

/* ------------------------------------------------------------------ */
/* Mount lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void devfs_destroy_super(mount_t *m)
{
    devfs_state_t *st;

    if (!m)
        return;
    st = (devfs_state_t *)m->provider_data;
    if (!st)
        return;
    m->provider_data = NULL;

    for (devfs_node_t *n = st->nodes; n;)
    {
        devfs_node_t *next = n->next;

        object_security_release(&n->sec);
        if (n->ep)
            object_dereference(n->ep);
        kfree(n);
        n = next;
    }
    if (st->root)
    {
        object_security_release(&st->root->sec);
        kfree(st->root);
    }
    kfree(st);
}

static const vfs_super_ops_t devfs_super_ops = {
    .destroy_inode = NULL,
    .destroy_super = devfs_destroy_super,
};

static int devfs_vfs_mount(mount_t *m, void *dev)
{
    devfs_state_t *st;
    uint32_t irq;

    (void)dev;
    if (!m)
        return VFS_ERR_INVALID;

    st = kmalloc(sizeof(*st));
    if (!st)
        return VFS_ERR_NO_MEMORY;
    memset(st, 0, sizeof(*st));
    st->mount = m;
    st->lock = (spinlock_t)SPINLOCK_INIT;
    st->next_ino = 1;
    st->next_minor = 1;
    st->next_seq = 0;

    m->provider_data = st;
    m->pops = &devfs_provider_ops;
    m->ops = &devfs_super_ops;

    st->root = devfs_node_alloc(st, "", VFS_DIR, 0, 0, m->mount_sec.uid,
                                m->mount_sec.gid, m->mount_sec.dir_mode, 1);
    if (!st->root)
    {
        devfs_destroy_super(m);
        return VFS_ERR_NO_MEMORY;
    }
    st->root->is_root = 1;

    for (size_t i = 0; i < sizeof(devfs_builtins) / sizeof(devfs_builtins[0]);
         i++)
    {
        devfs_node_t *n = devfs_node_alloc(
            st, devfs_builtins[i].name, devfs_builtins[i].kind,
            st->next_ino++, DEVFS_RDEV(DEVFS_MAJOR_BUILTIN,
                                       devfs_builtins[i].minor),
            0, 0, 0666u, 1);

        if (!n)
        {
            devfs_destroy_super(m);
            return VFS_ERR_NO_MEMORY;
        }
        spin_lock_irqsave(&st->lock, &irq);
        devfs_append_locked(st, n);
        spin_unlock_irqrestore(&st->lock, irq);
    }

    m->root = vfs_provider_inode(m, (prov_node_t *)st->root);
    if (!m->root)
    {
        devfs_destroy_super(m);
        return VFS_ERR_NO_MEMORY;
    }
    return VFS_OK;
}

const vfs_fs_type_t devfs_fs_type = {
    .name = "dev",
    .mount = devfs_vfs_mount,
};

int devfs_mount(const char *target, uid_t uid, gid_t gid, uint16_t mode,
                uint32_t flags)
{
    mount_sec_t sec;
    int rc;

    if (!target || strcmp(target, "/dev") != 0)
        return -EINVAL;

    memset(&sec, 0, sizeof(sec));
    sec.uid = uid;
    sec.gid = gid;
    sec.file_mode = 0666u;
    sec.dir_mode = mode;
    sec.flags = flags & MS_VALID_FLAGS;

    rc = vfs_mount_full("/dev", &devfs_fs_type, NULL, &sec, "devfs");
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

/* ------------------------------------------------------------------ */
/* Registration                                                       */
/* ------------------------------------------------------------------ */

/* Snapshot the /dev root descriptor under the state lock. */
static void devfs_root_sec(devfs_state_t *st, object_security_t *out)
{
    uint32_t irq;

    memset(out, 0, sizeof(*out));
    spin_lock_irqsave(&st->lock, &irq);
    out->owner_uid = st->root->sec.owner_uid;
    out->owner_gid = st->root->sec.owner_gid;
    out->mode = st->root->sec.mode;
    out->acl = acl_get(st->root->sec.acl);
    spin_unlock_irqrestore(&st->lock, irq);
}

int devfs_register(vfs_inode_t *dir, const char *name, object_header_t *ep,
                   uint32_t kind, const mupix_dev_sec_t *sec,
                   const cred_t *c)
{
    devfs_state_t *st;
    devfs_node_t *n;
    object_security_t root_sec;
    uint32_t irq;
    int rc;

    if (!dir || !name || !ep || !sec || !c)
        return -EINVAL;
    if (!devfs_name_valid(name))
        return -EINVAL;
    if (kind != VFS_CHR && kind != VFS_BLK)
        return -EINVAL;
    if ((sec->mode & ~(uint32_t)0777u) != 0)
        return -EINVAL;

    st = devfs_state_of(dir);
    if (!st || !st->root || dir->pnode != (prov_node_t *)st->root)
        return -ENOTDIR;

    /* The directory's own write+search right is the registration right. */
    devfs_root_sec(st, &root_sec);
    rc = security_check(c, &root_sec, R_WRITE | R_EXEC,
                        st->mount ? st->mount->mount_sec.flags : 0u, 1);
    object_security_release(&root_sec);
    if (rc < 0)
        return rc;

    /* V10 ownership rules: never let a caller label a node with an
     * identity it does not have, unless it holds CAP_CHOWN. */
    if (sec->uid != c->euid && !cred_has_cap(c, CAP_CHOWN))
        return -EPERM;
    if (sec->gid != c->egid && !cred_in_group(c, sec->gid) &&
        !cred_has_cap(c, CAP_CHOWN))
        return -EPERM;

    n = devfs_node_alloc(st, name, kind, 0, 0, sec->uid, sec->gid,
                         (uint16_t)sec->mode, 0);
    if (!n)
        return -ENOMEM;
    object_reference(ep);
    n->ep = ep;

    spin_lock_irqsave(&st->lock, &irq);
    if (devfs_find_locked(st, name, strlen(name)))
    {
        spin_unlock_irqrestore(&st->lock, irq);
        object_dereference(n->ep);
        object_security_release(&n->sec);
        kfree(n);
        return -EEXIST;
    }
    n->ino = st->next_ino++;
    n->rdev = DEVFS_RDEV(DEVFS_MAJOR_DYNAMIC, st->next_minor++ & 0xFFFFu);
    devfs_append_locked(st, n);
    spin_unlock_irqrestore(&st->lock, irq);
    return 0;
}

int devfs_unregister(vfs_inode_t *dir, const char *name, const cred_t *c)
{
    devfs_state_t *st;
    devfs_node_t *n;
    uint32_t irq;

    if (!dir || !name || !c)
        return -EINVAL;
    if (!devfs_name_valid(name))
        return -EINVAL;

    st = devfs_state_of(dir);
    if (!st || !st->root || dir->pnode != (prov_node_t *)st->root)
        return -ENOTDIR;

    spin_lock_irqsave(&st->lock, &irq);
    n = devfs_find_locked(st, name, strlen(name));
    if (!n)
    {
        spin_unlock_irqrestore(&st->lock, irq);
        return -ENOENT;
    }
    if (n->builtin)
    {
        spin_unlock_irqrestore(&st->lock, irq);
        return -EPERM;
    }
    if (n->sec.owner_uid != c->euid && !cred_has_cap(c, CAP_FOWNER))
    {
        spin_unlock_irqrestore(&st->lock, irq);
        return -EPERM;
    }
    n->removed = 1;
    spin_unlock_irqrestore(&st->lock, irq);
    return 0;
}
