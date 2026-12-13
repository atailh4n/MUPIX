#include <stdint.h>
#include <stdlib.h>

uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c)
{
    uintptr_t ret;
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c)
        : "memory");
    return ret;
}