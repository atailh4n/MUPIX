#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <kernel/console.h>
#include <kernel/object.h>
#include <arch/percpu.h>
#include <arch/task.h>
#include <string.h>

/*
 * riscv64 kernel-task support.
 *
 * This is the kernel-only subset of the i386 task.c: create a task,
 * bootstrap it on first switch, yield and exit, plus the on-demand
 * handle table the fd layer needs.  U-mode entry and user address spaces
 * live in user.c (R6a); nothing here touches a trap frame.
 */

void task_bootstrap(void)
{
    /* The switch that brought us here left the outgoing task unqueued. */
    sched_finish_switch();

    /* A brand-new task starts with interrupts disabled (the switch came
     * from a trap or from an irqsave section); enable them here. */
    asm volatile("csrs sstatus, %0"
                 :
                 : "r"((uintptr_t)2)
                 : "memory");

    sched_task_t *curr = sched_get_current();
    if (curr && curr->entry)
        curr->entry();

    task_exit(0);
}

void task_create(void (*entry)(void))
{
    sched_task_t *task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    uint8_t *stack = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    if (!task || !stack)
        panic("TASK: out of memory");

    memset(task, 0, sizeof(*task));
    task->pid = sched_alloc_pid();
    task->uid = 0;
    task->gid = 0;
    task->time_slice = 10;
    task->entry = entry;
    task->page_dir = 0; /* kernel address space */
    task->stack_base = (uintptr_t)stack;

    /*
     * The trap frame is TF_SIZE below kernel_stack_top, so the top must
     * be 16-byte aligned for the RISC-V ABI (kmalloc only guarantees
     * 4-byte alignment).  stack_base stays the original pointer for
     * kfree().
     */
    task->kernel_stack_top =
        ((uintptr_t)stack + TASK_KERNEL_STACK_SIZE) & ~(uintptr_t)15;

    /*
     * First-switch stack image, matching switch.S: 13 slots, ra last
     * (lowest address).  s0-s11 are zero, ra is task_bootstrap.
     */
    uintptr_t *stk = (uintptr_t *)task->kernel_stack_top;
    for (int i = 0; i < 12; i++)
        *(--stk) = 0;
    *(--stk) = (uintptr_t)task_bootstrap;

    task->esp = (uintptr_t)stk;
    sched_add_task(task);
}

void task_yield(void)
{
    sched_schedule();
}

void task_exit(int status)
{
    sched_exit(status);
}

task_t *task_get_current(void)
{
    return (task_t *)sched_get_current();
}

/*
 * fork()/execve() need a user-frame clone and an ELF64 loader, which the
 * riscv64 bring-up does not have yet (R6c).  The generic syscall table
 * still references both, so they fail cleanly instead of breaking the
 * link.  The demo user programs only use write/getpid/exit.
 */
int task_fork(struct regs *parent_regs)
{
    (void)parent_regs;
    return -1;
}

int task_execve(const char *path, char *const argv[], char *const envp[])
{
    (void)path;
    (void)argv;
    (void)envp;
    return -1;
}

/*
 * task_handle_table - Current task's object handle table, created on demand
 *
 * A task gets exactly one table for its lifetime; exec keeps it and only
 * reap destroys it.  The boot task allocates one lazily the first time
 * the fd layer runs (the boot VFS self-test), exactly like i386.
 */
struct object_handle_table *task_handle_table(void)
{
    sched_task_t *current = sched_get_current();
    if (!current)
        return NULL;

    if (!current->objects)
    {
        object_handle_table_t *table = kmalloc(sizeof(*table));
        if (!table)
            return NULL;
        object_handle_table_init(table);
        current->objects = table;
    }

    return current->objects;
}
