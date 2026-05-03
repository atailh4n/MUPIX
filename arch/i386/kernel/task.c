#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/kmalloc.h>
#include <arch/gdt.h>
#include <kernel/kernel.h>
#include <string.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <kernel/elf.h>
#include <arch/vga.h>
#include <stdlib.h>

/**
 * Architecture-Specific Task Management (i386)
 * 
 * This module handles low-level task creation, bootstrapping, and 
 * context switching assembly. Scheduling policy is delegated to 
 * kernel/mm/sched.c.
 */

static uint32_t next_pid = 100; // User tasks start from 100

/**
 * task_init - Bootstrap tasking
 * 
 * Legacy function, now a thin wrapper for scheduler initialization.
 */
void task_init() {
    // The actual initialization is now handled in arch_init calling sched_init
}

/**
 * task_get_current - Retrieve currently running task
 */
task_t *task_get_current() {
    return (task_t *)sched_get_current();
}

/**
 * task_create - Create a new kernel-mode task
 * @entry: Function to start execution at
 */
void task_create(void (*entry)()) {
    sched_task_t *new_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    memset(new_task, 0, sizeof(sched_task_t));

    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    new_task->pid = next_pid++;
    new_task->stack_base = (uint32_t)stack_mem;
    new_task->time_slice = 10;
    
    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    // Initial context for switch_to_task
    *(--stk) = (uint32_t)task_bootstrap; // Return address for first switch
    *(--stk) = 0; // EBP
    *(--stk) = 0; // EBX
    *(--stk) = 0; // ESI
    *(--stk) = 0; // EDI

    new_task->esp = (uint32_t)stk;
    new_task->entry = entry;

    sched_add_task(new_task);
}

/**
 * task_bootstrap - First function executed by a new task
 */
void task_bootstrap() {
    asm volatile("sti");
    sched_task_t *curr = sched_get_current();
    if (curr->entry) {
        curr->entry();
    }
    task_exit(0);
}

/**
 * task_yield - Voluntarily give up the CPU
 */
void task_yield() {
    sched_schedule();
}

/**
 * task_exit - Current task completion
 */
void task_exit(int status) {
    sched_exit(status);
}

/**
 * enter_user_mode - Transition to Ring 3
 * @entry_point: User-mode address to start execution
 */
void enter_user_mode(void (*entry_point)(void)) {
    // Set up kernel stack for interrupts while in user mode
    void *ks = kmalloc(4096); 
    uint32_t kernel_stack_top = (uint32_t)ks + 4096;
    tss_set_stack(kernel_stack_top);
    
    // Map a user stack at the top of memory
    // In a real OS, this would be managed by the VM subsystem
    extern uint32_t frame_alloc(void);
    uint32_t phys = frame_alloc();
    extern void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);
    map_page(0xBFFFF000, phys, PAGE_PRESENT | PAGE_RW | PAGE_USER);
    uint32_t user_stack_top = 0xBFFFF000 + 4096;

    // Use IRET to "return" into user mode
    asm volatile(
        "mov $0x23, %%ax \n"
        "mov %%ax, %%ds  \n"
        "mov %%ax, %%es  \n"
        "mov %%ax, %%fs  \n"
        "mov %%ax, %%gs  \n"
        "push $0x23      \n"
        "push %1         \n"
        "pushf           \n"
        "pop %%eax       \n"
        "or $0x200, %%eax\n"
        "push %%eax      \n"
        "push $0x1B      \n"
        "push %0         \n"
        "iret            \n"
        : : "r"(entry_point), "r"(user_stack_top) : "eax");
}
