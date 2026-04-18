#include <stdint.h>
#include <stdlib.h>

uint32_t syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c) {
    uint32_t ret;
    asm volatile("int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c)
        : "memory");
    return ret;
}

int fork() {
    return (int)syscall(4, 0, 0, 0);
}

void exit(int status) {
    syscall(5, (uint32_t)status, 0, 0);
    while(1);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)syscall(6, (uint32_t)path, (uint32_t)argv, (uint32_t)envp);
}

int getpid() {
    return (int)syscall(7, 0, 0, 0);
}

void yield() {
    syscall(3, 0, 0, 0);
}

void print(const char *str) {
    syscall(1, (uint32_t)str, 7, 0); // 7 is light gray
}
