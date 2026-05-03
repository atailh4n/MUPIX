#include <stdint.h>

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

int wait(int *status)
{
    return syscall(10, (uint32_t)status, 0, 0);
}

void gets(char *buf, int max)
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
            char echo[2] = {c, '\0'};
            syscall(1, (uint32_t)echo, 15, 0);
        }
    }
    buf[i] = '\0';
}