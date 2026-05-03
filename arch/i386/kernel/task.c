#include <kernel/task.h>
#include <kernel/memorymgr.h>
#include <arch/gdt.h>
#include <kernel/kernel.h>
#include <string.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <kernel/elf.h>
#include <arch/vga.h>
#include <stdlib.h>

static uint32_t next_pid = 1;

task_t *current_task = NULL;
static task_t kernel_task;
static task_t *task_to_reap = NULL;

extern void switch_to_task(uint32_t *old_esp, uint32_t new_esp);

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
    kernel_task.pid = next_pid++;
    kernel_task.parent_pid = 0;
    kernel_task.esp = esp;
    kernel_task.stack_base = (esp & ~0xFFF);
    kernel_task.next = &kernel_task;
    kernel_task.state = 1;
    kernel_task.page_directory = (uint32_t)kernel_page_dir;
    current_task = &kernel_task;
}

task_t *task_get_current()
{
    return current_task;
}

void task_create(void (*entry)())
{
    task_t *new_task = (task_t *)kmalloc(sizeof(task_t));
    memset(new_task, 0, sizeof(task_t));
    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);

    new_task->pid = next_pid++;
    new_task->stack_base = (uint32_t)stack_mem;
    new_task->entry = entry;
    new_task->state = 1;
    new_task->page_directory = (uint32_t)kernel_page_dir;

    uint32_t *stk = (uint32_t *)(stack_mem + 4096);

    *(--stk) = (uint32_t)task_bootstrap;
    *(--stk) = 0; // EBP
    *(--stk) = 0; // EBX
    *(--stk) = 0; // ESI
    *(--stk) = 0; // EDI

    new_task->esp = (uint32_t)stk;

    new_task->next = current_task->next;
    current_task->next = new_task;
}

void task_bootstrap()
{
    asm volatile("sti");
    current_task->entry();
    task_exit(0);
}

int task_fork(struct regs *r)
{
    asm volatile("cli");
    task_t *parent = current_task;
    task_t *child = (task_t *)kmalloc(sizeof(task_t));
    memcpy(child, parent, sizeof(task_t));

    child->pid = next_pid++;
    child->parent_pid = parent->pid;

    uint8_t *stack_mem = (uint8_t *)kmalloc(4096);
    child->stack_base = (uint32_t)stack_mem;

    memcpy(stack_mem, (void *)parent->stack_base, 4096);

    uint32_t stack_offset = (uint32_t)r - parent->stack_base;
    child->esp = (uint32_t)stack_mem + stack_offset;

    struct regs *child_regs = (struct regs *)child->esp;
    child_regs->eax = 0;

    child->next = parent->next;
    parent->next = child;

    asm volatile("sti");
    return child->pid;
}

void task_exit(int status)
{
    (void)status;
    task_t *old = current_task;
    task_t *prev = current_task;

    while (prev->next != current_task)
    {
        prev = prev->next;
    }

    if (prev == current_task)
    {
        kprint("Last task exited. System halt.", RED, 1);
        for (;;)
            ;
    }

    prev->next = current_task->next;
    current_task = current_task->next;

    task_to_reap = old;

    switch_to_task(&old->esp, current_task->esp);
    for (;;)
        ;
}

void task_yield()
{
    asm volatile("cli");
    task_reap();

    task_t *old = current_task;
    current_task = current_task->next;

    if (old != current_task)
    {
        switch_to_task(&old->esp, current_task->esp);
    }

    asm volatile("sti");
}

int task_execve(const char *path, char *const argv[], char *const envp[])
{
    kprint("execve: ", WHITE_COLOR, 0);
    (void)argv;
    (void)envp;
    size_t size;
    void *elf_data = mupixfs_load_file(path, &size);
    if (!elf_data)
    {
        kprint("execve: file not found", RED, 1);
        return -1;
    }

    void *entry_point;
    if (elf_load(elf_data, &entry_point) < 0)
    {
        kprint("execve: failed to load ELF", RED, 1);
        return -1;
    }

    enter_user_mode(entry_point);
    return 0;
}

#define PAGE_PRESENT 0x1
#define PAGE_RW 0x2
#define PAGE_USER 0x4

void enter_user_mode(void (*entry_point)(void))
{
    // evet real pointer yazdırdı
    kprint("entry: ", WHITE_COLOR, 0);
    kprint_hex(entry_point, WHITE_COLOR);
    // bozuluyor aşağıda
    void *ks = kmalloc(4096); // bu bozuyordur.
    uint32_t kernel_stack_top = (uint32_t)ks;
    tss_set_stack(kernel_stack_top);
    current_task->kernel_stack = kernel_stack_top;

    uint32_t phys = pmm_alloc_frame();
    map_page(0xBFFFF000, phys, PAGE_PRESENT | PAGE_RW | PAGE_USER);
    uint32_t user_stack_top = 0xBFFFF000 + 4096U;

    kprint("entry: ", WHITE_COLOR, 0);
    kprint_hex(entry_point, WHITE_COLOR);
    kprint("stack top: ", WHITE_COLOR, 0);
    kprint_hex(user_stack_top, WHITE_COLOR);
    kprint("tss esp0: ", WHITE_COLOR, 0);
    kprint_hex(kernel_stack_top, WHITE_COLOR);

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
        : : "r"(entry_point), "r"(user_stack_top) : "eax");
}