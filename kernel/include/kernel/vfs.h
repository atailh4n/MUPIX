// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H

#include <stddef.h>
#include <stdint.h>

#include <mount.h>
#include <security.h>
#include <arch/spinlock.h>

/**
 * Virtual filesystem switch (core).
 *
 * Namespace model
 * ---------------
 * One global mount tree.  Every mounted filesystem instance is a mount_t:
 * it has a unique id (st_dev), a parent mount, the canonical path it is
 * attached at and the root inode of the filesystem it exposes.  Path
 * resolution starts at the root mount and switches to a child mount's
 * root whenever the accumulated path equals the child's mount path.  A
 * mounted tree can be up to VFS_MOUNT_MAX_DEPTH mounts deep; a deeper
 * mount is refused with VFS_ERR_TOO_DEEP (-ELOOP at the boundary).
 *
 * Inodes
 * ------
 * vfs_inode_t is the generic node the namespace operates on.  It carries
 * the type, the inode number, the security descriptor and a reference
 * count.  Two backends fill it:
 *
 *  - the inode-ops backend (vfs_inode_ops_t): a filesystem implements the
 *    operations directly on the inode and stores private state in
 *    inode->data.  The mupixfs and RAM filesystems use it.
 *  - the provider backend (vfs_provider_ops_t, mounted in mount->pops):
 *    the filesystem owns opaque prov_node_t/prov_file_t objects and the
 *    VFS only wraps them.  inode->pnode names the provider node;
 *    mount->provider_data is the provider's private state.
 *
 * The VFS owns namespace policy for both: path normalization, mount
 * traversal, reference counting and every security_check() call.  A
 * provider is never trusted to decide access itself: the VFS asks
 * provider->security() for a consistent snapshot, runs the shared check,
 * releases the snapshot ACL and only then calls the provider operation.
 *
 * Ownership rule
 * --------------
 *   - vfs.c allocates exactly two things with kmalloc: a mount at mount
 *     time and a vfs_file at open time.  It never allocates inode
 *     storage.
 *   - Filesystems allocate inode structs with kmalloc.  When an inode's
 *     reference count reaches zero the VFS calls
 *     mount->ops->destroy_inode(inode) so the filesystem can release
 *     inode->data, and then frees the inode struct itself.  A filesystem
 *     must therefore NOT free the inode struct in destroy_inode.
 *   - The VFS allocates the mount.  At unmount it calls
 *     mount->ops->destroy_super(mount) so the filesystem can release
 *     mount->data, and then frees the mount.
 *
 * Reference counting: lookup returns a REFERENCED inode (the filesystem
 * either increments the count or hands over the reference of a freshly
 * created inode).  A mount's root inode holds one reference for the
 * whole life of the mount.  Callers release references with
 * vfs_inode_dereference().  The count is updated atomically because
 * forked processes can reference the same inode from different CPUs.
 *
 * Locking (SMP): three locks protect mutable state, and the order below
 * is global -- a context may take a later lock while holding an earlier
 * one, never the reverse:
 *
 *     vfs_file -> vfs_inode -> mount -> block device (FAT32/ATA state)
 *
 *  - vfs_file.lock guards pos/flags; a whole read/write/readdir holds it.
 *  - vfs_inode.lock guards size and the inode-ops filesystem's private
 *    mutable data.
 *  - mount.lock guards open_files and the mount's own counters.
 *
 * A provider owns its own locks.  The VFS NEVER holds vfs_inode.lock or
 * mount.lock while calling into a provider: the snapshot returned by
 * provider->security() is taken and released by the provider itself, so a
 * concurrent setattr can swap the descriptor without the VFS ever
 * observing or freeing a half-updated one.
 */

/* Limits. */
#define VFS_NAME_MAX 255        /* longest single path component, in bytes */
/* VFS_PATH_MAX (256) is the ABI constant owned by <mount.h>, included above:
 * every kernel path buffer uses the same width as the syscall ABI. */
#define VFS_MAX_DEPTH 32        /* maximum number of components after normalization */
#define VFS_MOUNT_MAX_DEPTH 16  /* maximum mount nesting below the root mount */

/* Status codes (all errors are negative). */
#define VFS_OK             0   /* success */
#define VFS_ERR_INVALID  (-1)   /* bad argument / inode lacks the operation */
#define VFS_ERR_NOT_FOUND (-2) /* no such name, or end of a directory */
#define VFS_ERR_NOT_DIR  (-3)   /* a non-directory was used as a directory */
#define VFS_ERR_IS_DIR   (-4)   /* a directory was used as a regular file */
#define VFS_ERR_NO_MOUNT (-5)   /* no filesystem mounted on the path */
#define VFS_ERR_EXISTS   (-6)   /* a filesystem is already mounted there */
#define VFS_ERR_BUSY     (-7)   /* unmount refused: files or inodes are open */
#define VFS_ERR_NO_MEMORY (-8)  /* allocation failed */
#define VFS_ERR_IO       (-9)   /* backing store failed / corrupt data */
#define VFS_ERR_NAME    (-10)   /* component or path exceeds the limits */
#define VFS_ERR_TOO_DEEP (-11)  /* more than VFS_MAX_DEPTH components or VFS_MOUNT_MAX_DEPTH mounts */
#define VFS_ERR_READ_ONLY (-12) /* write attempted on a read-only filesystem */
#define VFS_ERR_NOT_EMPTY (-13) /* directory has entries */
#define VFS_ERR_NO_SPACE (-14)  /* the filesystem is out of space */
#define VFS_ERR_ACCESS  (-15)   /* permission denied (DAC), distinct from READ_ONLY */
#define VFS_ERR_EXDEV   (-16)   /* rename/link across different mounts */
#define VFS_ERR_PERM    (-17)   /* operation denied by ownership (sticky bit) */

/*
 * Permission mask bits for vfs_permission(), in the Unix rwx order so a
 * mode's owner/group/other triple can be compared directly:
 *   VFS_MAY_READ  4
 *   VFS_MAY_WRITE 2
 *   VFS_MAY_EXEC  1
 */
#define VFS_MAY_READ  4u
#define VFS_MAY_WRITE 2u
#define VFS_MAY_EXEC  1u

/*
 * Open flags.  Bits 0-1 select the access mode: exactly one of the three
 * forms is used per open.  The remaining bits modify the open:
 *
 *   VFS_O_CREAT   create the file when the path does not exist (a no-op
 *                 when it does).  Directories are never created by open;
 *                 vfs_mkdir() does that.
 *   VFS_O_TRUNC   truncate an existing file to zero length before returning.
 *                 The open must be writable and the inode must provide the
 *                 truncate operation, otherwise VFS_ERR_INVALID /
 *                 VFS_ERR_READ_ONLY is returned.  A directory is rejected
 *                 with VFS_ERR_IS_DIR.
 *   VFS_O_APPEND  every vfs_write() starts at the current inode size, so
 *                 writes always append regardless of file->pos.
 *
 * VFS_O_RDWR is the bitwise union of the two access bits, so testing a
 * single bit ("can read", "can write") stays exact for every combination.
 */
#define VFS_O_RDONLY 0x1u
#define VFS_O_WRONLY 0x2u
#define VFS_O_RDWR   (VFS_O_RDONLY | VFS_O_WRONLY)
#define VFS_O_CREAT  0x4u
#define VFS_O_TRUNC  0x8u
#define VFS_O_APPEND 0x10u
#define VFS_O_ACCESS_MASK (VFS_O_RDONLY | VFS_O_WRONLY)
#define VFS_O_FLAGS_MASK \
    (VFS_O_ACCESS_MASK | VFS_O_CREAT | VFS_O_TRUNC | VFS_O_APPEND)

/*
 * Node types.  Only VFS_DIR is a directory; the character/block types are
 * non-directory device nodes served by a device provider (/dev).
 */
typedef enum {
    VFS_FILE,
    VFS_DIR,
    VFS_CHR,
    VFS_BLK
} vfs_node_type_t;

struct mount;
struct vfs_inode;

/** Generic stat result, filled by an inode's stat operation. */
typedef struct vfs_stat {
    uint32_t ino;
    uint32_t dev;       /* mount id: unique per mounted filesystem (st_dev) */
    vfs_node_type_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
    uid_t uid;          /* owner */
    gid_t gid;          /* owning group */
    uint32_t rdev;      /* device id for VFS_CHR/VFS_BLK, 0 otherwise */
} vfs_stat_t;

/* ------------------------------------------------------------------ */
/* Provider framework                                                  */
/* ------------------------------------------------------------------ */

/*
 * A provider node/file is opaque to the VFS: the filesystem defines the
 * concrete struct in its own translation unit.  The VFS only passes the
 * pointers back to the provider that created them.
 */
typedef struct prov_node prov_node_t;
typedef struct prov_file prov_file_t;

/*
 * poll() wait registration.  The VFS passes it through to the provider;
 * the poll implementation (task 4) owns its contents.
 */
typedef struct poll_table poll_table_t;

/* One directory entry returned by provider->readdir(). */
typedef struct dirent {
    uint32_t ino;
    uint8_t type;               /* VFS_FILE / VFS_DIR */
    char name[VFS_NAME_MAX + 1];
} dirent_t;

/* attr_change_t: a setattr request.  Only the fields named by @mask. */
#define VFS_ATTR_MODE 0x1u
#define VFS_ATTR_UID  0x2u
#define VFS_ATTR_GID  0x4u
#define VFS_ATTR_SIZE 0x8u
typedef struct attr_change {
    uint32_t mask;
    uint16_t mode;
    uid_t uid;
    gid_t gid;
    uint32_t size;
} attr_change_t;

/**
 * Provider operations.
 *
 * The VFS owns the namespace and the access checks; a provider implements
 * the filesystem below a node.  All operations return VFS_OK / a negative
 * VFS_ERR_* (read/write return a byte count or a negative status).
 *
 * security:  MANDATORY for every provider mount.  Fill @out completely with
 *            a consistent snapshot of the node's descriptor: copy owner,
 *            group and mode under the provider's own lock and set @out->acl
 *            to a NEW reference (acl_get).  The VFS runs security_check()
 *            on it and releases the ACL; the provider never leaks a pointer
 *            to its internal state.
 * lookup:    resolve @name (@len bytes, not NUL-terminated) in directory
 *            @dir; *out receives a provider node owned by the provider
 *            (nodes live until the mount is torn down).
 * create/mkdir: create a name in @dir; @c is the caller's credential.
 * unlink/rmdir: remove @name from @dir.
 * rename:    move @old_name in @old_dir to @new_name in @new_dir (same
 *            mount only; the VFS rejects a cross-mount request before
 *            calling the provider).
 * link:      add @name in @dir pointing at @target.
 * open:      create a provider file for @n; @flags are the VFS_O_* bits.
 * release:   free a provider file (NULL safe).
 * read/write: transfer at most @n bytes at @off; return the byte count.
 * readdir:   return the next entry after @cookie and advance it; the VFS
 *            stores the cookie in vfs_file.pos.
 * stat:      fill the generic stat result (st_dev is filled by the VFS).
 * setattr:   apply @ch; the VFS has already checked R_SETATTR / chown rules.
 * acl_get:   return a NEW ACL reference, or the mode-derived ACL.
 * acl_set/acl_delete: the VFS has already validated and checked R_SETATTR.
 * ctl/poll:  device-style operations (poll arrives with task 4).
 */
typedef struct vfs_provider_ops {
    int (*security)(prov_node_t *n, object_security_t *out);
    int (*lookup)(prov_node_t *dir, const char *name, size_t len,
                  prov_node_t **out);
    int (*create)(prov_node_t *dir, const char *name, size_t len,
                  unsigned mode, const cred_t *c, prov_node_t **out);
    int (*mkdir)(prov_node_t *dir, const char *name, size_t len,
                 unsigned mode, const cred_t *c, prov_node_t **out);
    int (*unlink)(prov_node_t *dir, const char *name, size_t len,
                  const cred_t *c);
    int (*rmdir)(prov_node_t *dir, const char *name, size_t len,
                 const cred_t *c);
    int (*rename)(prov_node_t *old_dir, const char *old_name, size_t old_len,
                  prov_node_t *new_dir, const char *new_name, size_t new_len,
                  const cred_t *c);
    int (*link)(prov_node_t *dir, const char *name, size_t len,
                prov_node_t *target, const cred_t *c);
    int (*open)(prov_node_t *n, unsigned flags, const cred_t *c,
                prov_file_t **out);
    int (*release)(prov_file_t *f);
    intptr_t (*read)(prov_file_t *f, void *buf, size_t n, int64_t off);
    intptr_t (*write)(prov_file_t *f, const void *buf, size_t n, int64_t off);
    int (*readdir)(prov_file_t *f, dirent_t *out, uint64_t *cookie);
    int (*stat)(prov_node_t *n, vfs_stat_t *st);
    int (*setattr)(prov_node_t *n, const attr_change_t *ch, const cred_t *c);
    int (*acl_get)(prov_node_t *n, acl_t **out);
    int (*acl_set)(prov_node_t *n, const acl_t *acl, const cred_t *c);
    int (*acl_delete)(prov_node_t *n, const cred_t *c);
    int (*ctl)(prov_file_t *f, unsigned cmd, void *arg, size_t len);
    short (*poll)(prov_file_t *f, short events, poll_table_t *pt);
} vfs_provider_ops_t;

/**
 * Inode operations (the inode-ops backend).
 *
 * lookup:  resolve @name inside directory @dir; returns a REFERENCED inode.
 * readdir: entry @index of @dir (0-based, "." and ".." excluded); copies the
 *          name into @name (at most @cap bytes including the NUL) and the
 *          inode number into @ino.  VFS_ERR_NOT_FOUND past the last entry.
 * read:    read at most @len bytes at @pos; @done receives the byte count.
 * write:   write at most @len bytes at @pos; @done receives the byte count.
 * stat:    fill @out; may be NULL if the generic fields are enough.
 * truncate: drop the inode's contents (size becomes 0).  NULL on a
 *          read-only filesystem; vfs_truncate() then returns
 *          VFS_ERR_READ_ONLY.
 *
 * Namespace mutation (all called on the PARENT directory inode):
 * create:  create regular file @name; @out receives a REFERENCED inode.
 * unlink:  remove @name (files only).
 * mkdir:   create directory @name; @out receives a REFERENCED inode.
 * rename:  move @old_name in @old_dir to @new_name in @new_dir.
 * link:    add @name in @dir pointing at @target.
 *
 * A NULL create/unlink/mkdir/rename/link means the filesystem is read-only
 * for that operation and the VFS returns VFS_ERR_READ_ONLY before the
 * adapter is involved.
 */
typedef struct vfs_inode_ops {
    int (*lookup)(struct vfs_inode *dir, const char *name,
                  struct vfs_inode **out);
    int (*readdir)(struct vfs_inode *dir, uint32_t index, char *name,
                   size_t cap, uint32_t *ino);
    int (*read)(struct vfs_inode *inode, void *buf, size_t len, uint32_t pos,
                size_t *done);
    int (*write)(struct vfs_inode *inode, const void *buf, size_t len,
                 uint32_t pos, size_t *done);
    int (*stat)(struct vfs_inode *inode, vfs_stat_t *out);
    int (*create)(struct vfs_inode *dir, const char *name, uint32_t mode,
                  struct vfs_inode **out);
    int (*unlink)(struct vfs_inode *dir, const char *name);
    int (*mkdir)(struct vfs_inode *dir, const char *name, uint32_t mode,
                 struct vfs_inode **out);
    int (*rename)(struct vfs_inode *old_dir, const char *old_name,
                  struct vfs_inode *new_dir, const char *new_name);
    int (*link)(struct vfs_inode *dir, const char *name,
                struct vfs_inode *target);
    int (*truncate)(struct vfs_inode *inode);
} vfs_inode_ops_t;

/**
 * Mount operations.
 *
 * destroy_inode: release inode->data (filesystem-private).  The VFS frees
 *                the inode struct afterwards.
 * destroy_super: release mount->data.  The VFS frees the mount afterwards.
 */
typedef struct vfs_super_ops {
    void (*destroy_inode)(struct vfs_inode *inode);
    void (*destroy_super)(struct mount *m);
} vfs_super_ops_t;

/**
 * Generic inode.
 *
 * @security is the descriptor of the inode-ops backend.  A provider-backed
 * inode leaves it empty (the provider owns the descriptor) and uses
 * @pnode instead.  @data is owned by the filesystem.
 */
typedef struct vfs_inode {
    uint32_t ino;
    vfs_node_type_t type;
    uint32_t size;
    /*
     * Owner uid/gid, permission bits and the optional ACL (Auth-A A4).
     * The filesystem fills it when it builds the inode; the ACL reference
     * is released by vfs_inode_dereference() at the last put.
     */
    object_security_t security;
    uint32_t nlink;
    uint32_t refcount;  /* atomic: forked processes share the inode */
    struct mount *sb;
    const vfs_inode_ops_t *ops;
    prov_node_t *pnode; /* provider backend: the filesystem's node */
    void *data;
    /*
     * Protects this inode's mutable state: the generic @size and whatever
     * mutable fields the filesystem keeps behind @data.  Never held
     * across a provider call.
     */
    spinlock_t lock;
} vfs_inode_t;

/** One mounted filesystem instance, and one node of the global mount tree. */
typedef struct mount {
    uint32_t id;            /* unique, monotonic; the st_dev of its inodes */
    uint32_t refcnt;        /* atomic: tree/parent/process/bind references */
    uint32_t depth;         /* number of mounts above this one */
    struct mount *parent;   /* mount containing the mount point, NULL for "/" */
    struct mount *children; /* mounts attached directly below this one */
    struct mount *sibling;  /* next child of @parent */
    struct mount *next;     /* global mount table */
    struct mount *backing;  /* bind mount: the source mount (referenced) */
    vfs_inode_t *root;      /* referenced root inode of the mounted tree */
    const vfs_provider_ops_t *pops; /* provider backend, NULL for inode ops */
    void *provider_data;    /* provider private state */
    const struct vfs_fs_type *type;
    void *dev;
    const vfs_super_ops_t *ops;
    void *data;
    /*
     * Per-mount security: MS_* flags and the defaults a metadata-less
     * filesystem synthesizes object security from (Auth-A §3.2).
     */
    mount_sec_t mount_sec;
    char path[VFS_PATH_MAX]; /* mount point path relative to the tree root */
    char fstype[16];
    char source[64];
    uint32_t open_files;
    uint32_t live_inodes; /* atomic: number of live inodes belonging to mount */
    uint8_t detached;    /* unlinked from its tree root (MNT_DETACH) */
    uint8_t is_bind;     /* shares the backing mount's provider */
    uint8_t dying;       /* final release claimed under mount_lock */
    /*
     * Filesystem-wide mutable state: @open_files here, and for FAT32 all
     * allocation/FAT/FSInfo/dirty-bit updates (every on-disk mutation).
     * Never taken from IRQ context, so plain spin_lock() is safe and
     * keeps hardware interrupts enabled during slow block I/O.
     */
    spinlock_t lock;
} mount_t;

/** One open file (or directory) handle. */
typedef struct vfs_file {
    vfs_inode_t *inode;
    prov_file_t *pfile;  /* provider backend: the filesystem's file */
    uint32_t pos;
    uint32_t flags;
    /*
     * Protects @pos and @flags.  A vfs_read/vfs_write holds it across the
     * whole operation (offset read, filesystem op, offset update) so two
     * processes sharing the file through fork keep one consistent offset.
     */
    spinlock_t lock;
} vfs_file_t;

/** A filesystem type, registered once and mounted any number of times. */
typedef struct vfs_fs_type {
    const char *name;
    int (*mount)(mount_t *m, void *dev);
} vfs_fs_type_t;

/**
 * vfs_init - Reset the mount table.
 *
 * Must be called once before the first mount (or after every filesystem
 * has been unmounted in tests).  Returns VFS_OK.
 */
int vfs_init(void);

/**
 * vfs_mount - Mount @type at @path
 *
 * The path is normalized.  A duplicate mount path is rejected.  "/" must
 * be the first mount.  For any other path the parent directory must exist
 * in an already-mounted filesystem; the final component may be absent
 * (mount points are created by the kernel or by init later).
 *
 * Returns VFS_OK, VFS_ERR_EXISTS, VFS_ERR_NO_MOUNT, VFS_ERR_NOT_FOUND,
 * VFS_ERR_NOT_DIR, VFS_ERR_TOO_DEEP, VFS_ERR_NO_MEMORY or a status from
 * type->mount.
 */
int vfs_mount(const char *path, const vfs_fs_type_t *type, void *dev);

/**
 * vfs_mount_ex - Like vfs_mount() with explicit per-mount security
 *
 * @sec is copied into the mount; NULL keeps MOUNT_SEC_INITIALIZER
 * (uid=0 gid=0, files 0644, directories 0755, no flags).
 */
int vfs_mount_ex(const char *path, const vfs_fs_type_t *type, void *dev,
                 const mount_sec_t *sec);

/**
 * vfs_mount_full - vfs_mount_ex() plus the source string of the mount
 *
 * @source is copied into the mount record (truncated to 63 bytes); NULL
 * uses the filesystem type name.
 */
int vfs_mount_full(const char *path, const vfs_fs_type_t *type, void *dev,
                   const mount_sec_t *sec, const char *source);

/**
 * vfs_umount - Unmount @path
 *
 * Refused with VFS_ERR_BUSY while any file is open, the root inode is
 * referenced elsewhere, or a child mount is attached.  Otherwise the
 * mount is detached from the tree, the root reference is released, the
 * filesystem is told to destroy the mount and the VFS frees it.
 */
int vfs_umount(const char *path);

/**
 * vfs_umount2 - Unmount @path with flags (task 02 V4)
 *
 * flags == 0 behaves like vfs_umount().  MNT_DETACH unlinks the mount from
 * the namespace immediately; it stays alive (and usable through already
 * open files and process roots) until the last reference is released.
 * MNT_FORCE is accepted and has the same effect as MNT_DETACH in this VFS.
 * Any other flag is VFS_ERR_INVALID.
 */
int vfs_umount2(const char *path, uint32_t flags);

/**
 * vfs_mount_bind - Bind the tree at @source onto @target (task 02 V3)
 *
 * The new mount inherits the flags and security defaults of the mount
 * holding @source; @flags may only add MS_RDONLY, MS_NOEXEC or MS_NOSUID
 * (MS_BIND itself is ignored).  Removing an inherited restriction is
 * refused with VFS_ERR_INVALID, exactly like an unknown flag.
 */
int vfs_mount_bind(const char *target, const char *source, uint32_t flags);

/**
 * vfs_root_switch - Re-root the caller (and the global namespace) at @path
 *
 * @path must name a mount point.  The global root becomes that mount, the
 * caller's process root is set to it (cwd kept when it still resolves,
 * else "/"), and the old root is detached (MNT_DETACH semantics): other
 * processes keep their root/cwd references to it and its mounts stay
 * alive until the last reference is gone.  A kernel /dev mount is moved
 * into the new root, which must then already contain /dev (-ENOENT else,
 * and the root does not change).  Requires CAP_MOUNT at the syscall layer.
 */
int vfs_root_switch(const char *path);

/**
 * vfs_prepare_mount_point - Make @path usable as a mount point at boot
 *
 * Tries to create the directory (mode @mode).  A read-only root filesystem
 * cannot create it; mount points may be absent, so that is not an error.
 * Returns VFS_OK unless the parent itself is unusable.
 */
int vfs_prepare_mount_point(const char *path, uint32_t mode);

/**
 * vfs_root_get - The namespace root of the current process (referenced)
 *
 * Falls back to the global mount root for kernel tasks without a process
 * root.  Returns NULL when nothing is mounted.  Release with
 * vfs_root_put().
 */
mount_t *vfs_root_get(void);

/** Drop a reference returned by vfs_root_get(). */
void vfs_root_put(mount_t *m);

/**
 * vfs_lookup_at - Resolve @path relative to namespace root @root
 *
 * Same rules as vfs_lookup(); @root is a referenced-by-caller mount (not
 * consumed).  A NULL @root means the current process root.
 */
int vfs_lookup_at(mount_t *root, const char *path, vfs_inode_t **out);

/**
 * vfs_mount_flags - Effective MS_* flags of the mount holding @inode
 */
uint32_t vfs_mount_flags(const vfs_inode_t *inode);

/** One row of the MOUNT_LIST information class. */
typedef struct vfs_mount_info {
    uint32_t id;          /* mount id (st_dev) */
    uint32_t flags;       /* effective MS_* */
    char fstype[16];      /* provider type name */
    char source[64];      /* mount source string */
    char target[VFS_PATH_MAX]; /* mount point relative to the caller root */
} vfs_mount_info_t;

/**
 * vfs_mount_enumerate - Snapshot one mount of the caller's namespace
 *
 * @index is a 0-based cursor; *@total receives the number of mounts visible
 * from the caller's namespace root.  Fills @out and returns VFS_OK, or
 * VFS_ERR_NOT_FOUND past the end.  @out may be NULL to only read the total.
 * The snapshot is taken under mount_lock; no lock is held on return.
 */
int vfs_mount_enumerate(uint32_t index, vfs_mount_info_t *out,
                        uint32_t *total);

/**
 * vfs_mount_by_id - Find a mount by its id (st_dev).  Returns a borrowed
 * mount while the table lock is not held; callers that need it to stay
 * alive must be in a context that prevents unmount (kernel callers do).
 * Host tests and MOUNT_LIST use it under the documented convention.
 */
mount_t *vfs_mount_by_id(uint32_t id);

/**
 * vfs_provider_inode - Wrap provider node @node of mount @m in a VFS inode
 *
 * The provider's stat operation fills the generic fields.  Returns a
 * referenced inode (refcount 1) or NULL on allocation/stat failure.  Used
 * by provider mount callbacks for their root and internally for lookups.
 */
vfs_inode_t *vfs_provider_inode(mount_t *m, prov_node_t *node);

/**
 * vfs_path_from_cwd - Resolve @in against the current task's working directory
 *
 * Absolute @in (leading '/') is used as-is; a relative @in is joined as
 * "<cwd>/<in>" (a cwd of "/" never produces "//").  The result is then
 * normalized exactly like every other VFS path (repeated '/' collapsed,
 * "." skipped, ".." pops, never above "/") and copied into @out.
 *
 * The empty string is rejected as VFS_ERR_NOT_FOUND (-ENOENT at the
 * syscall boundary) and a path that cannot fit in @cap as VFS_ERR_NAME
 * (-ENAMETOOLONG).  A task without a working directory (a host-test stub,
 * or a task created before the field existed) resolves against "/".
 *
 * This is the single place relative paths become absolute; the fd layer
 * applies it before every path-taking operation (open, stat, unlink,
 * mkdir).  execve is deliberately excluded: it loads images by name and
 * is not a VFS path operation.
 */
int vfs_path_from_cwd(const char *in, char *out, size_t cap);

/**
 * vfs_lookup - Resolve @path to a REFERENCED inode
 *
 * Normalizes lexically, then walks from the root mount, switching to a
 * mounted filesystem whenever the accumulated path equals a mount path.
 * The caller must release the result with vfs_inode_dereference().
 */
int vfs_lookup(const char *path, vfs_inode_t **out);

/**
 * vfs_permission - Check @mask (VFS_MAY_*) against @inode for the caller
 *
 * Runs the shared security_check() with the current process credential,
 * the inode's object_security_t and the mount's MS_* flags.  There is no
 * uid-0 bypass: capabilities, ownership and ACLs decide.  Returns VFS_OK,
 * VFS_ERR_ACCESS or VFS_ERR_READ_ONLY (VFS_ERR_INVALID for a NULL inode
 * or an unknown mask bit).
 */
int vfs_permission(vfs_inode_t *inode, uint32_t mask);

/**
 * vfs_chmod - Change @inode's permission bits
 *
 * Requires R_SETATTR (owner euid or CAP_FOWNER), honours MS_RDONLY.  The
 * ACL, when present, is kept in sync with the new mode (mode bits are
 * rewritten from the ACL by acl_set).  Returns VFS_OK, VFS_ERR_ACCESS,
 * VFS_ERR_READ_ONLY or VFS_ERR_INVALID.
 */
int vfs_chmod(vfs_inode_t *inode, uint16_t mode);

/**
 * vfs_chown - Change @inode's owner and/or group
 *
 * (uid_t)-1 / (gid_t)-1 leave that field unchanged.  Uses
 * security_check_chown (CAP_CHOWN for a uid change or an arbitrary group;
 * the owner may set a group it belongs to) and honours MS_RDONLY.  On a
 * regular file it always clears S_ISUID/S_ISGID (K12).  Returns VFS_OK or a
 * negative VFS_ERR_*.
 */
int vfs_chown(vfs_inode_t *inode, uid_t uid, gid_t gid);

/**
 * vfs_acl_get - Copy @inode's ACL into @out (referenced)
 *
 * An inode without an ACL yields the three-entry ACL its mode implies.
 * Needs no permission beyond reaching the inode (stat-like).  Returns
 * VFS_OK or a negative status.
 */
int vfs_acl_get(vfs_inode_t *inode, acl_t **out);

/**
 * vfs_acl_set - Replace @inode's ACL (COW) and resync the mode bits
 *
 * Requires R_SETATTR and honours MS_RDONLY.  @acl is copied; the caller
 * keeps its reference.  Returns VFS_OK, VFS_ERR_ACCESS, VFS_ERR_READ_ONLY
 * or VFS_ERR_INVALID.
 */
int vfs_acl_set(vfs_inode_t *inode, const acl_t *acl);

/**
 * vfs_acl_delete - Drop @inode's ACL (the mode stays)
 *
 * Requires R_SETATTR and honours MS_RDONLY.  Returns VFS_OK or a negative
 * status.
 */
int vfs_acl_delete(vfs_inode_t *inode);

/** vfs_open - Resolve @path and open it.  A directory opens as a file. */
int vfs_open(const char *path, uint32_t flags, vfs_file_t **out);

/**
 * vfs_create - Create a regular file through its parent directory
 *
 * @path is normalized, the parent is resolved and its create operation is
 * called with the final component.  @out (optional) receives a referenced
 * inode; the caller releases it with vfs_inode_dereference().
 *
 * Returns VFS_OK, VFS_ERR_READ_ONLY (parent has no create op),
 * VFS_ERR_NOT_DIR (parent is not a directory), VFS_ERR_INVALID (the path
 * names the root), VFS_ERR_EXISTS or a filesystem status.
 */
int vfs_create(const char *path, uint32_t mode, vfs_inode_t **out);

/**
 * vfs_mkdir - Create a directory through its parent directory
 *
 * Same resolution and statuses as vfs_create(); @mode is passed to the
 * filesystem (FAT32 has no permission bits and ignores it).
 */
int vfs_mkdir(const char *path, uint32_t mode);

/**
 * vfs_unlink - Remove a file name through its parent directory
 *
 * Deleting a directory is a filesystem-specific error: use vfs_rmdir().
 * Returns VFS_ERR_READ_ONLY when the parent has no unlink op,
 * VFS_ERR_NOT_DIR for a non-directory parent, or the filesystem's status
 * (VFS_ERR_NOT_FOUND, VFS_ERR_IS_DIR, ...).
 */
int vfs_unlink(const char *path);

/**
 * vfs_rmdir - Remove a directory name through its parent directory
 *
 * The provider/backend decides whether the directory is empty.
 */
int vfs_rmdir(const char *path);

/**
 * vfs_rename - Move @old_path to @new_path
 *
 * Both parents are resolved.  A cross-mount rename is rejected with
 * VFS_ERR_EXDEV before any filesystem operation.  The sticky-bit rule
 * (entry owner euid or CAP_FOWNER) applies to both directories.
 */
int vfs_rename(const char *old_path, const char *new_path);

/**
 * vfs_link - Add @link_path as a second name for @target_path
 *
 * A cross-mount link is rejected with VFS_ERR_EXDEV.  The provider (or
 * inode-ops backend) may still refuse with VFS_ERR_READ_ONLY, e.g. on the
 * initrd.
 */
int vfs_link(const char *target_path, const char *link_path);

/**
 * vfs_truncate - Drop @inode's contents through its truncate op
 *
 * The inode op is optional: a filesystem without it is read-only and the
 * call returns VFS_ERR_READ_ONLY.  A directory returns VFS_ERR_IS_DIR.
 */
int vfs_truncate(vfs_inode_t *inode);

/** vfs_read - Read from an open file; updates file->pos. */
int vfs_read(vfs_file_t *file, void *buf, size_t len, size_t *done);

/** vfs_write - Write to an open file; updates file->pos. */
int vfs_write(vfs_file_t *file, const void *buf, size_t len, size_t *done);

/**
 * vfs_readdir - Read entry file->pos of an open directory
 *
 * On success file->pos advances by one (inode-ops backend) or to the
 * provider's cookie (provider backend).  Returns VFS_ERR_NOT_FOUND at
 * the end of the directory.
 */
int vfs_readdir(vfs_file_t *file, char *name, size_t cap, uint32_t *ino);

/** vfs_close - Close an open file and release its inode reference. */
int vfs_close(vfs_file_t *file);

/** vfs_stat - Stat an inode through its stat operation (or generic fields). */
int vfs_stat(vfs_inode_t *inode, vfs_stat_t *out);

/** vfs_inode_reference - Add one reference to @inode. */
void vfs_inode_reference(vfs_inode_t *inode);

/**
 * vfs_inode_try_reference - Increment @inode->refcount only if non-zero.
 *
 * Returns 1 if a reference was acquired, 0 if @inode is already dying.
 */
int vfs_inode_try_reference(vfs_inode_t *inode);

/**
 * vfs_super_inode_added - Record that a newly allocated inode belongs to @m.
 *
 * Paired automatically with the decrement in vfs_inode_dereference() when
 * refcount reaches zero, preventing vfs_umount() while non-root inodes exist.
 */
void vfs_super_inode_added(mount_t *m);

/**
 * vfs_inode_dereference - Drop one reference
 *
 * At zero: call mount->ops->destroy_inode() (if any), then kfree() the inode.
 */
void vfs_inode_dereference(vfs_inode_t *inode);

#endif /* KERNEL_VFS_H */
