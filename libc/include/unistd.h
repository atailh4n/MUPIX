// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/unistd.h
#ifndef UNISTD_H
#define UNISTD_H

#include <stdint.h>
#include <stddef.h>

/* Fully defined below; the descriptor prototypes only need the tag. */
struct mupix_stat;

int fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
void exit(int status);
int getpid(void);
int sleep(int ticks);
#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 4
int wait(int *status);
int waitpid(int pid, int *status, int options);

/*
 * Process groups (S3, syscalls 113/114).
 *
 *   setpgid(pid, pgid)  join or create a group: pid 0 is the caller,
 *                       pgid 0 means "the target's own pid" (so
 *                       setpgid(0, 0) starts a new group led by us).
 *                       A process may change its own group or a
 *                       child's, and only into an existing group (or a
 *                       new one named after the target).  Returns 0 or
 *                       -1 with errno.
 *   getpgid(pid)        the group of pid (0 = caller), or -1/ESRCH.
 *   getpgrp()           getpgid(0).
 *
 * Sessions are 04: there is one implicit session today, so the
 * "group belongs to the session" check only asks that it exists.
 */
int setpgid(int pid, int pgid);
int getpgid(int pid);
int getpgrp(void);

/*
 * POSIX wait-status encoding (same as kernel/include/kernel/signal.h):
 * normal exit (code << 8), signal death (sig & 0x7f), stopped
 * ((sig << 8) | 0x7f) and continued (0xffff).  A signal death from the
 * kernel keeps the legacy 128+sig value, whose low seven bits are the
 * signal, so WIFSIGNALED/WTERMSIG read it correctly too.
 */
#define WTERMSIG(s)    ((s) & 0x7f)
#define WSTOPSIG(s)    (((s) & 0xff00) >> 8)
#define WEXITSTATUS(s) (((s) & 0xff00) >> 8)
#define WIFEXITED(s)   (WTERMSIG(s) == 0)
#define WIFSIGNALED(s) (((signed char)(WTERMSIG(s) + 1) >> 1) > 0)
#define WIFSTOPPED(s)  (((s) & 0xff) == 0x7f)
#define WIFCONTINUED(s) ((s) == 0xffff)
void gets(char *buf, int max);
/*
 * File descriptors are small non-negative integers (0, 1, 2, ...) naming
 * entries in the per-process descriptor table.  Numbers are reused the
 * POSIX way (lowest free first); the kernel keeps a generation-protected
 * object handle behind each one, but that is not visible here.  Treat an
 * fd as opaque: only compare it with other fds and test `< 0` for errors.
 *
 * On failure the syscall wrappers return -1 and set errno (libc/include/
 * errno.h); test `< 0` and consult errno for the reason.
 */
/*
 * open(2) flags and fcntl(2) live in fcntl.h.  The values match the
 * kernel's VFS_O_* bits; O_RDONLY is the access bit, not zero, but the
 * syscall still accepts 0 as read-only for legacy callers.
 */
#include <fcntl.h>
int read(int fd, void *buf, int n);
int write(int fd, const void *buf, int n);
int close(int fd);

/*
 * Descriptor operations (syscalls 42..49).  On failure they return -1 and
 * set errno, like every libc wrapper.  A descriptor is a small non-negative
 * integer: never assume it is stable across close/open, only pass it back.
 *
 *   lseek(fd, off, whence)  SEEK_SET(0)/SEEK_CUR(1)/SEEK_END(2)
 *   fstat(fd, st)          stat the open file
 *   dup(fd)                new descriptor, same open file (shared offset)
 *   dup2(old, new)         new becomes a copy of old (new is closed first)
 *   dup3(old, new, flags)  dup2 + O_CLOEXEC; old == new is invalid
 *   pipe2(fds, flags)      O_CLOEXEC / O_NONBLOCK for both ends
 */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

int lseek(int fd, int offset, int whence);
int fstat(int fd, struct mupix_stat *st);
int dup(int fd);
int dup2(int oldfd, int newfd);
int dup3(int oldfd, int newfd, int flags);
int pipe2(int fds[2], int flags);

/*
 * Linux dirent64 records, as returned by getdents64(fd, buf, len):
 * 8-byte aligned, d_type is DT_UNKNOWN (the kernel readdir yields only a
 * name and an inode number).
 */
struct dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};
#define DT_UNKNOWN 0
int getdents64(int fd, void *buf, int len);
/*
 * Directory entry iteration: fills name (up to cap bytes) and returns 0,
 * or returns -1 at the end of the directory.
 */
int readdir(int fd, char *name, int cap);
/*
 * stat(2) result.  This layout is ABI and is mirrored in kernel/fd.h:
 * ino, type, size, mode, nlink, uid, gid, rdev (eight uint32_t, in that
 * order).  rdev is the device id of a MUPIX_S_IFCHR / MUPIX_S_IFBLK node
 * and 0 for everything else.
 */
struct mupix_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};
#define MUPIX_S_IFREG 0
#define MUPIX_S_IFDIR 1
#define MUPIX_S_IFCHR 2
#define MUPIX_S_IFBLK 3
int stat(const char *path, struct mupix_stat *st);
/* Remove a file / create a directory.  Return 0 or -1. */
int unlink(const char *path);
int mkdir(const char *path);

/*
 * fsync(fd): flush the volume that backs @fd.  Kernel descriptors have no
 * write-back cache and succeed immediately; fssrv-backed descriptors send
 * FS_OP_SYNC so FAT32 metadata reaches the block device.
 */
int fsync(int fd);

/*
 * rename(old, new) / renameat(olddirfd, old, newdirfd, new): move a name.
 * The two paths must be on the same filesystem (EXDEV otherwise).  The
 * fssrv-backed form takes two directory descriptors that name the same
 * open directory; only single path components are moved.
 */
int rename(const char *oldpath, const char *newpath);
int renameat(int olddirfd, const char *oldpath, int newdirfd,
             const char *newpath);

/* unlinkat(dirfd, path, 0): unlink relative to a directory descriptor.
 * AT_REMOVEDIR is not supported yet (EINVAL). */
#define AT_REMOVEDIR 0x200
int unlinkat(int dirfd, const char *path, int flags);
/*
 * Working directory.  A relative path in open/stat/unlink/mkdir is
 * resolved against it; fork copies it and exec keeps it.
 *
 *   chdir(path)       change it (a relative path resolves against the
 *                     current directory); the stored path is canonical
 *   getcwd(buf, size) copy the absolute path including the NUL; returns
 *                     buf, or NULL with errno == ERANGE when size is too
 *                     small (nothing is written)
 *   fchdir(fd)        always fails with ENOTSUP: the VFS keeps no path
 *                     per inode, so an open directory's path cannot be
 *                     reconstructed
 */
int chdir(const char *path);
char *getcwd(char *buf, size_t size);
int fchdir(int fd);
/*
 * dmesg(buf, n, cursor) - read the kernel log ring as text.
 *
 * A NULL cursor starts at the oldest record.  Otherwise only records with
 * seq > *cursor are returned and *cursor is advanced past everything the
 * call examined, so the next call never repeats a record (a seq gap means
 * records were dropped).  Returns the number of text bytes written, the
 * buffer is NUL terminated, or a negative value on failure.
 */
int dmesg(char *buf, int n, uint64_t *cursor);
/*
 * Process control (syscall 83).
 *
 *   kill(pid, sig)  sig 0 checks existence and permission only; any signal
 *                   1..31 applies its disposition (SIGKILL/SIGSTOP are
 *                   special), and a signal death keeps wait status
 *                   128+sig (the low seven bits are the signal).
 *                   The caller's uid must match the target's, or be root.
 *                   pid 1 is refused with EPERM.
 *
 * Returns -1 and sets errno on failure, like every libc wrapper.  Process
 * information is <query.h> (SYS_QUERY), not a separate syscall.
 */
int kill(int pid, int sig);

/*
 * Signal syscalls (S2), mirroring kernel/include/kernel/syscall.h.
 * Use libc/include/signal.h instead of these numbers:
 *  110 sigaction(sig, act, oldact)
 *  111 sigprocmask(how, set, oldset)
 *  112 sigreturn(frame)   (the libc trampoline; never called directly)
 */
#define SYS_SIGACTION   110
#define SYS_SIGPROCMASK 111
#define SYS_SIGRETURN   112
/* Userspace registry (IPC v2). Names are 1..24 bytes without '/'.
 * An init passes a CALL-only descriptor across exec. No registry is required.
 * Dynamic endpoints export only CALL. Keep the generation for removal. */
void service_set_registry(int fd);
int service_registry_fd(void);
int service_publish(int fd, const char *name, unsigned version, uint32_t *generation);
int service_unpublish(const char *name, uint32_t generation);
int service_open_version(const char *name, unsigned rights, unsigned version,
                         uint32_t *generation);
int service_open(const char *name, unsigned rights); /* version 1 */
/*
 * Credentials (Auth-A A8, syscalls 23..26 and 115..121).
 *
 * getuid/getgid are the REAL ids, geteuid/getegid the effective ones and
 * getcred the whole snapshot (real/effective/saved ids, supplementary
 * groups and the three capability sets).  setuid/setgid follow
 * POSIX.1-2017: with CAP_SETUID/CAP_SETGID any value is allowed and all
 * three ids move, otherwise only the effective id may move to the real or
 * saved value.  setgroups needs CAP_SETGID.  All return 0 or -1 with errno.
 *
 * cap_drop removes capability bits (it can never add one) and
 * cap_set_inheritable sets the inheritable set within the permitted set;
 * exec keeps only permitted ^ inheritable.
 */
#include <cred.h>
#include <security.h>

uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int getgroups(int size, gid_t list[]);
int setuid(uid_t uid);
int seteuid(uid_t uid);
int setgid(gid_t gid);
int setegid(gid_t gid);
int setgroups(size_t size, const gid_t *list);
int getcred(cred_info_t *info);
int cap_drop(cap_t permitted, cap_t effective, cap_t inheritable);
int cap_set_inheritable(cap_t mask);
/*
 * Credential tokens (Auth-A A9, syscalls 131/132).
 *
 * token_create mints an object carrying @spec when the caller holds
 * CAP_CRED_ISSUE and every requested capability is within its own
 * permitted set; identity changes additionally need CAP_SETUID/SETGID.
 * The result is a descriptor: dup/restrict/IPC transfer can only narrow
 * its rights.  @expires_ns is an absolute CLOCK_MONOTONIC deadline
 * (0 = none).  token_apply replaces the calling process's credential
 * (all threads) with the token's; a TOKEN_ONE_SHOT token is consumed
 * by the first apply and an expired one is refused with EACCES.
 */
int token_create(const cred_spec_t *spec, unsigned flags,
                 uint64_t expires_ns);
int token_apply(int fd);
/*
 * Metadata and ACL operations (syscalls 122..128).  chmod/fchmod need
 * ownership or CAP_FOWNER (R_SETATTR); chown/fchown follow the CAP_CHOWN
 * and owner-group rules, with -1 meaning "leave unchanged".  FAT32 has no
 * ACLs: acl_get derives one from the mode, acl_set is ENOTSUP.
 */
int chmod(const char *path, unsigned int mode);
int fchmod(int fd, unsigned int mode);
int chown(const char *path, int uid, int gid);
int fchown(int fd, int uid, int gid);
/*
 * File ACL operations (Linux-style names so they do not collide with the
 * acl_t reference helpers of security.h): get derives a three-entry ACL
 * from the mode when the file stores none, set replaces it, delete drops
 * it.  FAT32 stores no ACL: set is ENOTSUP.
 */
int acl_get_file(const char *path, acl_info_t *acl);
int acl_set_file(const char *path, const acl_info_t *acl);
int acl_delete_file(const char *path);
/* Power off (ACPI \_S5) or reboot (ACPI RESET_REG). */
int shutdown(void);
int reboot(void);
/*
 * Mount namespace (task 02 V4, syscalls 135..137).  All three need
 * CAP_MOUNT.  mount() takes "mupixfs", "userfs" (data is the
 * mount_userfs_data_t of <mount.h>) or "dev"; MS_BIND makes source a path.
 * umount2 flags: MNT_DETACH detaches immediately.  root_switch re-roots the
 * calling process (and the global namespace) at a mount point; other
 * processes keep their old root and cwd.
 */
int mount(const char *source, const char *target, const char *fstype,
          unsigned long flags, const void *data);
int umount(const char *target);
int umount2(const char *target, int flags);
int root_switch(const char *new_root);
/*
 * IPC-2: synchronous endpoints carrying four machine words.
 * endpoint_create returns a descriptor (close it with close).
 *
 *   send(ep, m0..m3, cap)  cap is a handle to transfer or -1
 *   recv(ep, buf, cap_out) cap_out receives the transferred handle or -1
 *   call(ep, m0..m3, out)  delivers, waits for reply words into out
 *   reply(m0..m3)         answers the outstanding call
 *
 * send/call/recv return 0 or -1; reply returns 0 or -1 when there is no
 * outstanding call.  A blocked sender/receiver/caller returns -1 if the
 * endpoint is destroyed (or the server exits) while it waits.
 */
int endpoint_create(void);
/* Endpoint with an explicit 07777 mode for other credentials (0 = 0600). */
int endpoint_create_mode(unsigned int mode);
int send(int ep, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
         int cap);
int recv(int ep, uintptr_t buf[4], int *cap_out);
int call(int ep, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
         uintptr_t out[4]);
int reply(uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3);

/*
 * IPC-3: shared memory and rights restriction.
 *
 *   shm_create(size)   new 1 MiB-max shared object, returns a handle
 *   shm_map(fd, va, f) f must be page aligned and unmapped; f bit 0 = write
 *   shm_unmap(va)      drop this task's mapping at va
 *   restrict(fd, mask) new handle whose rights are old & mask
 *
 * restrict can only remove rights (mask bits the handle lacks are
 * ignored); the original handle keeps its rights.  A restricted handle
 * sent over IPC arrives restricted.  Access bits match the kernel's:
 */
#define ACCESS_READ     (1u << 0)
#define ACCESS_WRITE    (1u << 1)
#define ACCESS_EXECUTE  (1u << 2)
#define ACCESS_DELETE   (1u << 3)
#define ACCESS_IPC_CALL (1u << 4)
#define ACCESS_IPC_SEND (1u << 5)
#define ACCESS_IPC_RECV (1u << 6)
#define ACCESS_TRANSFER (1u << 7)
#define ACCESS_ALL      (ACCESS_READ | ACCESS_WRITE | ACCESS_EXECUTE | \
                         ACCESS_DELETE | ACCESS_IPC_CALL | ACCESS_IPC_SEND | \
                         ACCESS_IPC_RECV | ACCESS_TRANSFER)

#define SHM_WRITABLE 1u

int shm_create(unsigned int size);
int shm_map(int fd, void *vaddr, unsigned int flags);
int shm_unmap(void *vaddr);
int shm_size(int fd);
/* Named cap_restrict: "restrict" is a C keyword (syscall 36). */
int cap_restrict(int fd, unsigned int mask);

/*
 * Fill buf with len bytes from the kernel CSPRNG.  Returns the number of
 * bytes written (len is capped at 4096) or -1 on a bad buffer.
 */
int getrandom(void *buf, size_t len);

/*
 * Thread-local storage descriptors (i386, syscalls 88/89).
 *
 * struct user_desc is the 16-byte Linux i386 layout (asm/ldt.h): the
 * bitfields pack into the word at offset 12, least significant bit first
 * (seg_32bit bit 0, contents bits 1-2, read_exec_only bit 3,
 * limit_in_pages bit 4, seg_not_present bit 5, useable bit 6).
 *
 * set_thread_area installs the descriptor as a TLS entry of the calling
 * process's LDT and loads it into %gs on return; entry_number = -1
 * allocates the first free TLS entry and the kernel writes the chosen
 * number back.  get_thread_area reads an entry back.  Both return 0 or -1
 * with errno set; riscv64 has no LDT and reports ENOSYS.  The ABI is
 * documented in sdk/ABI.md.
 */
struct user_desc
{
    unsigned int entry_number;
    unsigned int base_addr;
    unsigned int limit;
    unsigned int seg_32bit : 1;
    unsigned int contents : 2;
    unsigned int read_exec_only : 1;
    unsigned int limit_in_pages : 1;
    unsigned int seg_not_present : 1;
    unsigned int useable : 1;
};

int set_thread_area(struct user_desc *u_info);
int get_thread_area(struct user_desc *u_info);

/*
 * The display capability wrappers (syscalls 55..58) are in display.h:
 * display_info, display_map, display_flush and display_read_input.
 */
#endif
