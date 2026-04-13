#include <stdint.h>
#include <kernel/kernel.h>
#include <arch/vga.h>
#include <kernel/task.h>

void syscall_dispatch(uint32_t eax, uint32_t ebx, uint32_t ecx, uint32_t edx) {
    (void)edx;
    switch (eax) {
        case 1: // print_string(char* str, color)
            kprint((char*)ebx, (uint8_t)ecx, 1);
            break;
        case 2: // clear_screen()
            clear_screen();
            break;
        case 3: // yield()
            task_yield();
            break;
        default:
            kprint("Unknown syscall", RED, 1);
            break;
    }
}
