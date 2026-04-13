#include <kernel/task.h>
#include <kernel/memorymgr.h>
#include <arch/gdt.h>
#include <kernel/kernel.h>

task_t *current_task = NULL;
static task_t kernel_task; // Initial task

extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

static int tasking_initialized = 0;

void task_init() {
    if (tasking_initialized) return;
    kernel_task.esp = 0; // Will be set on first switch
    kernel_task.next = &kernel_task;
    current_task = &kernel_task;
    tasking_initialized = 1;
}

void task_create(void (*entry)()) {
    task_t *new_task = (task_t*)kmalloc(sizeof(task_t));
    uint32_t *stack = (uint32_t*)kmalloc(4096);
    uint32_t *stk = stack + 1024;

    *(--stk) = (uint32_t)entry; // EIP
    *(--stk) = 0; // EBP
    *(--stk) = 0; // EBX
    *(--stk) = 0; // ESI
    *(--stk) = 0; // EDI

    new_task->esp = (uint32_t)stk;
    new_task->next = current_task->next;
    current_task->next = new_task;
    
    kprint("Task created", GREEN, 1);
}

// Simple function to enter ring 3
void enter_user_mode(void (*entry)()) {
    // Set up kernel stack for when we return from user mode
    tss_set_stack((uint32_t)kmalloc(4096) + 4096);

    kprint("Switching to Ring 3...", YELLOW, 1);

    asm volatile(
        "mov $0x23, %%ax \n" // User data segment
        "mov %%ax, %%ds \n"
        "mov %%ax, %%es \n"
        "mov %%ax, %%fs \n"
        "mov %%ax, %%gs \n"
        "mov %%esp, %%eax \n"
        "push $0x23 \n" // SS
        "push %%eax \n" // ESP
        "pushf \n"
        "pop %%eax \n"
        "or $0x200, %%eax \n" // IF
        "push %%eax \n"
        "push $0x1B \n" // User code segment
        "push %0 \n"    // EIP
        "iret \n"
        : : "r"(entry) : "eax", "ax"
    );
}

void task_yield() {
    task_t *old = current_task;
    current_task = current_task->next;
    if (old != current_task) {
        switch_to_task(&old->esp, current_task->esp);
    }
}
