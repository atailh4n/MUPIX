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

/*
 * Five-argument form (i386 IPC send): the kernel ABI takes args in
 * ebx/ecx/edx/esi/edi, so the fourth and fifth words go in esi/edi.
 */
uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                   uintptr_t d, uintptr_t e)
{
    uintptr_t ret;
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e)
        : "memory");
    return ret;
}