// libc/include/unistd.h
#ifndef UNISTD_H
#define UNISTD_H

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
int dmesg(char *buf, int n);
void ps(void);
void meminfo(void);
#endif
