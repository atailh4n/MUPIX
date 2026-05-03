#include <stdint.h>
#include <kernel/kernel.h>
#include <arch/vga.h>
#include <kernel/task.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <string.h>
#include <kernel/elf.h>

int copy_from_user(void *dest, const void *src, size_t n) {
    // For now, identity mapping. 
    // TODO: Implement proper user/kernel boundary checks when paging is more advanced.
    memcpy(dest, src, n);
    return 0;
}

// Using a table for syscalls as recommended
typedef void (*syscall_ptr)(struct regs *);

static void sys_print(struct regs *r) {
    kprint((char*)r->ebx, (uint8_t)r->ecx, 1);
    r->eax = 0;
}

static void sys_clear(struct regs *r) {
    clear_screen();
    r->eax = 0;
}

static void sys_yield(struct regs *r) {
    task_yield();
    r->eax = 0;
}

static void sys_fork(struct regs *r) {
    // task_fork removed in process management rewrite
    kprint("sys_fork: Not implemented", RED, 1);
    r->eax = -1;
}

static void sys_exit(struct regs *r) {
    task_exit(r->ebx);
    r->eax = 0;
}

static void sys_execve(struct regs *r) {
    // task_execve removed in process management rewrite
    (void)r;
    kprint("sys_execve: Not implemented", RED, 1);
    r->eax = -1;
}

static void sys_getpid(struct regs *r) {
    r->eax = task_get_current()->pid;
}

static syscall_ptr syscall_table[] = {
    NULL,           // 0
    sys_print,      // 1
    sys_clear,      // 2
    sys_yield,      // 3
    sys_fork,       // 4
    sys_exit,       // 5
    sys_execve,     // 6
    sys_getpid,     // 7
};

#define NUM_SYSCALLS (sizeof(syscall_table) / sizeof(syscall_ptr))

void syscall_handler(struct regs *r) {
    if (r->eax >= NUM_SYSCALLS || syscall_table[r->eax] == NULL) {
        kprint("Unknown syscall", RED, 1);
        r->eax = -1;
        return;
    }

    syscall_table[r->eax](r);
}
