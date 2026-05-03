#include "kernel/sched.h"
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <string.h>

/**
 * SCHED Implementation - Round Robin Scheduler
 * 
 * This scheduler maintains a circular linked list of tasks. Each task is 
 * given a time slice (quantum). When the slice expires, or the task blocks,
 * the scheduler switches to the next READY task in the ring.
 */

static sched_task_t *current = NULL;
static sched_task_t *ready_queue = NULL;
static uint32_t next_pid = 1;

/* Assembly function defined in switch.asm */
extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

/**
 * sched_init - Bootstrap the scheduler
 * 
 * Creates a descriptor for the currently running flow of execution 
 * (the kernel main) so it can be managed as a task.
 */
void sched_init(void) {
    sched_task_t *kernel_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!kernel_task) panic("SCHED: Failed to allocate kernel task descriptor");
    
    memset(kernel_task, 0, sizeof(sched_task_t));
    
    kernel_task->pid = next_pid++;
    kernel_task->state = TASK_RUNNING;
    kernel_task->priority = 1;
    kernel_task->time_slice = 10;
    
    // Initial ESP will be saved by switch_to_task when we first switch away
    kernel_task->next = kernel_task; // Circular
    ready_queue = kernel_task;
    current = kernel_task;
}

/**
 * sched_schedule - Context switch to the next task
 * 
 * Picks the next task in the circular queue that is in the READY state.
 */
void sched_schedule(void) {
    if (!current) return;

    sched_task_t *old = current;
    
    // Look for the next task that is READY to run
    sched_task_t *next = current->next;
    while (next != current) {
        if (next->state == TASK_READY) {
            break;
        }
        next = next->next;
    }

    // If we found a different task that is ready
    if (next != current && next->state == TASK_READY) {
        if (old->state == TASK_RUNNING) {
            old->state = TASK_READY;
        }
        next->state = TASK_RUNNING;
        current = next;
        
        switch_to_task(&old->esp, current->esp);
    } else {
        // No other task is ready. If current is still runnable, keep going.
        if (current->state == TASK_RUNNING || current->state == TASK_READY) {
            current->state = TASK_RUNNING;
            current->time_slice = 10; // Refresh slice
        } else {
            // This happens if the current task is BLOCKED or ZOMBIE and 
            // no other task is READY. In a real OS, we'd switch to an IDLE task.
            panic("SCHED: No runnable tasks in queue!");
        }
    }
}

/**
 * sched_add_task - Insert a task into the rotation
 */
void sched_add_task(sched_task_t *task) {
    if (!task) return;
    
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
void sched_tick(void) {
    if (!current) return;

    current->run_time++;
    
    if (current->time_slice > 0) {
        current->time_slice--;
    }

    // Preempt if time slice exhausted
    if (current->time_slice == 0) {
        // Reset slice for when we eventually return to this task
        current->time_slice = 10; 
        sched_schedule();
    }
}

sched_task_t* sched_get_current(void) {
    return current;
}

uint32_t sched_get_next_pid(void) {
    return next_pid++;
}

/**
 * sched_exit - Current task completion
 */
void sched_exit(int status) {
    (void)status;
    current->state = TASK_ZOMBIE;
    
    // Immediately switch to another task
    sched_schedule();
    
    // If sched_schedule returns, it means there were no other tasks
    panic("SCHED: System idle after last task exit");
}
