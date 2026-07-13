#ifndef TASK_H
#define TASK_H

#include <stdint.h>

typedef struct task
{
    uint32_t pid;
    uint32_t parent_pid;
    void (*entry)();
    uint32_t esp;
    uint32_t stack_base;
    uint32_t kernel_stack;
    uint32_t page_directory;
    int state;
    struct task *next;
} task_t;

void task_init();
void task_bootstrap(void);
void task_create(void (*entry)());
void task_yield();
void enter_user_mode(void (*entry)());
task_t *task_get_current();
void task_exit(int status);
struct regs;
int task_fork(struct regs *r);
int task_execve(const char *path, char *const argv[], char *const envp[]);

#endif
