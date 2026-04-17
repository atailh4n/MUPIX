#include <stdint.h>
#include <kernel/kernel.h>
#include <arch/vga.h>
#include <kernel/task.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <string.h>
#include <kernel/elf.h>

int copy_from_user(void *dest, const void *src, size_t n) {
    // For now, since we have identity mapping and no separation, this is just memcpy.
    // In a real OS, we would check if src is in user space.
    memcpy(dest, src, n);
    return 0;
}

uint32_t syscall_handler(struct regs *r) {
    uint32_t eax = r->eax;
    uint32_t ebx = r->ebx;
    uint32_t ecx = r->ecx;
    uint32_t edx = r->edx;

    switch (eax) {
        case 1: // print_string(char* str, color)
            kprint((char*)ebx, (uint8_t)ecx, 1);
            return 0;
        case 2: // clear_screen()
            clear_screen();
            return 0;
        case 3: // yield()
            task_yield();
            return 0;
        case 4: // fork()
            return task_fork(r);
        case 5: // exit(status)
            task_exit(ebx);
            return 0;
        case 6: // execve(path, argv, envp)
            return task_execve((const char*)ebx, (char* const*)ecx, (char* const*)edx);
        case 7: // getpid()
            return task_get_current()->pid;
        default:
            kprint("Unknown syscall", RED, 1);
            return -1;
    }
}
