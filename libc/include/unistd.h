// libc/include/unistd.h
#ifndef UNISTD_H
#define UNISTD_H

#include <stdint.h>

int fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
void exit(int status);
int getpid(void);
int sleep(int ticks);
int wait(int *status);
void gets(char *buf, int max);
/*
 * File descriptors are per-process object handles: non-sequential values
 * whose high 16 bits carry a slot generation.  Treat an fd as opaque:
 * test only fd < 0 for errors and pass the value back unchanged.
 */
int open(const char *path);
int read(int fd, void *buf, int n);
int write(int fd, const void *buf, int n);
int close(int fd);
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
int dmesg(char *buf, int n);
void ps(void);
void meminfo(void);
#endif
