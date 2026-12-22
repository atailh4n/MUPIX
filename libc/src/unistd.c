// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <sys/utsname.h>
#include "ipc.h"
#include "query.h"
#include "unistd.h"
#include "sched.h"

extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
/* Five-argument form: reply (number plus four words). */
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e);
/* Six-argument form: send/call (endpoint, four words, cap/out buffer). */
extern uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e, uintptr_t f);

/* libc/src/fsclient.c: POSIX userspace mount & FD routing bridge. */
int fs_libc_fork(void);
int fs_libc_execve(const char *path, char *const argv[], char *const envp[]);
void fs_libc_on_exit(void);
int fs_libc_open(const char *path, int flags);
int fs_libc_openat(int dirfd, const char *path, int flags, int mode);
int fs_libc_fsync(int fd);
int fs_libc_rename(const char *oldpath, const char *newpath);
int fs_libc_renameat(int olddirfd, const char *oldpath, int newdirfd,
                     const char *newpath);
int fs_libc_unlinkat(int dirfd, const char *path, int flags);
int fs_libc_read(int fd, void *buf, int n);
int fs_libc_write(int fd, const void *buf, int n);
int fs_libc_close(int fd);
int fs_libc_readdir(int fd, char *name, int cap);
int fs_libc_stat(const char *path, struct mupix_stat *st);
int fs_libc_unlink(const char *path);
int fs_libc_mkdir(const char *path);
int fs_libc_chdir(const char *path);
char *fs_libc_getcwd(char *buf, size_t size);
int fs_libc_fchdir(int fd);
int fs_libc_lseek(int fd, int offset, int whence);
int fs_libc_fstat(int fd, struct mupix_stat *st);
int fs_libc_dup(int fd);
int fs_libc_dup2(int oldfd, int newfd);
int fs_libc_dup3(int oldfd, int newfd, int flags);
int fs_libc_getdents64(int fd, void *buf, int len);
int fs_libc_fcntl(int fd, int cmd, int arg);

int fork(void)
{
    return fs_libc_fork();
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return fs_libc_execve(path, argv, envp);
}

/* libc/src/stdio.c: deliver a partial line before the process goes away. */
void stdio_flush(void);

void exit(int status)
{
    stdio_flush();
    fs_libc_on_exit();
    syscall(5, status, 0, 0);
    while (1)
        ;
}

int getpid(void)
{
    return syscall(7, 0, 0, 0);
}

int sleep(const int ticks)
{
    return syscall(8, ticks, 0, 0);
}

int wait(int *status)
{
    return syscall(10, (uintptr_t)status, 0, 0);
}

int waitpid(int pid, int *status, int options)
{
    return (int)syscall(96, (uintptr_t)pid, (uintptr_t)status,
                        (uintptr_t)options);
}

/* Process groups (S3, syscalls 113/114). */
int setpgid(int pid, int pgid)
{
    return (int)syscall(113, (uintptr_t)pid, (uintptr_t)pgid, 0);
}

/* Group of @pid (0 = caller), or -1 with errno. */
int getpgid(int pid)
{
    return (int)syscall(114, (uintptr_t)pid, 0, 0);
}

/* The caller's own process group. */
int getpgrp(void)
{
    return getpgid(0);
}

void gets(char *buf, const int max)
{
    int i = 0;

    if (!buf || max <= 0)
        return;

    while (i < max - 1)
    {
        char c = 0;
        const intptr_t got = (intptr_t)syscall(11, (uintptr_t)&c, 1, 0);
        if (got <= 0)
            break;

        if (c == '\n' || c == '\r')
        {
            buf[i] = '\0';
            syscall(1, (uintptr_t)"\n", 15, 0); // newline
            break;
        }
        else if (c == '\b' && i > 0)
        {
            i--;
            syscall(1, (uintptr_t)"\b \b", 15, 0);
        }
        else if (c >= 32 && c <= 126)
        {
            buf[i++] = c;
            const char echo[2] = {c, '\0'};
            syscall(1, (uintptr_t)echo, 15, 0);
        }
    }
    buf[i] = '\0';
}

int open(const char *path, int flags)
{
    return fs_libc_open(path, flags);
}

int read(int fd, void *buf, int n)
{
    return fs_libc_read(fd, buf, n);
}

int write(int fd, const void *buf, int n)
{
    return fs_libc_write(fd, buf, n);
}

int close(int fd)
{
    int rc = fs_libc_close(fd);
    if (rc == 0 && fd == service_registry_fd())
        service_set_registry(-1);
    return rc;
}

int readdir(int fd, char *name, int cap)
{
    return fs_libc_readdir(fd, name, cap);
}

int stat(const char *path, struct mupix_stat *st)
{
    return fs_libc_stat(path, st);
}

int unlink(const char *path)
{
    return fs_libc_unlink(path);
}

int mkdir(const char *path)
{
    return fs_libc_mkdir(path);
}

int chdir(const char *path)
{
    return fs_libc_chdir(path);
}

char *getcwd(char *buf, size_t size)
{
    return fs_libc_getcwd(buf, size);
}

int fchdir(int fd)
{
    return fs_libc_fchdir(fd);
}

/*
 * openat(dirfd, path, flags, mode): only AT_FDCWD is supported (paths
 * resolve against cwd and route through the userspace filesystem server
 * when under its mount point).  The mode argument is ignored.
 */
int openat(int dirfd, const char *path, int flags, int mode)
{
    return fs_libc_openat(dirfd, path, flags, mode);
}

/*
 * fsync(fd): flush the file's volume.  Remote (fssrv-backed) descriptors
 * send FS_OP_SYNC; kernel descriptors have no write-back cache and succeed.
 */
int fsync(int fd)
{
    return fs_libc_fsync(fd);
}

/* rename(old, new): both paths must live in the same filesystem. */
int rename(const char *oldpath, const char *newpath)
{
    return fs_libc_rename(oldpath, newpath);
}

int renameat(int olddirfd, const char *oldpath, int newdirfd,
             const char *newpath)
{
    return fs_libc_renameat(olddirfd, oldpath, newdirfd, newpath);
}

int unlinkat(int dirfd, const char *path, int flags)
{
    return fs_libc_unlinkat(dirfd, path, flags);
}

int uname(struct utsname *buf)
{
    return syscall(54, (uintptr_t)buf, 0, 0);
}

int dmesg(char *buf, int n, uint64_t *cursor)
{
    return syscall(12, (uintptr_t)buf, (uintptr_t)n, (uintptr_t)cursor);
}

/*
 * Mount namespace (135..137).  The kernel returns a negative errno; the
 * syscall() wrapper turns it into -1 + errno like every other call.
 */
int mount(const char *source, const char *target, const char *fstype,
          unsigned long flags, const void *data)
{
    return (int)syscall5(135, (uintptr_t)source, (uintptr_t)target,
                         (uintptr_t)fstype, (uintptr_t)flags,
                         (uintptr_t)data);
}

int umount2(const char *target, int flags)
{
    return (int)syscall(136, (uintptr_t)target, (uintptr_t)flags, 0);
}

int umount(const char *target)
{
    return umount2(target, 0);
}

int root_switch(const char *new_root)
{
    return (int)syscall(137, (uintptr_t)new_root, 0, 0);
}

/*
 * Information classes (138).  The wrapper returns the kernel value as is:
 * a negative result is an errno, not -1, and errno is not touched.
 */
extern uintptr_t __syscall5_raw(uintptr_t num, uintptr_t a, uintptr_t b,
                                uintptr_t c, uintptr_t d, uintptr_t e);

int sys_query(int32_t target, unsigned int class, void *buf, size_t len)
{
    return (int)__syscall5_raw(138, (uintptr_t)target, (uintptr_t)class,
                               (uintptr_t)buf, (uintptr_t)len, 0);
}


/*
 * Process control (83).  The kernel returns a negative errno on failure;
 * syscall() turns that into -1 + errno.
 */
int kill(int pid, int sig)
{
    return (int)syscall(83, (uintptr_t)pid, (uintptr_t)sig, 0);
}

uid_t getuid(void)
{
    return (uid_t)syscall(23, 0, 0, 0);
}

/* Effective user id (the id access checks use). */
uid_t geteuid(void)
{
    return (uid_t)syscall(115, 0, 0, 0);
}

gid_t getgid(void)
{
    return (gid_t)syscall(24, 0, 0, 0);
}

/* Effective group id. */
gid_t getegid(void)
{
    return (gid_t)syscall(116, 0, 0, 0);
}

/* POSIX: size 0 queries the count, a short list is -EINVAL. */
int getgroups(int size, gid_t list[])
{
    return (int)syscall(117, (uintptr_t)size, (uintptr_t)list, 0);
}

int setuid(uid_t uid)
{
    return (int)syscall(25, (uintptr_t)uid, 0, 0);
}

/* Change only the effective user id (seteuid rules). */
int seteuid(uid_t uid)
{
    return (int)syscall(118, (uintptr_t)uid, 0, 0);
}

int setgid(gid_t gid)
{
    return (int)syscall(26, (uintptr_t)gid, 0, 0);
}

/* Change only the effective group id. */
int setegid(gid_t gid)
{
    return (int)syscall(119, (uintptr_t)gid, 0, 0);
}

/* Replace the supplementary groups (CAP_SETGID). */
int setgroups(size_t size, const gid_t *list)
{
    return (int)syscall(120, (uintptr_t)size, (uintptr_t)list, 0);
}

/* Whole credential snapshot (cred_info_t). */
int getcred(cred_info_t *info)
{
    return (int)syscall(121, (uintptr_t)info, 0, 0);
}

/* Remove capability bits; nothing can be added. */
int cap_drop(cap_t permitted, cap_t effective, cap_t inheritable)
{
    return (int)syscall5(129, (uintptr_t)permitted, (uintptr_t)effective,
                         (uintptr_t)inheritable, 0, 0);
}

/* Set the inheritable set within permitted. */
int cap_set_inheritable(cap_t mask)
{
    return (int)syscall(130, (uintptr_t)mask, 0, 0);
}

/*
 * Mint a credential token (CAP_CRED_ISSUE).  The 64-bit deadline travels as
 * one word on the 64-bit architectures and as low/high words on i386.
 */
int token_create(const cred_spec_t *spec, unsigned flags, uint64_t expires_ns)
{
#if UINTPTR_MAX > 0xFFFFFFFFu
    return (int)syscall6(131, (uintptr_t)spec, (uintptr_t)flags,
                         (uintptr_t)expires_ns, 0, 0, 0);
#else
    return (int)syscall6(131, (uintptr_t)spec, (uintptr_t)flags,
                         (uintptr_t)(uint32_t)expires_ns,
                         (uintptr_t)(uint32_t)(expires_ns >> 32), 0, 0);
#endif
}

/* Apply a token to this process (all threads). */
int token_apply(int fd)
{
    return (int)syscall(132, (uintptr_t)fd, 0, 0);
}

/* Change an inode's mode (owner or CAP_FOWNER). */
int chmod(const char *path, unsigned int mode)
{
    return (int)syscall(122, (uintptr_t)path, (uintptr_t)mode, 0);
}

/* The descriptor form of chmod; needs a WRITE handle. */
int fchmod(int fd, unsigned int mode)
{
    return (int)syscall(123, (uintptr_t)fd, (uintptr_t)mode, 0);
}

/* Change owner/group; -1 leaves a field unchanged. */
int chown(const char *path, int uid, int gid)
{
    return (int)syscall(124, (uintptr_t)path, (uintptr_t)uid, (uintptr_t)gid);
}

/* The descriptor form of chown; needs a WRITE handle. */
int fchown(int fd, int uid, int gid)
{
    return (int)syscall(125, (uintptr_t)fd, (uintptr_t)uid, (uintptr_t)gid);
}

/* Read an inode ACL (derived from the mode if absent). */
int acl_get_file(const char *path, acl_info_t *acl)
{
    return (int)syscall(126, (uintptr_t)path, (uintptr_t)acl, 0);
}

/* Replace an inode ACL (owner or CAP_FOWNER). */
int acl_set_file(const char *path, const acl_info_t *acl)
{
    return (int)syscall(127, (uintptr_t)path, (uintptr_t)acl, 0);
}

/* Drop an inode ACL, keeping the mode. */
int acl_delete_file(const char *path)
{
    return (int)syscall(128, (uintptr_t)path, 0, 0);
}

int shutdown(void)
{
    return syscall(27, 0, 0, 0);
}

int reboot(void)
{
    return syscall(9, 0, 0, 0);
}

int endpoint_create(void)
{
    return endpoint_create_mode(0);
}

int endpoint_create_mode(unsigned int mode)
{
    return (int)syscall(28, (uintptr_t)mode, 0, 0);
}

int send(int ep, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
         int cap)
{
    return syscall6(29, (uintptr_t)ep, m0, m1, m2, m3, (uintptr_t)cap);
}

int recv(int ep, uintptr_t buf[4], int *cap_out)
{
    return syscall(30, (uintptr_t)ep, (uintptr_t)buf, (uintptr_t)cap_out);
}

int call(int ep, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
         uintptr_t out[4])
{
    return syscall6(31, (uintptr_t)ep, m0, m1, m2, m3, (uintptr_t)out);
}

int reply(uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3)
{
    return syscall5(32, m0, m1, m2, m3, 0);
}

int ipc_send_v2(int ep_fd, const mupix_ipc_msg_t *msg)
{
    return (int)syscall(91, (uintptr_t)ep_fd, (uintptr_t)msg, 0);
}

int ipc_recv_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    return (int)syscall(92, (uintptr_t)ep_fd, (uintptr_t)msg, 0);
}

int ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg)
{
    return (int)syscall(93, (uintptr_t)ep_fd, (uintptr_t)msg, 0);
}

int ipc_reply_v2(const mupix_ipc_msg_t *msg)
{
    return (int)syscall(94, (uintptr_t)msg, 0, 0);
}

int ipc_cancel(int tid)
{
    return (int)syscall(95, (uintptr_t)tid, 0, 0);
}

int ipc_peer_cred(const mupix_ipc_msg_t *msg, cred_info_t *out)
{
    return (int)syscall(133, (uintptr_t)msg, (uintptr_t)out, 0);
}

int shm_create(unsigned int size)
{
    return syscall(33, (uintptr_t)size, 0, 0);
}

int shm_map(int fd, void *vaddr, unsigned int flags)
{
    return syscall(34, (uintptr_t)fd, (uintptr_t)vaddr, (uintptr_t)flags);
}

int shm_unmap(void *vaddr)
{
    return syscall(35, (uintptr_t)vaddr, 0, 0);
}

int cap_restrict(int fd, unsigned int mask)
{
    return syscall(36, (uintptr_t)fd, (uintptr_t)mask, 0);
}

int getrandom(void *buf, size_t len)
{
    return syscall(37, (uintptr_t)buf, (uintptr_t)len, 0);
}

/*
 * Thread-local storage descriptors (i386 LDT, sdk/ABI.md): set installs a
 * TLS entry (%gs), get reads one back.  entry_number == -1 asks the kernel
 * for the first free entry and the chosen number is written back into the
 * structure.
 */
int set_thread_area(struct user_desc *u_info)
{
    return syscall(88, (uintptr_t)u_info, 0, 0);
}

int get_thread_area(struct user_desc *u_info)
{
    return syscall(89, (uintptr_t)u_info, 0, 0);
}

int lseek(int fd, int offset, int whence)
{
    return fs_libc_lseek(fd, offset, whence);
}

int fstat(int fd, struct mupix_stat *st)
{
    return fs_libc_fstat(fd, st);
}

int dup(int fd)
{
    return fs_libc_dup(fd);
}

int dup2(int oldfd, int newfd)
{
    int rc = fs_libc_dup2(oldfd, newfd);
    if (rc >= 0 && oldfd != newfd && newfd == service_registry_fd())
        service_set_registry(-1);
    return rc;
}

int dup3(int oldfd, int newfd, int flags)
{
    int rc = fs_libc_dup3(oldfd, newfd, flags);
    if (rc >= 0 && oldfd != newfd && newfd == service_registry_fd())
        service_set_registry(-1);
    return rc;
}

int pipe2(int fds[2], int flags)
{
    return syscall(47, (uintptr_t)fds, (uintptr_t)flags, 0);
}

int getdents64(int fd, void *buf, int len)
{
    return fs_libc_getdents64(fd, buf, len);
}

int fcntl(int fd, int cmd, int arg)
{
    return fs_libc_fcntl(fd, cmd, arg);
}

/*
 * Threads (syscalls 59..62).
 *
 * clone() is the raw five-argument entry: the child returns 0 on the new
 * stack, so only an assembly launcher may use a non-zero @stack (see
 * libc/include/sched.h).
 */
int clone(uint32_t flags, uintptr_t stack, int *ptid, int *ctid,
          uintptr_t tls)
{
    return (int)syscall5(59, (uintptr_t)flags, stack, (uintptr_t)ptid,
                         (uintptr_t)ctid, tls);
}

int gettid(void)
{
    return (int)syscall(60, 0, 0, 0);
}

int exit_group(int status)
{
    syscall(61, (uintptr_t)status, 0, 0);
    while (1)
        ;
}

int getcpu(void)
{
    return (int)syscall(62, 0, 0, 0);
}
