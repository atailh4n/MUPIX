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
#include <kernel/elf.h>
#include <kernel/panic.h>

/**
 * Architecture-Specific Task Management (i386)
 *
 * This module handles low-level task creation, bootstrapping, and
 * context switching assembly. Scheduling policy is delegated to
 * kernel/mm/sched.c.
 */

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
 * task_fork - Create a copy of the current process
 * @r: Pointer to the register state on the current stack (from syscall)
 * 
 * Forking on i386 involves:
 * 1. Allocating a new task descriptor and kernel stack.
 * 2. Copying the parent's kernel stack to the child.
 * 3. Adjusting the child's context so it returns to the syscall exit path.
 * 4. Setting the return value (EAX) to 0 in the child's stack.
 * 5. Adding the new task to the scheduler's rotation.
 */
extern void isr_syscall_exit(void);

int task_fork(struct regs *r) {
    asm volatile("cli");
    sched_task_t *parent = sched_get_current();
    sched_task_t *child = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!child) return -1;
    
    memcpy(child, parent, sizeof(sched_task_t));

    child->pid = sched_get_next_pid();
    child->parent_pid = parent->pid;
    child->run_time = 0;

    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    if (!stack_mem) {
        kfree(child);
        return -1;
    }
    child->stack_base = (uint32_t)stack_mem;

    // Copy the entire 4KB stack
    memcpy(stack_mem, (void *)parent->stack_base, 4096);

    // Calculate where 'r' is on the child's stack
    uint32_t regs_offset = (uint32_t)r - parent->stack_base;
    struct regs *child_regs = (struct regs *)((uint32_t)stack_mem + regs_offset);
    child_regs->eax = 0; // Child returns 0
    
    // Set up child's stack so that switch_to_task will return to isr_syscall_exit
    // with ESP pointing to child_regs.
    uint32_t *child_stk = (uint32_t *)child_regs;
    *(--child_stk) = (uint32_t)isr_syscall_exit;
    *(--child_stk) = 0; // EBP
    *(--child_stk) = 0; // EBX
    *(--child_stk) = 0; // ESI
    *(--child_stk) = 0; // EDI
    
    child->esp = (uint32_t)child_stk;

    sched_add_task(child);

    asm volatile("sti");
    return child->pid;
}

/**
 * task_execve - Replace current process image
 */
int task_execve(const char *path, char *const argv[], char *const envp[]) {
    (void)argv; (void)envp;
    size_t size;
    void *elf_data = mupixfs_load_file(path, &size);
    if (!elf_data) return -1;

    void *entry_point;
    if (elf_load(elf_data, &entry_point) < 0) return -1;

    enter_user_mode((void (*)(void))entry_point);
    return 0;
}

/**
 * task_create - Create a new kernel-mode task
 * @entry: Function to start execution at
 */
void task_create(void (*entry)())
{
    sched_task_t *new_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    memset(new_task, 0, sizeof(sched_task_t));

    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    new_task->pid = sched_get_next_pid();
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
    if (curr->entry)
    {
        curr->entry();
    }
    task_exit(0);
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
    child->pid = next_pid++;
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

    // Copy parent's registers onto child's stack
    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    // Push fake return address for task_bootstrap
    *(--stk) = (uint32_t)task_bootstrap;

    // Push registers in same order as switch_to_task expects
    *(--stk) = 0; // EBP
    *(--stk) = 0; // EBX
    *(--stk) = 0; // ESI
    *(--stk) = 0; // EDI

    // Store the syscall registers to be restored when child runs
    struct regs *child_regs = (struct regs *)kmalloc(sizeof(struct regs));
    if (!child_regs)
    {
        kfree(stack_mem);
        kfree(child);
        return -1;
    }
    memcpy(child_regs, parent_regs, sizeof(struct regs));
    child_regs->eax = 0; // Child returns 0 from fork

    // Store child_regs at the bottom of stack
    *(struct regs **)(stack_mem) = child_regs;

    child->esp = (uint32_t)stk;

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
        kprint("Program not found in MUPIXFS", RED, 1);
        while (1)
            task_yield();
    }

    void (*entry_point)(void);
    if (elf_load(elf_data, &entry_point) < 0)
    {
        kprint("Failed to load program ELF", RED, 1);
        while (1)
            task_yield();
    }

    enter_user_mode(entry_point);

    return -1;
}