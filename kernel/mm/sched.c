#include "kernel/sched.h"
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <arch/vga.h>
#include <arch/paging.h>
#include <kernel/console.h>
#include <string.h>

#include "arch/gdt.h"

/**
 * SCHED Implementation - Round Robin Scheduler
 *
 * This scheduler maintains a circular linked list of tasks. Each task is
 * given a time slice (quantum). When the slice expires, or the task blocks,
 * the scheduler switches to the next READY task in the ring.
 */

static sched_task_t *current = NULL;
static sched_task_t *ready_queue = NULL;
static uint64_t system_ticks = 0;
static uint32_t next_pid = 1;

/* Assembly function defined in switch.asm */
extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

/**
 * sched_init - Bootstrap the scheduler
 *
 * Creates a descriptor for the currently running flow of execution
 * (the kernel main) so it can be managed as a task.
 */
void sched_init(void)
{
    sched_task_t *kernel_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!kernel_task)
        panic("SCHED: Failed to allocate kernel task descriptor");

    memset(kernel_task, 0, sizeof(sched_task_t));

    kernel_task->pid = next_pid++;
    kernel_task->parent_pid = 0;
    kernel_task->uid = 0; /* kernel tasks run as root */
    kernel_task->gid = 0;
    kernel_task->state = TASK_RUNNING;
    kernel_task->priority = 1;
    kernel_task->time_slice = 10;
    kernel_task->page_dir = 0; // The boot task runs in the kernel address space

    // Initial ESP will be saved by switch_to_task when we first switch away
    kernel_task->next = kernel_task; // Circular
    ready_queue = kernel_task;
    current = kernel_task;

    console_puts("[OK] sched init"); console_putc('\n');
}

/**
 * sched_schedule - Context switch to the next task
 *
 * Picks the next task in the circular queue that is in the READY state.
 */
void sched_schedule(void)
{
    if (!current)
        return;

    sched_task_t *old = current;

    // Find next ready task
    sched_task_t *next = current->next;
    while (next != current)
    {
        if (next->state == TASK_READY)
            break;
        next = next->next;
    }

    if (next != current && next->state == TASK_READY)
    {
        if (old->state == TASK_RUNNING)
            old->state = TASK_READY;
        next->state = TASK_RUNNING;

        if (next->kernel_stack_top)
        {
            tss_set_stack(next->kernel_stack_top);
        }

        /*
         * Every space maps the kernel half, so the CR3 switch is safe
         * before the stack switch.  It also flushes the TLB.
         */
        paging_switch(next->page_dir);

        current = next;
        switch_to_task(&old->esp, current->esp);
    }
    else
    {
        // Keep running current task
        if (current->state == TASK_RUNNING || current->state == TASK_READY)
        {
            current->state = TASK_RUNNING;
        }
        else
        {
            panic("SCHED: No runnable tasks!");
        }
    }
}

/**
 * sched_add_task - Insert a task into the rotation
 */
void sched_add_task(sched_task_t *task)
{
    if (!task)
        return;

    task->state = TASK_READY;

    // Insert after current task in the circular list
    task->next = current->next;
    current->next = task;
}

/**
 * sched_tick - Periodic timer interrupt handler
 *
 * Drives preemption by tracking time slices.
 */
void sched_tick(void)
{
    if (!current)
        return;

    current->run_time++;
    system_ticks++;

    // Wake up sleeping tasks
    sched_task_t *node = ready_queue;
    if (node)
    {
        sched_task_t *start = node;
        do
        {
            if (node->state == TASK_BLOCKED && system_ticks >= node->wake_tick)
                node->state = TASK_READY;
            node = node->next;
        } while (node && node != start);
    }

    if (current->time_slice > 0)
    {
        current->time_slice--;
    }

    if (current->time_slice == 0)
    {
        current->time_slice = 10;
        sched_schedule();
    }
}

int sched_wait_child(int *status)
{
    sched_task_t *cur = current;
    if (!cur)
        return -1;

    sched_task_t *prev = current;
    sched_task_t *node = current->next;

    do
    {
        if (node != current && node->parent_pid == cur->pid &&
            (node->state == TASK_ZOMBIE || node->has_exited))
        {
            /* Unlink */
            prev->next = node->next;

            if (status)
                *status = node->exit_status;
            int pid = node->pid;

            /*
             * Reap.  The zombie can no longer run, so its address space
             * (and every user frame in it) can go now.  Kernel tasks have
             * page_dir == 0, for which paging_destroy_dir() is a no-op.
             */
            paging_destroy_dir(node->page_dir);
            kfree((void *)(uintptr_t)node->stack_base);
            kfree(node->user_regs);

            /*
             * The zombie kept its handle table alive until now: close
             * every handle (dropping the objects' references) and free
             * the table itself.
             */
            if (node->objects)
            {
                object_handle_table_destroy(node->objects);
                kfree(node->objects);
            }

            kfree(node);

            return pid;
        }
        prev = node;
        node = node->next;
    } while (node != current);

    /* No ready zombie. If any child exists, yield and let it run; else -1. */
    int has_child = 0;
    node = current->next;
    do
    {
        if (node != current && node->parent_pid == cur->pid)
        {
            has_child = 1;
            break;
        }
        node = node->next;
    } while (node != current);

    if (!has_child)
        return -1;

    sched_schedule();
    return -2;
}

void sched_sleep(uint32_t ticks)
{
    if (!current)
        return;
    current->wake_tick = (uint32_t)(system_ticks + ticks);
    current->state = TASK_BLOCKED;
    sched_schedule();
}

uint64_t sched_get_ticks(void)
{
    return system_ticks;
}

sched_task_t *sched_get_current(void)
{
    return current;
}

/**
 * sched_exit - Current task completion
 */
void sched_exit(int status)
{
    current->exit_status = status;
    current->has_exited = 1;
    current->state = TASK_ZOMBIE;

    // Immediately switch to another task
    sched_schedule();

    // If sched_schedule returns, it means there were no other tasks
    panic("SCHED: System idle after last task exit");
}

uint32_t sched_alloc_pid(void)
{
    return next_pid++;
}

void sched_dump(void)
{
    extern void console_puts(const char *);
    extern void console_put_hex(uint32_t);
    sched_task_t *node = ready_queue;
    if (!node)
    {
        console_puts("no tasks\n");
        return;
    }
    sched_task_t *start = node;
    console_puts("PID  STATE\n");
    do
    {
        console_puts("0x"); console_put_hex(node->pid); console_puts(" ");
        switch (node->state)
        {
            case TASK_RUNNING: console_puts("RUNNING"); break;
            case TASK_READY: console_puts("READY"); break;
            case TASK_BLOCKED: console_puts("SLEEP"); break;
            case TASK_ZOMBIE: console_puts("ZOMBIE"); break;
        }
        console_puts("\n");
        node = node->next;
    } while (node && node != start);
}
