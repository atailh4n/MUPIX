// libc/include/unistd.h
#ifndef _UNISTD_H
#define _UNISTD_H

int fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
void exit(int status);
int getpid(void);
int sleep(int ticks);
int wait(int *status);
void gets(char *buf, int max);
#endif