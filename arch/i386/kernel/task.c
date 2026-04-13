#include <kernel/task.h>
#include <kernel/memorymgr.h>
#include <arch/gdt.h>
#include <kernel/kernel.h>

task_t *current_task = NULL;
static task_t kernel_task;

extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

void task_exit(); // forward decl

void task_init()
{
    kernel_task.esp = 0;
    kernel_task.next = &kernel_task;
    current_task = &kernel_task;
}

void task_create(void (*entry)())
{
    task_t *new_task = (task_t *)kmalloc(sizeof(task_t));
    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    *(--stk) = (uint32_t)task_exit; // THE SAFETY NET: If entry returns, it hits task_exit
    *(--stk) = (uint32_t)entry;     // The actual task code
    *(--stk) = 0;                   // EBP
    *(--stk) = 0;                   // EBX
    *(--stk) = 0;                   // ESI
    *(--stk) = 0;                   // EDI

    new_task->esp = (uint32_t)stk;
    new_task->next = current_task->next;
    current_task->next = new_task;
}

void task_exit()
{
    task_t *dying = current_task;

    // 1. Remove from list and find the survivor FIRST
    task_t *prev = dying;
    while (prev->next != dying)
        prev = prev->next;
    prev->next = dying->next;

    task_t *next_to_run = dying->next;
    uint32_t next_esp = next_to_run->esp;

    // 2. Update global state
    current_task = next_to_run;

    // 3. DO NOT kfree(dying) here yet!
    // If you free it now, you might corrupt the stack you are currently on.

    // 4. Final Jump
    asm volatile(
        "mov %0, %%esp      \n"
        "pop %%edi           \n"
        "pop %%esi           \n"
        "pop %%ebx           \n"
        "pop %%ebp           \n"
        "ret                 \n"
        : : "r"(next_esp));

    kfree(dying);
}

void task_yield()
{
    task_t *old = current_task;
    current_task = current_task->next;
    if (old != current_task)
        switch_to_task(&old->esp, current_task->esp);
}

void enter_user_mode(void (*entry)())
{
    void *user_stack = (void *)((uint8_t *)kmalloc(4096) + 4096);
    void *kernel_stack = (void *)((uint8_t *)kmalloc(4096) + 4096);
    tss_set_stack((uint32_t)kernel_stack);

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
        : : "r"(entry), "r"(user_stack) : "eax");
}