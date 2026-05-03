#include <stdint.h>
#include <stdlib.h>

uint32_t syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c)
{
    int ret;
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c)
        : "memory");
    return ret;
}