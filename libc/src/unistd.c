#include <stdint.h>
#include "unistd.h"

extern uint32_t syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c);

int fork(void)
{
    return syscall(4, 0, 0, 0);
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return syscall(6, (uint32_t)path, (uint32_t)argv, (uint32_t)envp);
}

void exit(int status)
{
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
    return syscall(10, (uint32_t)status, 0, 0);
}

void gets(char *buf, const int max)
{
    int i = 0;
    while (i < max - 1)
    {
        char c;
        syscall(11, (uint32_t)&c, 1, 0);

        if (c == '\n' || c == '\r')
        {
            buf[i] = '\0';
            syscall(1, (uint32_t)"\n", 15, 0); // newline
            break;
        }
        else if (c == '\b' && i > 0)
        {
            i--;
            syscall(1, (uint32_t)"\b \b", 15, 0);
        }
        else if (c >= 32 && c <= 126)
        {
            buf[i++] = c;
            const char echo[2] = {c, '\0'};
            syscall(1, (uint32_t)echo, 15, 0);
        }
    }
    buf[i] = '\0';
}

int open(const char *path, int flags)
{
    return syscall(13, (uint32_t)path, (uint32_t)flags, 0);
}

int read(int fd, void *buf, int n)
{
    return syscall(14, (uint32_t)fd, (uint32_t)buf, (uint32_t)n);
}

int write(int fd, const void *buf, int n)
{
    return syscall(15, (uint32_t)fd, (uint32_t)buf, (uint32_t)n);
}

int close(int fd)
{
    return syscall(16, (uint32_t)fd, 0, 0);
}

int readdir(int fd, char *name, int cap)
{
    return syscall(19, (uint32_t)fd, (uint32_t)name, (uint32_t)cap);
}

int stat(const char *path, struct mupix_stat *st)
{
    return syscall(20, (uint32_t)path, (uint32_t)st, 0);
}

int unlink(const char *path)
{
    return syscall(21, (uint32_t)path, 0, 0);
}

int mkdir(const char *path)
{
    return syscall(22, (uint32_t)path, 0, 0);
}

int dmesg(char *buf, int n)
{
    return syscall(12, (uint32_t)buf, (uint32_t)n, 0);
}


void ps(void)
{
    syscall(17, 0, 0, 0);
}

void meminfo(void)
{
    syscall(18, 0, 0, 0);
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
    return syscall(25, (uint32_t)uid, 0, 0);
}

int setgid(int gid)
{
    return syscall(26, (uint32_t)gid, 0, 0);
}

int shutdown(void)
{
    return syscall(27, 0, 0, 0);
}
