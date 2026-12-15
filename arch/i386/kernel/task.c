#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <arch/gdt.h>
#include <string.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <kernel/elf.h>
#include <arch/vga.h>
#include <stdlib.h>
#include <kernel/console.h>
#include <kernel/panic.h>
#include <arch/paging.h>


/**
 * Architecture-Specific Task Management (i386)
 *
 * This module handles low-level task creation, bootstrapping, and
 * context switching assembly. Scheduling policy is delegated to
 * kernel/mm/sched.c.
 */

/* PID allocation is now centralized in sched.c (next_pid starts at 1).
 * This static is kept for compatibility but should not be used for new allocations.
 * User tasks will receive PIDs from the shared scheduler counter. */
static uint32_t next_pid = 100; // Legacy: user tasks historically started from 100

/**
 * task_init - Bootstrap tasking
 *
 * Legacy function, now a thin wrapper for scheduler initialization.
 */
void task_init()
{
    // The actual initialization is now handled in arch_init calling sched_init
}

/**
 * task_get_current - Retrieve currently running task
 */
task_t *task_get_current()
{
    return (task_t *)sched_get_current();
}

/**
 * task_create - Create a new kernel-mode task
 * @entry: Function to start execution at
 */
void task_create(void (*entry)(void))
{
    sched_task_t *new_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    memset(new_task, 0, sizeof(sched_task_t));

    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    new_task->pid = sched_alloc_pid();
    new_task->stack_base = (uint32_t)stack_mem;
    new_task->time_slice = 10;

    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    // Initial context for switch_to_task
    *(--stk) = (uint32_t)task_bootstrap; // Return address for first switch
    *(--stk) = 0;                        // EBP
    *(--stk) = 0;                        // EBX
    *(--stk) = 0;                        // ESI
    *(--stk) = 0;                        // EDI

    new_task->esp = (uint32_t)stk;
    new_task->entry = entry;

    sched_add_task(new_task);
}

/**
 * task_bootstrap - First function executed by a new task
 */
void task_bootstrap()
{
    asm volatile("sti");
    sched_task_t *curr = sched_get_current();
    if (curr->user_regs)
    {
        struct regs *r = curr->user_regs;
        asm volatile(
            "mov $0x23, %%ax \n"
            "mov %%ax, %%ds \n"
            "mov %%ax, %%es \n"
            "mov %%ax, %%fs \n"
            "mov %%ax, %%gs \n"
            "push $0x23 \n"
            "push %1 \n"
            "push %2 \n"
            "push $0x1B \n"
            "push %3 \n"
            "iret \n"
            : : "r"(r), "r"(r->useresp), "r"(r->eflags), "r"(r->eip)
            : "eax");
        return;
    }

    if (curr->entry)
    {
        curr->entry();
    }
    else
    {
        task_exit(0);
    }
}

/**
 * task_yield - Voluntarily give up the CPU
 */
void task_yield()
{
    sched_schedule();
}

/**
 * task_exit - Current task completion
 */
void task_exit(int status)
{
    sched_exit(status);
}

/**
 * enter_user_mode - Transition to Ring 3
 * @entry_point: User-mode address to start execution
 */
void enter_user_mode(void (*entry_point)(void))
{
    void *ks = kmalloc(4096);
    const uint32_t kernel_stack_top = (uint32_t)ks + 4096;
    tss_set_stack(kernel_stack_top);

    // Map user stack: 4 pages = 16KB at 0xBFFFC000–0xBFFFFFFF
    for (int i = 0; i < 4; i++) {
        const uint32_t phys = pmm_alloc();
        map_page(0xBFFFC000 + i * 4096, phys,
                 PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER);
    }
    uint32_t user_stack_top = 0xBFFFFFF8;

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
/**
 * task_fork - Create a child process from current one
 * @parent_regs: Parent's saved registers from syscall
 * Returns: Child PID to parent, 0 to child, -1 on error
 */
int task_fork(struct regs *parent_regs)
{
    sched_task_t *parent = sched_get_current();
    if (!parent)
        return -1;

    // Allocate new task structure
    sched_task_t *child = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!child)
        return -1;
    memset(child, 0, sizeof(sched_task_t));

    // Copy parent task data
    child->pid = sched_alloc_pid();
    child->parent_pid = parent->pid;
    child->priority = parent->priority;
    child->time_slice = parent->time_slice;
    child->run_time = 0;
    child->state = TASK_READY;
    child->entry = NULL; // User task, not kernel thread

    // Allocate kernel stack for child
    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    if (!stack_mem)
    {
        kfree(child);
        return -1;
    }
    child->stack_base = (uint32_t)stack_mem;

    // CRITICAL FIX: Set kernel stack top for this task
    child->stack_base = (uint32_t)stack_mem + 4096;

    struct regs *child_regs = (struct regs *)kmalloc(sizeof(struct regs));
    if (!child_regs)
    {
        kfree(stack_mem);
        kfree(child);
        return -1;
    }
    memcpy(child_regs, parent_regs, sizeof(struct regs));
    child_regs->eax = 0; // Child returns 0 from fork

    child->user_regs = child_regs;

    // Build a switch_to_task-compatible frame so the child starts at task_bootstrap
    uint32_t *stk = (uint32_t *)(stack_mem + 4096);
    *(--stk) = (uint32_t)task_bootstrap;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;

    child->esp = (uint32_t)stk;
    child->kernel_stack_top = (uint32_t)stack_mem + 4096;

    // Add to scheduler
    sched_add_task(child);

    // Parent returns child PID
    return child->pid;
}

/**
 * task_execve - Replace current process with a new program
 * @path: Path to ELF executable
 * @argv: Argument vector
 * @envp: Environment vector
 * Returns: -1 on error, doesn't return on success
 */
int task_execve(const char *path, char *const argv[], char *const envp[])
{
    sched_task_t *current = sched_get_current();
    if (!current)
        return -1;

    // Load the ELF binary
    // elf_load should set up user mode and jump
    size_t size;
    void *elf_data = mupixfs_load_file(path, &size);

    if (!elf_data)
    {
        console_puts("Program not found in MUPIXFS"); console_putc('\n');
        while (1)
            task_yield();
    }

    void (*entry_point)(void);
    if (elf_load(elf_data, &entry_point) < 0)
    {
        console_puts("Failed to load program ELF"); console_putc('\n');
        while (1)
            task_yield();
    }

    enter_user_mode(entry_point);

    return -1;
}