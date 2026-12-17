// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <sys/utsname.h>
#include "unistd.h"
#include "sched.h"

extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
/* Five-argument form: reply (number plus four words). */
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e);
/* Six-argument form: send/call (endpoint, four words, cap/out buffer). */
extern uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e, uintptr_t f);

int fork(void)
{
    return syscall(4, 0, 0, 0);
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return syscall(6, (uintptr_t)path, (uintptr_t)argv, (uintptr_t)envp);
}

/* libc/src/stdio.c: deliver a partial line before the process goes away. */
void stdio_flush(void);

void exit(int status)
{
    stdio_flush();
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

void gets(char *buf, const int max)
{
    int i = 0;
    while (i < max - 1)
    {
        char c;
        syscall(11, (uintptr_t)&c, 1, 0);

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
    return syscall(13, (uintptr_t)path, (uintptr_t)flags, 0);
}

int read(int fd, void *buf, int n)
{
    return syscall(14, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)n);
}

int write(int fd, const void *buf, int n)
{
    return syscall(15, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)n);
}

int close(int fd)
{
    return syscall(16, (uintptr_t)fd, 0, 0);
}

int readdir(int fd, char *name, int cap)
{
    return syscall(19, (uintptr_t)fd, (uintptr_t)name, (uintptr_t)cap);
}

int stat(const char *path, struct mupix_stat *st)
{
    return syscall(20, (uintptr_t)path, (uintptr_t)st, 0);
}

int unlink(const char *path)
{
    return syscall(21, (uintptr_t)path, 0, 0);
}

int mkdir(const char *path)
{
    return syscall(22, (uintptr_t)path, 0, 0);
}

int chdir(const char *path)
{
    return syscall(50, (uintptr_t)path, 0, 0);
}

char *getcwd(char *buf, size_t size)
{
    return (int)syscall(51, (uintptr_t)buf, (uintptr_t)size, 0) < 0 ? 0 : buf;
}

int fchdir(int fd)
{
    return syscall(52, (uintptr_t)fd, 0, 0);
}

/*
 * openat(dirfd, path, flags, mode): only AT_FDCWD is supported by the
 * kernel (the VFS cannot name a directory from an fd), which is exactly
 * what open() does implicitly.  The mode argument is ignored.
 */
int openat(int dirfd, const char *path, int flags, int mode)
{
    return syscall5(53, (uintptr_t)dirfd, (uintptr_t)path, (uintptr_t)flags,
                    (uintptr_t)mode, 0);
}

int uname(struct utsname *buf)
{
    return syscall(54, (uintptr_t)buf, 0, 0);
}

int dmesg(char *buf, int n)
{
    return syscall(12, (uintptr_t)buf, (uintptr_t)n, 0);
}


void ps(void)
{
    syscall(17, 0, 0, 0);
}

void meminfo(void)
{
    syscall(18, 0, 0, 0);
}

/*
 * Process control and introspection (83/84).  The kernel returns a
 * negative errno on failure; syscall() turns that into -1 + errno and
 * leaves a success value (the proc_list count) unchanged.
 */
int kill(int pid, int sig)
{
    return (int)syscall(83, (uintptr_t)pid, (uintptr_t)sig, 0);
}

int proc_list(struct mupix_proc_info *buf, int max)
{
    return (int)syscall(84, (uintptr_t)buf, (uintptr_t)max, 0);
}

/*
 * Service namespace (85..87).  Servers publish their endpoint under a name;
 * clients resolve it.  See kernel/include/kernel/service.h.
 */
int object_publish(int fd, const char *name)
{
    return (int)syscall(85, (uintptr_t)fd, (uintptr_t)name, 0);
}

int object_unpublish(const char *name)
{
    return (int)syscall(86, (uintptr_t)name, 0, 0);
}

int service_open(const char *name, unsigned int access)
{
    return (int)syscall(87, (uintptr_t)name, (uintptr_t)access, 0);
}

int getuid(void)
{
    return syscall(23, 0, 0, 0);
}

int getgid(void)
{
    return syscall(24, 0, 0, 0);
}

int setuid(int uid)
{
    return syscall(25, (uintptr_t)uid, 0, 0);
}

int setgid(int gid)
{
    return syscall(26, (uintptr_t)gid, 0, 0);
}

int shutdown(void)
{
    return syscall(27, 0, 0, 0);
}

int endpoint_create(void)
{
    return syscall(28, 0, 0, 0);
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
    return syscall(42, (uintptr_t)fd, (uintptr_t)offset, (uintptr_t)whence);
}

int fstat(int fd, struct mupix_stat *st)
{
    return syscall(43, (uintptr_t)fd, (uintptr_t)st, 0);
}

int dup(int fd)
{
    return syscall(44, (uintptr_t)fd, 0, 0);
}

int dup2(int oldfd, int newfd)
{
    return syscall(45, (uintptr_t)oldfd, (uintptr_t)newfd, 0);
}

int dup3(int oldfd, int newfd, int flags)
{
    return syscall(46, (uintptr_t)oldfd, (uintptr_t)newfd,
                   (uintptr_t)flags);
}

int pipe2(int fds[2], int flags)
{
    return syscall(47, (uintptr_t)fds, (uintptr_t)flags, 0);
}

int getdents64(int fd, void *buf, int len)
{
    return syscall(48, (uintptr_t)fd, (uintptr_t)buf, (uintptr_t)len);
}

int fcntl(int fd, int cmd, int arg)
{
    return syscall(49, (uintptr_t)fd, (uintptr_t)cmd, (uintptr_t)arg);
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
