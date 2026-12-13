#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include <kernel/sched.h>
#include <kernel/auxv.h>

/* Saved user register set; defined by the arch (arch/idt.h on i386). */
struct regs;

/* Unified task type: the scheduler's descriptor is the only one. */
typedef sched_task_t task_t;

struct object_handle_table;

/*
 * task_handle_table - Get the current task's handle table, creating it
 * if the task has none yet.  NULL for the boot task or on OOM.  An
 * existing table is never replaced (exec keeps its descriptors).
 */
struct object_handle_table *task_handle_table(void);

void task_init(void);
void task_bootstrap(void);
void task_create(void (*entry)(void));
void task_yield(void);
void enter_user_mode(void (*entry_point)(void), uintptr_t image_end,
                     const char *path, char *const argv[], int argc,
                     char *const envp[], int envc, const auxv_image_t *aux);
task_t *task_get_current(void);
void task_exit(int status);
int task_fork(struct regs *parent_regs);
int task_execve(const char *path, char *const argv[], char *const envp[]);

#endif
