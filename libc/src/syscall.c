#include <stdint.h>

void syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c) {
    asm volatile("int $0x80"
        : : "a"(num), "b"(a), "c"(b), "d"(c)
        : "memory");
}
