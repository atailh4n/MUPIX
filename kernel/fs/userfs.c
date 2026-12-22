// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/userfs.h>

#include <cred.h>
#include <mount.h>
#include <security.h>
#include <userfs.h>

#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

#include <arch/spinlock.h>

#include <string.h>

/*
 * userfs provider (task 02 V5): a VFS provider backed by a user-space
 * filesystem server over legacy 4-word IPC.  One request transfers one
 * shared-memory window capability (see <userfs.h> for the wire format).
 *
 * Nodes are identified by their full path and cached until unmount; the
 * server owns the real objects.  Open files hold a server-side token.
 * A failed call means the server is gone: the mount is marked dead and
 * detached, every later operation is -EIO and a new open is -ENODEV.
 */

typedef struct userfs_state userfs_state_t;

/*
 * A server call that never returns means the server is gone: the endpoint
 * object may outlive the server process while another handle exists, so a
 * blocked call cannot rely on the endpoint being destroyed.  Five seconds
 * at the 100 Hz scheduler tick is far longer than any healthy request.
 */
#define UFS_CALL_TIMEOUT_TICKS 500u

struct prov_node {
    userfs_state_t *st;
    uint32_t ino;
    uint32_t type;
    char path[UFS_PATH_MAX];
    struct prov_node *next;
};

struct prov_file {
    userfs_state_t *st;
    uint32_t id;
    uint32_t type;
};

typedef struct userfs_state {
    mount_t *mount;
    struct object_header *ep; /* endpoint of the server (referenced) */
    uint32_t volume_id;
    spinlock_t lock; /* protects nodes and dead */
    struct prov_node *nodes;
    uint32_t node_count;
    uint8_t dead;
    uint8_t mounted_ok; /* the mount callback completed */
} userfs_state_t;

static const vfs_provider_ops_t userfs_provider_ops;

/* Translate a server errno into the VFS's status vocabulary. */
static int vfs_from_errno(int err)
{
    if (err >= 0)
        return VFS_OK;

    switch (-err)
    {
    case ENOENT:       return VFS_ERR_NOT_FOUND;
    case ENOTDIR:      return VFS_ERR_NOT_DIR;
    case EISDIR:       return VFS_ERR_IS_DIR;
    case EACCES:       return VFS_ERR_ACCESS;
    case EPERM:        return VFS_ERR_PERM;
    case EROFS:        return VFS_ERR_READ_ONLY;
    case EEXIST:       return VFS_ERR_EXISTS;
    case ENOSPC:       return VFS_ERR_NO_SPACE;
    case ENOTEMPTY:    return VFS_ERR_NOT_EMPTY;
    case EXDEV:        return VFS_ERR_EXDEV;
    case ENAMETOOLONG: return VFS_ERR_NAME;
    case EBUSY:        return VFS_ERR_BUSY;
    case ENOMEM:       return VFS_ERR_NO_MEMORY;
    case EINVAL:       return VFS_ERR_INVALID;
    case EIO:
    case EPIPE:
    case ENODEV:
    default:           return VFS_ERR_IO;
    }
}

static int state_is_dead(userfs_state_t *st)
{
    int dead;
    uint32_t irq;

    spin_lock_irqsave(&st->lock, &irq);
    dead = st->dead;
    spin_unlock_irqrestore(&st->lock, irq);
    return dead;
}

/* Mark the mount dead once and detach it from the namespace. */
static void userfs_mark_dead(userfs_state_t *st)
{
    uint32_t irq;
    int first = 0;

    spin_lock_irqsave(&st->lock, &irq);
    if (!st->dead)
    {
        st->dead = 1;
        first = 1;
    }
    spin_unlock_irqrestore(&st->lock, irq);

    (void)first; /* the mount stays attached in the EIO state (plan §3.3) */
}

static void fill_cred(ufs_cred_t *out)
{
    cred_t *c = cred_current_get();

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
    cred_put(c);
}

/*
 * One RPC: build the window, transfer it to the server, wait for the reply
 * and copy the reply payload out.  @in/@in_len is the request payload,
 * @out/@out_cap the reply payload.
 */
static int ufs_rpc(userfs_state_t *st, ufs_req_t *req, const void *in,
                   uint32_t in_len, ufs_rep_t *rep, void *out,
                   uint32_t out_cap)
{
    struct object_header *window = NULL;
    uint8_t *win;
    uintptr_t msg[4];
    uintptr_t reply[4];
    int wfd;
    int rc;

    if (!st || !st->ep || !req || !rep)
        return VFS_ERR_INVALID;
    if (in_len > UFS_REQ_DATA_MAX)
        return VFS_ERR_INVALID;
    /* Node operations on a dead mount are ENODEV; open files are EIO. */
    if (state_is_dead(st))
        return VFS_ERR_NO_MOUNT;

    req->magic = UFS_MAGIC;
    req->version = UFS_VERSION;
    req->volume_id = st->volume_id;
    fill_cred(&req->cred);

    rc = shm_kernel_create(UFS_WINDOW_SIZE, &window);
    if (rc < 0)
        return VFS_ERR_NO_MEMORY;
    win = shm_kernel_addr(window);
    if (!win)
    {
        object_dereference(window);
        return VFS_ERR_INVALID;
    }

    memcpy(win, req, sizeof(*req));
    if (in_len)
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

    msg[0] = UFS_MSG_REQ;
    msg[1] = st->volume_id;
    msg[2] = 0;
    msg[3] = 0;
    rc = ipc_kernel_call_cap_timeout(st->ep, msg, (uintptr_t)wfd,
                                    UFS_CALL_TIMEOUT_TICKS, reply);
    fd_close(wfd);
    if (rc < 0)
    {
        object_dereference(window);
        userfs_mark_dead(st);
        return VFS_ERR_IO;
    }

    memcpy(rep, win, sizeof(*rep));
    if (rep->magic != UFS_REP_MAGIC)
    {
        object_dereference(window);
        userfs_mark_dead(st);
        return VFS_ERR_IO;
    }
    if (rep->data_len && out && out_cap)
    {
        uint32_t n = rep->data_len;

        if (n > out_cap)
            n = out_cap;
        memcpy(out, win + sizeof(*rep), n);
    }
    object_dereference(window);
    return vfs_from_errno(rep->status);
}

/* ------------------------------------------------------------------ */
/* Node cache                                                         */
/* ------------------------------------------------------------------ */

static struct prov_node *node_get(userfs_state_t *st, const char *path,
                                  uint32_t type, uint32_t ino)
{
    struct prov_node *n;
    uint32_t irq;

    spin_lock_irqsave(&st->lock, &irq);
    for (n = st->nodes; n; n = n->next)
    {
        if (strcmp(n->path, path) == 0)
        {
            spin_unlock_irqrestore(&st->lock, irq);
            return n;
        }
    }
    spin_unlock_irqrestore(&st->lock, irq);

    n = kmalloc(sizeof(*n));
    if (!n)
        return NULL;
    if (strlen(path) >= sizeof(n->path))
    {
        kfree(n);
        return NULL;
    }
    memset(n, 0, sizeof(*n));
    n->st = st;
    n->ino = ino;
    n->type = type;
    strcpy(n->path, path);

    spin_lock_irqsave(&st->lock, &irq);
    for (struct prov_node *e = st->nodes; e; e = e->next)
    {
        if (strcmp(e->path, path) == 0)
        {
            spin_unlock_irqrestore(&st->lock, irq);
            kfree(n);
            return e;
        }
    }
    n->next = st->nodes;
    st->nodes = n;
    st->node_count++;
    spin_unlock_irqrestore(&st->lock, irq);
    return n;
}

/* Join @dir and @name into @out ("/", "/a", "/a/b"). */
static int join_path(const char *dir, const char *name, char *out, size_t cap)
{
    size_t d = strlen(dir);
    size_t n = strlen(name);

    if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return VFS_ERR_INVALID;
    if (d + 1 + n + 1 > cap)
        return VFS_ERR_NAME;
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
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* Provider operations                                                */
/* ------------------------------------------------------------------ */

static int userfs_security(prov_node_t *pn, object_security_t *out)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;
    acl_entry_t entries[UFS_ACL_MAX];
    int rc;

    if (!n || !out)
        return VFS_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));

    req.op = UFS_OP_GETSEC;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    if (req.path_len > UFS_PATH_MAX)
        return VFS_ERR_NAME;
    rc = ufs_rpc(n->st, &req, n->path, req.path_len, &rep, entries,
                 sizeof(entries));
    if (rc != VFS_OK)
        return rc;

    out->owner_uid = rep.uid;
    out->owner_gid = rep.gid;
    out->mode = (uint16_t)rep.mode;
    if (rep.n_acl)
    {
        acl_t *acl = acl_alloc();

        if (!acl)
            return VFS_ERR_NO_MEMORY;
        if (rep.n_acl > UFS_ACL_MAX)
        {
            acl_put(acl);
            return VFS_ERR_INVALID;
        }
        for (uint32_t i = 0; i < rep.n_acl; i++)
            acl->e[i] = entries[i];
        acl->n = (uint8_t)rep.n_acl;
        out->acl = acl;
    }
    return VFS_OK;
}

static int userfs_lookup(prov_node_t *dir_pn, const char *name, size_t len,
                         prov_node_t **out)
{
    struct prov_node *dir = dir_pn;
    char path[UFS_PATH_MAX];
    char comp[VFS_NAME_MAX + 1];
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!dir || !name || !out || len == 0 || len > VFS_NAME_MAX)
        return VFS_ERR_INVALID;
    memcpy(comp, name, len);
    comp[len] = '\0';
    rc = join_path(dir->path, comp, path, sizeof(path));
    if (rc != VFS_OK)
        return rc;

    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_LOOKUP;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(path) + 1;
    rc = ufs_rpc(dir->st, &req, path, req.path_len, &rep, NULL, 0);
    if (rc != VFS_OK)
        return rc;
    *out = node_get(dir->st, path, rep.type, rep.ino);
    return *out ? VFS_OK : VFS_ERR_NO_MEMORY;
}

static int userfs_create_common(prov_node_t *dir_pn, const char *name,
                                size_t len, unsigned mode, prov_node_t **out,
                                uint32_t op)
{
    struct prov_node *dir = dir_pn;
    char path[UFS_PATH_MAX];
    char comp[VFS_NAME_MAX + 1];
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!dir || !name || len == 0 || len > VFS_NAME_MAX)
        return VFS_ERR_INVALID;
    memcpy(comp, name, len);
    comp[len] = '\0';
    rc = join_path(dir->path, comp, path, sizeof(path));
    if (rc != VFS_OK)
        return rc;

    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = op;
    req.mode = mode;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(dir->path) + 1;
    req.data_off = req.path_len;
    req.data_len = (uint32_t)strlen(comp) + 1;
    {
        char payload[UFS_PATH_MAX + VFS_NAME_MAX + 1];

        memcpy(payload, dir->path, req.path_len);
        memcpy(payload + req.path_len, comp, req.data_len);
        rc = ufs_rpc(dir->st, &req, payload, req.path_len + req.data_len,
                     &rep, NULL, 0);
    }
    if (rc != VFS_OK)
        return rc;
    if (out)
    {
        *out = node_get(dir->st, path, rep.type, rep.ino);
        if (!*out)
            return VFS_ERR_NO_MEMORY;
    }
    return VFS_OK;
}

static int userfs_create(prov_node_t *dir, const char *name, size_t len,
                         unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)c;
    return userfs_create_common(dir, name, len, mode, out, UFS_OP_CREATE);
}

static int userfs_mkdir(prov_node_t *dir, const char *name, size_t len,
                        unsigned mode, const cred_t *c, prov_node_t **out)
{
    (void)c;
    return userfs_create_common(dir, name, len, mode, out, UFS_OP_MKDIR);
}

static int userfs_unlink_common(prov_node_t *dir_pn, const char *name,
                                size_t len, uint32_t op)
{
    struct prov_node *dir = dir_pn;
    char comp[VFS_NAME_MAX + 1];
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!dir || !name || len == 0 || len > VFS_NAME_MAX)
        return VFS_ERR_INVALID;
    memcpy(comp, name, len);
    comp[len] = '\0';

    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = op;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(dir->path) + 1;
    req.data_off = req.path_len;
    req.data_len = (uint32_t)strlen(comp) + 1;
    {
        char payload[UFS_PATH_MAX + VFS_NAME_MAX + 1];

        memcpy(payload, dir->path, req.path_len);
        memcpy(payload + req.path_len, comp, req.data_len);
        rc = ufs_rpc(dir->st, &req, payload, req.path_len + req.data_len,
                     &rep, NULL, 0);
    }
    return rc;
}

static int userfs_unlink(prov_node_t *dir, const char *name, size_t len,
                         const cred_t *c)
{
    (void)c;
    return userfs_unlink_common(dir, name, len, UFS_OP_UNLINK);
}

static int userfs_rmdir(prov_node_t *dir, const char *name, size_t len,
                        const cred_t *c)
{
    (void)c;
    return userfs_unlink_common(dir, name, len, UFS_OP_RMDIR);
}

static int userfs_rename(prov_node_t *old_dir_pn, const char *old_name,
                         size_t old_len, prov_node_t *new_dir_pn,
                         const char *new_name, size_t new_len,
                         const cred_t *c)
{
    struct prov_node *old_dir = old_dir_pn;
    struct prov_node *new_dir = new_dir_pn;
    char on[VFS_NAME_MAX + 1];
    char nn[VFS_NAME_MAX + 1];
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    (void)c;
    if (!old_dir || !new_dir || old_len == 0 || new_len == 0 ||
        old_len > VFS_NAME_MAX || new_len > VFS_NAME_MAX)
        return VFS_ERR_INVALID;
    memcpy(on, old_name, old_len);
    on[old_len] = '\0';
    memcpy(nn, new_name, new_len);
    nn[new_len] = '\0';

    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_RENAME;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(old_dir->path) + 1;
    req.path2_off = req.path_len;
    req.path2_len = (uint32_t)strlen(new_dir->path) + 1;
    req.data_off = req.path2_off + req.path2_len;
    req.data_len = (uint32_t)(strlen(on) + 1 + strlen(nn) + 1);
    {
        char payload[2 * UFS_PATH_MAX + 2 * (VFS_NAME_MAX + 1)];

        if (req.data_off + req.data_len > sizeof(payload))
            return VFS_ERR_NAME;
        memcpy(payload, old_dir->path, req.path_len);
        memcpy(payload + req.path2_off, new_dir->path, req.path2_len);
        memcpy(payload + req.data_off, on, strlen(on) + 1);
        memcpy(payload + req.data_off + strlen(on) + 1, nn, strlen(nn) + 1);
        rc = ufs_rpc(old_dir->st, &req, payload, req.data_off + req.data_len,
                     &rep, NULL, 0);
    }
    return rc;
}

static int userfs_link(prov_node_t *dir_pn, const char *name, size_t len,
                       prov_node_t *target_pn, const cred_t *c)
{
    struct prov_node *dir = dir_pn;
    struct prov_node *target = target_pn;
    char comp[VFS_NAME_MAX + 1];
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    (void)c;
    if (!dir || !target || len == 0 || len > VFS_NAME_MAX)
        return VFS_ERR_INVALID;
    memcpy(comp, name, len);
    comp[len] = '\0';

    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_LINK;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(dir->path) + 1;
    req.path2_off = req.path_len;
    req.path2_len = (uint32_t)strlen(target->path) + 1;
    req.data_off = req.path2_off + req.path2_len;
    req.data_len = (uint32_t)strlen(comp) + 1;
    {
        char payload[2 * UFS_PATH_MAX + VFS_NAME_MAX + 1];

        if (req.data_off + req.data_len > sizeof(payload))
            return VFS_ERR_NAME;
        memcpy(payload, dir->path, req.path_len);
        memcpy(payload + req.path2_off, target->path, req.path2_len);
        memcpy(payload + req.data_off, comp, req.data_len);
        rc = ufs_rpc(dir->st, &req, payload, req.data_off + req.data_len,
                     &rep, NULL, 0);
    }
    return rc;
}

static int userfs_open(prov_node_t *pn, unsigned flags, const cred_t *c,
                       prov_file_t **out)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;
    struct prov_file *f;
    int rc;

    (void)c;
    if (!n || !out)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_OPEN;
    req.flags = flags & (UFS_O_RDONLY | UFS_O_WRONLY | UFS_O_CREAT |
                         UFS_O_TRUNC | UFS_O_APPEND);
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    rc = ufs_rpc(n->st, &req, n->path, req.path_len, &rep, NULL, 0);
    if (rc != VFS_OK)
        return rc;

    f = kmalloc(sizeof(*f));
    if (!f)
        return VFS_ERR_NO_MEMORY;
    f->st = n->st;
    f->id = rep.file_id;
    f->type = rep.type;
    *out = f;
    return VFS_OK;
}

static int userfs_release(prov_file_t *pf)
{
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;

    if (!f)
        return VFS_OK;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_RELEASE;
    req.file_id = f->id;
    (void)ufs_rpc(f->st, &req, NULL, 0, &rep, NULL, 0);
    kfree(f);
    return VFS_OK;
}

static intptr_t userfs_read(prov_file_t *pf, void *buf, size_t n, int64_t off)
{
    if (pf && state_is_dead(((struct prov_file *)pf)->st))
        return VFS_ERR_IO;
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!f || (!buf && n))
        return VFS_ERR_INVALID;
    if (n > UFS_REP_DATA_MAX)
        n = UFS_REP_DATA_MAX;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_READ;
    req.file_id = f->id;
    req.data_len = (uint32_t)n;
    req.offset_lo = (uint32_t)off;
    req.offset_hi = (uint32_t)((uint64_t)off >> 32);
    rc = ufs_rpc(f->st, &req, NULL, 0, &rep, buf, (uint32_t)n);
    if (rc != VFS_OK)
        return rc;
    return (intptr_t)rep.data_len;
}

static intptr_t userfs_write(prov_file_t *pf, const void *buf, size_t n,
                             int64_t off)
{
    if (pf && state_is_dead(((struct prov_file *)pf)->st))
        return VFS_ERR_IO;
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!f || (!buf && n))
        return VFS_ERR_INVALID;
    if (n > UFS_REQ_DATA_MAX)
        n = UFS_REQ_DATA_MAX;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_WRITE;
    req.file_id = f->id;
    req.data_len = (uint32_t)n;
    req.offset_lo = (uint32_t)off;
    req.offset_hi = (uint32_t)((uint64_t)off >> 32);
    rc = ufs_rpc(f->st, &req, buf, (uint32_t)n, &rep, NULL, 0);
    if (rc != VFS_OK)
        return rc;
    return (intptr_t)rep.data_len;
}

static int userfs_readdir(prov_file_t *pf, dirent_t *out, uint64_t *cookie)
{
    if (pf && state_is_dead(((struct prov_file *)pf)->st))
        return VFS_ERR_IO;
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!f || !out || !cookie)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_READDIR;
    req.file_id = f->id;
    req.offset_lo = (uint32_t)*cookie;
    rc = ufs_rpc(f->st, &req, NULL, 0, &rep, out->name,
                 (uint32_t)sizeof(out->name) - 1);
    if (rc != VFS_OK)
        return rc;
    out->name[sizeof(out->name) - 1] = '\0';
    out->ino = rep.ino;
    out->type = (uint8_t)rep.type;
    *cookie = (uint64_t)rep.size;
    return VFS_OK;
}

static int userfs_stat(prov_node_t *pn, vfs_stat_t *st)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!n || !st)
        return VFS_ERR_INVALID;
    memset(st, 0, sizeof(*st));
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_STAT;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    rc = ufs_rpc(n->st, &req, n->path, req.path_len, &rep, NULL, 0);
    if (rc != VFS_OK)
        return rc;
    st->ino = rep.ino;
    st->type = (rep.type == UFS_TYPE_DIR) ? VFS_DIR : VFS_FILE;
    st->size = rep.size;
    st->mode = rep.mode;
    st->nlink = rep.nlink;
    st->uid = rep.uid;
    st->gid = rep.gid;
    return VFS_OK;
}

static int userfs_setattr(prov_node_t *pn, const attr_change_t *ch,
                          const cred_t *c)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;

    (void)c;
    if (!n || !ch)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_SETATTR;
    req.flags = ch->mask;
    req.mode = ch->mode;
    req.uid = ch->uid;
    req.gid = ch->gid;
    req.offset_lo = ch->size;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    return ufs_rpc(n->st, &req, n->path, req.path_len, &rep, NULL, 0);
}

static int userfs_acl_get(prov_node_t *pn, acl_t **out)
{
    struct prov_node *n = pn;
    acl_entry_t entries[UFS_ACL_MAX];
    ufs_req_t req;
    ufs_rep_t rep;
    acl_t *acl;
    int rc;

    if (!n || !out)
        return VFS_ERR_INVALID;
    *out = NULL;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_ACL_GET;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    rc = ufs_rpc(n->st, &req, n->path, req.path_len, &rep, entries,
                 sizeof(entries));
    if (rc != VFS_OK)
        return rc;
    if (rep.n_acl > UFS_ACL_MAX)
        return VFS_ERR_INVALID;

    acl = acl_alloc();
    if (!acl)
        return VFS_ERR_NO_MEMORY;
    for (uint32_t i = 0; i < rep.n_acl; i++)
        acl->e[i] = entries[i];
    acl->n = (uint8_t)rep.n_acl;
    *out = acl;
    return VFS_OK;
}

static int userfs_acl_set(prov_node_t *pn, const acl_t *acl, const cred_t *c)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;

    (void)c;
    if (!n || !acl)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_ACL_SET;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    req.data_off = req.path_len;
    req.data_len = acl->n * (uint32_t)sizeof(acl_entry_t);
    {
        uint8_t payload[UFS_PATH_MAX + ACL_MAX_ENTRIES * sizeof(acl_entry_t)];

        if (req.data_off + req.data_len > sizeof(payload))
            return VFS_ERR_NAME;
        memcpy(payload, n->path, req.path_len);
        memcpy(payload + req.data_off, acl->e, req.data_len);
        return ufs_rpc(n->st, &req, payload, req.data_off + req.data_len,
                       &rep, NULL, 0);
    }
}

static int userfs_acl_delete(prov_node_t *pn, const cred_t *c)
{
    struct prov_node *n = pn;
    ufs_req_t req;
    ufs_rep_t rep;

    (void)c;
    if (!n)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_ACL_DELETE;
    req.path_off = 0;
    req.path_len = (uint32_t)strlen(n->path) + 1;
    return ufs_rpc(n->st, &req, n->path, req.path_len, &rep, NULL, 0);
}

static int userfs_ctl(prov_file_t *pf, unsigned cmd, void *arg, size_t len)
{
    if (pf && state_is_dead(((struct prov_file *)pf)->st))
        return VFS_ERR_IO;
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;
    int rc;

    if (!f)
        return VFS_ERR_INVALID;
    if (len > UFS_REQ_DATA_MAX)
        return VFS_ERR_INVALID;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_CTL;
    req.file_id = f->id;
    req.cmd = cmd;
    req.data_len = (uint32_t)len;
    rc = ufs_rpc(f->st, &req, arg, (uint32_t)len, &rep, arg, (uint32_t)len);
    return rc;
}

static short userfs_poll(prov_file_t *pf, short events, poll_table_t *pt)
{
    struct prov_file *f = pf;
    ufs_req_t req;
    ufs_rep_t rep;

    (void)pt;
    if (!f)
        return 0;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    req.op = UFS_OP_POLL;
    req.file_id = f->id;
    req.flags = (uint32_t)(uint16_t)events;
    if (ufs_rpc(f->st, &req, NULL, 0, &rep, NULL, 0) != VFS_OK)
        return 0;
    return (short)rep.flags;
}

static const vfs_provider_ops_t userfs_provider_ops = {
    .security = userfs_security,
    .lookup = userfs_lookup,
    .create = userfs_create,
    .mkdir = userfs_mkdir,
    .unlink = userfs_unlink,
    .rmdir = userfs_rmdir,
    .rename = userfs_rename,
    .link = userfs_link,
    .open = userfs_open,
    .release = userfs_release,
    .read = userfs_read,
    .write = userfs_write,
    .readdir = userfs_readdir,
    .stat = userfs_stat,
    .setattr = userfs_setattr,
    .acl_get = userfs_acl_get,
    .acl_set = userfs_acl_set,
    .acl_delete = userfs_acl_delete,
    .ctl = userfs_ctl,
    .poll = userfs_poll,
};

/* ------------------------------------------------------------------ */
/* Mount lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void userfs_state_free(userfs_state_t *st)
{
    if (!st)
        return;
    while (st->nodes)
    {
        struct prov_node *next = st->nodes->next;

        kfree(st->nodes);
        st->nodes = next;
    }
    if (st->ep)
        object_dereference(st->ep);
    st->ep = NULL;
    kfree(st);
}

static void userfs_destroy_super(mount_t *m)
{
    userfs_state_t *st;

    if (!m)
        return;
    st = m->provider_data;
    if (!st)
        return;
    m->provider_data = NULL;
    /*
     * A mount callback that failed before completing leaves @st to
     * userfs_mount(), which is still unwinding its own call.
     */
    if (!st->mounted_ok)
        return;
    userfs_state_free(st);
}

static const vfs_super_ops_t userfs_super_ops = {
    .destroy_inode = NULL,
    .destroy_super = userfs_destroy_super,
};

static int userfs_vfs_mount(mount_t *m, void *dev)
{
    userfs_state_t *st = dev;
    struct prov_node *root;

    if (!m || !st || !st->ep)
        return VFS_ERR_INVALID;

    st->mount = m;
    m->pops = &userfs_provider_ops;
    m->provider_data = st;
    m->ops = &userfs_super_ops;
    m->data = st;

    root = node_get(st, "/", UFS_TYPE_DIR, 0);
    if (!root)
        return VFS_ERR_NO_MEMORY;
    m->root = vfs_provider_inode(m, root);
    if (!m->root)
        return VFS_ERR_NO_MEMORY;
    st->mounted_ok = 1;
    return VFS_OK;
}

static const vfs_fs_type_t userfs_fs_type = {
    .name = "userfs",
    .mount = userfs_vfs_mount,
};

int userfs_mount(const char *target, uint32_t flags, const void *data)
{
    mount_userfs_data_t md;
    userfs_state_t *st;
    object_header_t *ep = NULL;
    mount_sec_t sec;
    char source[64];
    int rc;

    if (!target || !data)
        return -EINVAL;
    if (copy_from_user(&md, data, sizeof(md)) < 0)
        return -EFAULT;
    if (md.ep_handle < 0)
        return -EBADF;

    /*
     * The mount only calls the server endpoint, so the capability it
     * needs is the IPC call right (init's fs handle carries exactly
     * ACCESS_IPC_CALL | ACCESS_TRANSFER).
     */
    rc = fd_get_object_err(md.ep_handle, OBJECT_ACCESS_IPC_CALL, &ep);
    if (rc < 0)
        return rc;
    if (ep->type != endpoint_object_type())
    {
        object_dereference(ep);
        return -ENODEV;
    }

    st = kmalloc(sizeof(*st));
    if (!st)
    {
        object_dereference(ep);
        return -ENOMEM;
    }
    memset(st, 0, sizeof(*st));
    st->ep = ep;
    st->volume_id = md.volume_id;
    st->lock = (spinlock_t)SPINLOCK_INIT;

    sec.uid = md.uid;
    sec.gid = md.gid;
    sec.file_mode = (uint16_t)(0777u & ~(uint32_t)md.fmask);
    sec.dir_mode = (uint16_t)(0777u & ~(uint32_t)md.dmask);
    sec.flags = flags & MS_VALID_FLAGS;

    source[0] = '\0';
    {
        const char *prefix = "userfs:";
        size_t pos = 0;

        while (*prefix && pos + 1 < sizeof(source))
            source[pos++] = *prefix++;
        /* volume id in decimal */
        {
            char digits[12];
            int n = 0;
            uint32_t v = md.volume_id;

            do {
                digits[n++] = (char)('0' + v % 10u);
                v /= 10u;
            } while (v && n < (int)sizeof(digits));
            while (n > 0 && pos + 1 < sizeof(source))
                source[pos++] = digits[--n];
        }
        source[pos] = '\0';
    }

    rc = vfs_mount_full(target, &userfs_fs_type, st, &sec, source);
    if (rc != VFS_OK)
    {
        /* The mount callback may have failed after installing @st. */
        userfs_state_free(st);
        return errno_from_vfs(rc);
    }
    return 0;
}
