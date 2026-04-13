#ifndef TASK_H
#define TASK_H

#include <stdint.h>

typedef struct task
{
    void (*entry)();
    uint32_t esp;
    uint32_t stack_base;
    struct task *next;
} task_t;

void task_init();
void task_bootstrap(void);
void task_create(void (*entry)());
void task_yield();
void enter_user_mode(void (*entry)());

#endif
