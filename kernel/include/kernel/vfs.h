/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H

#include <stddef.h>
#include <stdint.h>

#include <arch/spinlock.h>
#include <kernel/block.h>

/**
 * Virtual filesystem switch (core).
 *
 * A filesystem registers a vfs_fs_type.  Mounting it creates a vfs_super
 * (one mounted instance) whose root is a vfs_inode.  Inodes carry a small
 * generic header (type, size, mode, link count, reference count) plus a
 * pointer to filesystem-private data and a table of inode operations.
 *
 * The VFS owns the namespace policy: path normalization, mount traversal
 * and reference counting.  Filesystems own everything below an inode:
 * they allocate inodes (with kmalloc), fill them in and implement the
 * inode operations.
 *
 * Ownership rule (the single allocation rule of this layer):
 *   - vfs.c allocates exactly two things with kmalloc: a vfs_super at
 *     mount time and a vfs_file at open time.  It never allocates inode
 *     storage.
 *   - Filesystems allocate inode structs with kmalloc.  When an inode's
 *     reference count reaches zero the VFS calls
 *     sb->ops->destroy_inode(inode) so the filesystem can release
 *     inode->data, and then frees the inode struct itself.  A filesystem
 *     must therefore NOT free the inode struct in destroy_inode.
 *   - The VFS allocates the superblock.  At unmount it calls
 *     sb->ops->destroy_super(sb) so the filesystem can release sb->data,
 *     and then frees the superblock.
 *
 * Reference counting: lookup returns a REFERENCED inode (the filesystem
 * either increments the count or hands over the reference of a freshly
 * created inode).  A superblock's root inode holds one reference for the
 * whole life of the mount.  Callers release references with
 * vfs_inode_dereference().  The count is updated atomically because forked
 * processes can reference the same inode from different CPUs.
 *
 * Locking (SMP): three locks protect mutable state, and the order below is
 * global -- a context may take a later lock while holding an earlier one,
 * never the reverse:
 *
 *     vfs_file -> vfs_inode -> vfs_super -> block device (FAT32/ATA state)
 *
 *  - vfs_file.lock guards pos/flags; a whole read/write/readdir holds it.
 *  - vfs_inode.lock guards size and the filesystem's private mutable data.
 *  - vfs_super.lock guards open_files and every FAT32 metadata mutation.
 *
 * Every filesystem lock is taken with spin_lock_irqsave(): although the
 * filesystem runs in syscall context (the timer only schedules and the
 * keyboard only touches its own ring), a lock holder can be preempted by
 * the timer, and a spinner that disabled interrupts would then deadlock
 * waiting for a holder that cannot run.  Disabling interrupts while a
 * lock is held is the price of that liveness guarantee; each lock is held
 * for one filesystem operation only, never across console output or
 * sched_schedule().
 *
 * Paths are absolute, '/'-separated and normalized lexically before the
 * walk: repeated '/' and trailing '/' collapse, "." is skipped and ".."
 * pops a component (never above "/").  Components are at most
 * VFS_NAME_MAX bytes, the whole path is shorter than VFS_PATH_MAX and at
 * most VFS_MAX_DEPTH components deep.  Symlinks do not exist yet, so the
 * lexical resolution is exact.  Because ".." is resolved before the walk,
 * ".." at a mount root returns to the mount point's parent, not to the
 * mounted filesystem's internal parent.
 *
 * Permissions: every inode carries a Unix mode plus an owner uid/gid,
 * and the VFS enforces the classic owner/group/other permission bits
 * against the current task's effective uid/gid (vfs_permission()).  The
 * numeric order is the Unix one: read = 4, write = 2, execute = 1.  Root
 * (uid 0) bypasses the check.  There is no supplementary group list, so
 * exactly one gid is consulted.  Filesystem-specific ownership policy
 * (FAT32/MUPIXFS are root-owned) lives in the adapters.
 */

/* Limits. */
#define VFS_NAME_MAX 255   /* longest single path component, in bytes */
#define VFS_PATH_MAX 1024  /* path buffer size; a path is shorter than this */
#define VFS_MAX_DEPTH 32   /* maximum number of components after normalization */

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
#define VFS_ERR_TOO_DEEP (-11)  /* more than VFS_MAX_DEPTH components */
#define VFS_ERR_READ_ONLY (-12) /* write attempted on a read-only filesystem */
#define VFS_ERR_NOT_EMPTY (-13) /* directory has entries (future rmdir) */
#define VFS_ERR_NO_SPACE (-14)  /* the filesystem is out of space */
#define VFS_ERR_ACCESS  (-15)   /* permission denied (DAC), distinct from READ_ONLY */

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

/* Node types. */
typedef enum {
    VFS_FILE,
    VFS_DIR
} vfs_node_type_t;

struct vfs_super;
struct vfs_inode;

/** Generic stat result, filled by an inode's stat operation. */
typedef struct vfs_stat {
    uint32_t ino;
    vfs_node_type_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
} vfs_stat_t;

/**
 * Inode operations.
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
 * unlink:  remove @name (files only: a directory is a filesystem-specific
 *          error, since recursive delete/rmdir does not exist yet).
 * mkdir:   create directory @name; @out receives a REFERENCED inode.
 *
 * A NULL create/unlink/mkdir means the filesystem is read-only and the
 * VFS returns VFS_ERR_READ_ONLY before the adapter is involved.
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
    int (*truncate)(struct vfs_inode *inode);
} vfs_inode_ops_t;

/**
 * Superblock operations.
 *
 * destroy_inode: release inode->data (filesystem-private).  The VFS frees
 *                the inode struct afterwards.
 * destroy_super: release sb->data.  The VFS frees the superblock afterwards.
 */
typedef struct vfs_super_ops {
    void (*destroy_inode)(struct vfs_inode *inode);
    void (*destroy_super)(struct vfs_super *sb);
} vfs_super_ops_t;

/** Generic inode header.  @data is owned by the filesystem. */
typedef struct vfs_inode {
    uint32_t ino;
    vfs_node_type_t type;
    uint32_t size;
    uint32_t mode;      /* Unix permission bits (rwxrwxrwx) */
    uint32_t uid;       /* owner; set by the filesystem when it builds the inode */
    uint32_t gid;       /* owner group */
    uint32_t nlink;
    uint32_t refcount;  /* atomic: forked processes share the inode */
    struct vfs_super *sb;
    const vfs_inode_ops_t *ops;
    void *data;
    /*
     * Protects this inode's mutable state: the generic @size and whatever
     * mutable fields the filesystem keeps behind @data (FAT32's cached
     * size/first cluster/entry location and the sequential-read hint).
     * Immutable fields (ino, type, mode, uid, gid, nlink, sb, ops, data
     * pointer itself) need no lock once the inode is built.
     */
    spinlock_t lock;
} vfs_inode_t;

/** One mounted filesystem instance. */
typedef struct vfs_super {
    const struct vfs_fs_type *type;
    block_device_t *dev;
    vfs_inode_t *root;
    const vfs_super_ops_t *ops;
    void *data;
    struct vfs_super *next;
    char mount_path[VFS_PATH_MAX];
    uint32_t open_files;
    uint32_t live_inodes; /* atomic: number of live inodes belonging to sb */
    /*
     * Filesystem-wide mutable state: @open_files here, and for FAT32 all
     * allocation/FAT/FSInfo/dirty-bit updates (every on-disk mutation).
     * Never taken from IRQ context, so plain spin_lock() is safe and
     * keeps hardware interrupts enabled during slow block I/O.
     */
    spinlock_t lock;
} vfs_super_t;

/** One open file (or directory) handle. */
typedef struct vfs_file {
    vfs_inode_t *inode;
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
    int (*mount)(vfs_super_t *sb, block_device_t *dev);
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
 * (the final component may be absent: directories cannot be created in
 * the root filesystem yet, so a mount point is allowed to not exist).
 *
 * Returns VFS_OK, VFS_ERR_EXISTS, VFS_ERR_NO_MOUNT, VFS_ERR_NOT_FOUND,
 * VFS_ERR_NOT_DIR, VFS_ERR_NO_MEMORY or a status from type->mount.
 */
int vfs_mount(const char *path, const vfs_fs_type_t *type,
              block_device_t *dev);

/**
 * vfs_umount - Unmount @path
 *
 * Refused with VFS_ERR_BUSY while any file is open or the root inode is
 * referenced elsewhere.  Otherwise the root reference is released, the
 * filesystem is told to destroy the superblock and the VFS frees it.
 */
int vfs_umount(const char *path);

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
 * Uses the current task's effective uid/gid.  Root (uid 0) is allowed
 * everything.  Otherwise the owner bits apply when inode->uid matches,
 * else the group bits when inode->gid matches, else the other bits.
 * Returns VFS_OK or VFS_ERR_ACCESS (VFS_ERR_INVALID for a NULL inode or
 * an unknown mask bit).
 */
int vfs_permission(vfs_inode_t *inode, uint32_t mask);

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
 * vfs_unlink - Remove a name through its parent directory
 *
 * Deleting a directory is a filesystem-specific error: there is no rmdir
 * or recursive delete yet.  Returns VFS_ERR_READ_ONLY when the parent has
 * no unlink op, VFS_ERR_NOT_DIR for a non-directory parent, or the
 * filesystem's status (VFS_ERR_NOT_FOUND, VFS_ERR_IS_DIR, ...).
 */
int vfs_unlink(const char *path);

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
 * On success file->pos advances by one.  Returns VFS_ERR_NOT_FOUND at the
 * end of the directory.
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
 * vfs_super_inode_added - Record that a newly allocated inode belongs to @sb.
 *
 * Paired automatically with the decrement in vfs_inode_dereference() when
 * refcount reaches zero, preventing vfs_umount() while non-root inodes exist.
 */
void vfs_super_inode_added(vfs_super_t *sb);

/**
 * vfs_inode_dereference - Drop one reference
 *
 * At zero: call sb->ops->destroy_inode() (if any), then kfree() the inode.
 */
void vfs_inode_dereference(vfs_inode_t *inode);

#endif /* KERNEL_VFS_H */
