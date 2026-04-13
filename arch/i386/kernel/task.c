#include <kernel/task.h>
#include <kernel/memorymgr.h>
#include <arch/gdt.h>
#include <kernel/kernel.h>

task_t *current_task = NULL;
static task_t kernel_task;
static task_t *task_to_reap = NULL;

extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

void task_exit();

void task_reap()
{
    if (task_to_reap)
    {
        if (task_to_reap->stack_base)
        {
            kfree((void *)task_to_reap->stack_base);
        }
        kfree(task_to_reap);
        task_to_reap = NULL;
    }
}

void task_init()
{
    uint32_t esp;
    asm volatile("mov %%esp, %0" : "=r"(esp));
    kernel_task.esp = esp;
    kernel_task.stack_base = 0;
    kernel_task.next = &kernel_task;
    current_task = &kernel_task;
}

void task_create(void (*entry)())
{
    task_t *new_task = (task_t *)kmalloc(sizeof(task_t));
    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);

    new_task->stack_base = (uint32_t)stack_mem;
    new_task->entry = entry;

    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    // FIX: Push in the reverse order of switch_to_task's pops!
    *(--stk) = (uint32_t)task_bootstrap; // EIP (popped by 'ret' instruction)
    *(--stk) = 0;                        // EBP (popped by 'pop ebp')
    *(--stk) = 0;                        // EBX (popped by 'pop ebx')
    *(--stk) = 0;                        // ESI (popped by 'pop esi')
    *(--stk) = 0;                        // EDI (popped by 'pop edi')

    new_task->esp = (uint32_t)stk;

    new_task->next = current_task->next;
    current_task->next = new_task;
}

void task_bootstrap()
{
    // FIX: The new task wakes up here after task_yield() called cli.
    // We must re-enable hardware interrupts before running the task payload!
    asm volatile("sti");

    current_task->entry();
    task_exit();
}

void task_exit()
{
    task_t *old = current_task;
    task_t *prev = current_task;

    // Unlink the task
    while (prev->next != current_task)
    {
        prev = prev->next;
        if (prev == old)
        {
            for (;;)
                ; // Failsafe
        }
    }

    prev->next = current_task->next;
    current_task = current_task->next;

    // Mark for safe cleanup
    task_to_reap = old;

    // Context switch
    // Note: The task we switch to will re-enable interrupts
    // when it resumes in task_yield()
    switch_to_task(&old->esp, current_task->esp);

    for (;;)
        ;
}

void task_yield()
{
    asm volatile("cli"); // CRITICAL: Disable hardware interrupts

    task_reap();

    task_t *old = current_task;
    current_task = current_task->next;

    if (old != current_task)
    {
        switch_to_task(&old->esp, current_task->esp);
    }

    asm volatile("sti"); // CRITICAL: Re-enable interrupts
}

void enter_user_mode(void (*entry)())
{
    void *user_stack = (void *)((uint8_t *)kmalloc(4096) + 4096);
    void *kernel_stack = (void *)((uint8_t *)kmalloc(4096) + 4096);
    tss_set_stack((uint32_t)kernel_stack);

    kprint("CS=0x1B DS=0x23 entering user mode", WHITE_COLOR, 1);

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
