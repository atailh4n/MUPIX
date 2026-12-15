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
int open(const char *path);
int read(int fd, void *buf, int n);
int write(int fd, const void *buf, int n);
int close(int fd);
int dmesg(char *buf, int n);
void ps(void);
void meminfo(void);
#endif
