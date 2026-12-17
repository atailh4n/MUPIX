/* SPDX-License-Identifier: GPL-2.0-only */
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
/* Defined in proc_ipc.h (the process-server protocol); proc_list(2)
 * fills an array of them. */
struct mupix_proc_info;

int fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
void exit(int status);
int getpid(void);
int sleep(int ticks);
int wait(int *status);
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
 * ino, type, size, mode, nlink (five uint32_t, in that order).
 */
struct mupix_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
};
#define MUPIX_S_IFREG 0
#define MUPIX_S_IFDIR 1
int stat(const char *path, struct mupix_stat *st);
/* Remove a file / create a directory.  Return 0 or -1. */
int unlink(const char *path);
int mkdir(const char *path);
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
int dmesg(char *buf, int n);
void ps(void);
void meminfo(void);
/*
 * Process control and introspection (syscalls 83/84).
 *
 *   kill(pid, sig)  sig 0 checks existence and permission only; 9 and 15
 *                   terminate the whole process (wait status 128+sig).
 *                   The caller's uid must match the target's, or be root.
 *                   pid 1 is refused with EPERM.
 *   proc_list(buf, max)
 *                   one row per thread into buf (struct mupix_proc_info
 *                   from proc_ipc.h); returns the row count.
 *
 * Both return -1 and set errno on failure, like every libc wrapper.
 */
int kill(int pid, int sig);
int proc_list(struct mupix_proc_info *buf, int max);
/*
 * Service namespace (syscalls 85..87): servers are discovered by name under
 * /services instead of through inherited fixed descriptors.
 *
 *   object_publish(fd, name)   name fd's object below /services (root only)
 *   object_unpublish(name)     remove the name (root only)
 *   service_open(name, access) descriptor for the named service
 *
 * A name is 1..63 bytes with no '/'.  access is an ACCESS_* mask; the
 * service object's owner/mode decides what is granted (root gets ALL).
 * Returns 0 / a descriptor, or -1 with errno set.
 */
int object_publish(int fd, const char *name);
int object_unpublish(const char *name);
int service_open(const char *name, unsigned int access);
/*
 * Effective credentials.  setuid/setgid are the simplified kernel rule:
 * root may set anything, a non-root task may only re-set its own value
 * (so dropping root is irreversible).  They return 0 or -1.
 */
int getuid(void);
int getgid(void);
int setuid(int uid);
int setgid(int gid);
/* Power off (ACPI \_S5).  Returns only if the platform cannot shut down. */
int shutdown(void);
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
#define ACCESS_READ    (1u << 0)
#define ACCESS_WRITE   (1u << 1)
#define ACCESS_EXECUTE (1u << 2)
#define ACCESS_DELETE  (1u << 3)
#define ACCESS_ALL     (ACCESS_READ | ACCESS_WRITE | ACCESS_EXECUTE | ACCESS_DELETE)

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
