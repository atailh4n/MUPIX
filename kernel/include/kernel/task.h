#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include <arch/idt.h>
#include <kernel/sched.h>

/* Unified task type: the scheduler's descriptor is the only one. */
typedef sched_task_t task_t;

void task_init(void);
void task_bootstrap(void);
void task_create(void (*entry)(void));
void task_yield(void);
void enter_user_mode(void (*entry_point)(void));
task_t *task_get_current(void);
void task_exit(int status);
int task_fork(struct regs *parent_regs);
int task_execve(const char *path, char *const argv[], char *const envp[]);

#endif
