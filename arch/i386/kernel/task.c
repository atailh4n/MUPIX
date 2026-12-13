#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <arch/fpu.h>
#include <arch/task.h>
#include <arch/gdt.h>
#include <string.h>
#include <arch/idt.h>
#include <kernel/fd.h>
#include <kernel/fs.h>
#include <kernel/object.h>
#include <kernel/user_vm.h>
#include <kernel/vma.h>
#include <arch/elf32.h>
#include <kernel/shmem.h>
#include <kernel/aslr.h>
#include <arch/vga.h>
#include <stdlib.h>
#include <kernel/console.h>
#include <kernel/panic.h>
#include <arch/paging.h>


/**
 * Architecture-Specific Task Management (i386)
 *
 * This module handles low-level task creation, bootstrapping, and
 * context switching assembly. Scheduling policy is delegated to
 * kernel/mm/sched.c.
 */

/**
 * task_init - Bootstrap tasking
 *
 * Legacy function, now a thin wrapper for scheduler initialization.
 */
void task_init()
{
    // The actual initialization is now handled in arch_init calling sched_init
}

/**
 * task_get_current - Retrieve currently running task
 */
task_t *task_get_current()
{
    return (task_t *)sched_get_current();
}

/**
 * task_handle_table - Current task's object handle table, created on demand
 *
 * A user task gets exactly one table for its lifetime.  exec keeps it;
 * only reap destroys it.  Kernel-only tasks (and the boot task) never
 * call this, so their objects pointer stays NULL.
 */
struct object_handle_table *task_handle_table(void)
{
    sched_task_t *current = sched_get_current();
    if (!current)
        return NULL;

    if (!current->objects)
    {
        object_handle_table_t *table = kmalloc(sizeof(*table));
        if (!table)
            return NULL;
        object_handle_table_init(table);
        current->objects = table;
    }

    return current->objects;
}

/**
 * task_create - Create a new kernel-mode task
 * @entry: Function to start execution at
 */
void task_create(void (*entry)(void))
{
    sched_task_t *new_task = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    memset(new_task, 0, sizeof(sched_task_t));

    uint8_t *stack_mem = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    new_task->pid = sched_alloc_pid();
    new_task->uid = 0; /* kernel tasks run as root */
    new_task->gid = 0;
    strcpy(new_task->cwd, "/");
    new_task->stack_base = (uintptr_t)stack_mem;
    new_task->kernel_stack_top = (uintptr_t)stack_mem + TASK_KERNEL_STACK_SIZE;
    new_task->time_slice = 10;
    new_task->page_dir = 0; // Kernel task: the kernel address space

    uint32_t *stk = (uint32_t *)(stack_mem + TASK_KERNEL_STACK_SIZE);

    // Initial context for switch_to_task
    *(--stk) = (uint32_t)task_bootstrap; // Return address for first switch
    *(--stk) = 0;                        // EBP
    *(--stk) = 0;                        // EBX
    *(--stk) = 0;                        // ESI
    *(--stk) = 0;                        // EDI

    new_task->esp = (uintptr_t)stk;
    new_task->entry = entry;

    sched_add_task(new_task);
}

/*
 * Stack image consumed by popad + iret: pusha order (edi first) followed
 * by the frame the CPU pushes on an interrupt from ring 3.
 */
struct user_entry_frame
{
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t eip, cs, eflags, useresp, ss;
} __attribute__((packed));

/**
 * enter_user_from_regs - Resume a forked child in ring 3
 * @r: Saved register state copied from the parent's syscall
 *
 * Unlike task_bootstrap's plain iret, this restores the whole general
 * register set through popad, exactly like a normal syscall return.
 * The child's EAX is 0 (fork's return value in the child); a stale
 * kernel register must never leak into the child's first instructions.
 */
static void __attribute__((noreturn)) enter_user_from_regs(struct regs *r)
{
    const struct user_entry_frame frame = {
        .edi = r->edi,
        .esi = r->esi,
        .ebp = r->ebp,
        .esp = 0, // Ignored by popad
        .ebx = r->ebx,
        .edx = r->edx,
        .ecx = r->ecx,
        .eax = 0, // fork() returns 0 in the child
        .eip = r->eip,
        .cs = 0x1B,
        .eflags = r->eflags,
        .useresp = r->useresp,
        .ss = 0x23,
    };

    asm volatile(
        "mov %0, %%esp \n"
        "mov $0x23, %%ax \n"
        "mov %%ax, %%ds \n"
        "mov %%ax, %%es \n"
        "mov %%ax, %%fs \n"
        "mov %%ax, %%gs \n"
        "popal \n"
        "iret \n"
        : : "r"(&frame) : "memory");
    __builtin_unreachable();
}

/**
 * task_bootstrap - First function executed by a new task
 */
void task_bootstrap()
{
    /*
     * The switch that brought us here left the outgoing task unqueued
     * (it was still executing).  Finish it now, before enabling
     * interrupts, exactly like a resumed context does after
     * switch_to_task().
     */
    sched_finish_switch();
    asm volatile("sti");

    sched_task_t *curr = sched_get_current();
    if (curr->user_regs)
    {
        enter_user_from_regs(curr->user_regs);
    }

    if (curr->entry)
    {
        curr->entry();
    }
    else
    {
        task_exit(0);
    }
}

/**
 * task_yield - Voluntarily give up the CPU
 */
void task_yield()
{
    sched_schedule();
}

/**
 * task_exit - Current task completion
 */
void task_exit(int status)
{
    sched_exit(status);
}

/**
 * enter_user_mode - Transition to Ring 3
 * @entry_point: User-mode address to start execution
 */
void enter_user_mode(void (*entry_point)(void), uintptr_t image_end)
{
    /*
     * The first user process gets its handle table here; exec calls this
     * again but task_handle_table() never replaces an existing table.
     * fds 0/1/2 are console objects (installed only when missing).
     */
    task_handle_table();
    fd_install_console_std();

    void *ks = kmalloc(TASK_KERNEL_STACK_SIZE);
    const uintptr_t kernel_stack_top = (uintptr_t)ks + TASK_KERNEL_STACK_SIZE;

    /*
     * Keep the scheduler's view in sync first: if an interrupt lands
     * before the TSS register is updated, sched_schedule() will reload
     * TSS.esp0 from this field when the task is resumed.
     */
    sched_task_t *current = sched_get_current();
    if (current)
        current->kernel_stack_top = kernel_stack_top;
    tss_set_stack(kernel_stack_top);

    /*
     * User stack: 4 pages = 16KB, just below the user/kernel boundary.
     *
     * Stack ASLR-lite: shift the whole region DOWN by a random number of
     * pages (ASLR_STACK_PAGES slots).  Only the stack moves; the
     * executable image stays at its linked address (PIE is future
     * work).  The region remains far above any program segment and
     * below KERNEL_VIRT_BASE.
     */
    const uint32_t stack_offset = (uint32_t)aslr_stack_offset();
    const uint32_t stack_base = 0xBFFFC000u - stack_offset;

    for (int i = 0; i < 4; i++) {
        const uint32_t phys = pmm_alloc();
        if (!phys)
            panic("enter_user_mode: no memory for user stack");
        map_page(stack_base + i * 4096, phys,
                 PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER);
    }
    uint32_t user_stack_top = stack_base + 4 * 4096 - 8;

    /*
     * Now that both the image and the stack are mapped, define the
     * per-process regions: the brk heap above the image, the top-down
     * mmap area below the stack, and the stack's own VMA.  The old
     * image's VMAs were released by task_execve() before this call.
     */
    user_vm_setup(current, image_end, stack_base, 4);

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
/**
 * task_fork - Create a child process from current one
 * @parent_regs: Parent's saved registers from syscall
 * Returns: Child PID to parent, 0 to child, -1 on error
 */
int task_fork(struct regs *parent_regs)
{
    sched_task_t *parent = sched_get_current();
    if (!parent)
        return -1;

    // Allocate new task structure
    sched_task_t *child = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!child)
        return -1;
    memset(child, 0, sizeof(sched_task_t));

    // Copy parent task data
    child->pid = sched_alloc_pid();
    child->parent_pid = parent->pid;
    child->priority = parent->priority;
    child->time_slice = parent->time_slice;
    child->run_time = 0;
    child->state = TASK_READY;
    child->entry = NULL; // User task, not kernel thread

    /*
     * Credentials are inherited by fork and kept across exec; only
     * setuid/setgid change them.  The descriptor was zeroed above, so
     * copy them explicitly (a kernel parent is root).
     */
    child->uid = parent->uid;
    child->gid = parent->gid;
    /* The working directory is inherited by fork (exec keeps it too). */
    strcpy(child->cwd, parent->cwd);

    /*
     * Per-descriptor status bits belong to the inherited descriptors:
     * FD_CLOEXEC and O_NONBLOCK follow the handle into the child, exactly
     * like the handle table duplicated below.  fd_map is copied verbatim
     * because the handle values in the child table are identical.
     */
    memcpy(child->fd_map, parent->fd_map, sizeof(child->fd_map));
    child->fd_cloexec = parent->fd_cloexec;
    child->fd_nonblock = parent->fd_nonblock;

    /*
     * POSIX fork inherits the floating-point environment.  The parent can
     * still have live FP registers (TS clear) if it used FP since the
     * last switch, so materialise them before copying.
     */
    arch_fpu_sync(parent);
    fpu_state_copy(&child->fpu, &parent->fpu);

    /*
     * The child gets a private copy of the parent's user pages.  A parent
     * in the kernel address space (page_dir == 0) is cloned from the
     * kernel directory's user half.
     */
    child->page_dir = paging_clone_dir(parent->page_dir);
    if (child->page_dir == 0)
    {
        kfree(child);
        return -1;
    }

    /*
     * The address space was copied page by page, so the child's mapping
     * list must mirror the parent's (brk, mmap and stack regions).  Shared
     * memory nodes are not inherited (vma_clone skips them), exactly like
     * the old mapping list.
     */
    if (vma_clone(parent->vmas, &child->vmas) < 0)
    {
        vma_destroy_all(child->vmas);
        paging_destroy_dir(child->page_dir);
        kfree(child);
        return -1;
    }
    child->brk_start = parent->brk_start;
    child->brk_current = parent->brk_current;
    child->brk_limit = parent->brk_limit;
    child->mmap_hint = parent->mmap_hint;

    // Allocate kernel stack for child
    uint8_t *stack_mem = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    if (!stack_mem)
    {
        vma_destroy_all(child->vmas);
        paging_destroy_dir(child->page_dir);
        kfree(child);
        return -1;
    }
    child->stack_base = (uintptr_t)stack_mem;
    child->kernel_stack_top = (uintptr_t)stack_mem + TASK_KERNEL_STACK_SIZE;

    struct regs *child_regs = (struct regs *)kmalloc(sizeof(struct regs));
    if (!child_regs)
    {
        kfree(stack_mem);
        vma_destroy_all(child->vmas);
        paging_destroy_dir(child->page_dir);
        kfree(child);
        return -1;
    }
    memcpy(child_regs, parent_regs, sizeof(struct regs));
    child_regs->eax = 0; // Child returns 0 from fork

    child->user_regs = child_regs;

    /*
     * POSIX descriptor inheritance: the child gets a private table whose
     * handles reference the same objects (same file offsets) as the
     * parent's, each with its own slot.  Closing one side never closes
     * the other.  A parent without a table (kernel task) passes none on.
     */
    if (parent->objects)
    {
        object_handle_table_t *child_table = kmalloc(sizeof(*child_table));
        if (!child_table)
        {
            kfree(child_regs);
            kfree(stack_mem);
            vma_destroy_all(child->vmas);
            paging_destroy_dir(child->page_dir);
            kfree(child);
            return -1;
        }
        object_handle_table_init(child_table);

        if (object_handle_table_duplicate(parent->objects, child_table) != OBJ_OK)
        {
            /* Drops every handle copied so far. */
            object_handle_table_destroy(child_table);
            kfree(child_table);
            kfree(child_regs);
            kfree(stack_mem);
            vma_destroy_all(child->vmas);
            paging_destroy_dir(child->page_dir);
            kfree(child);
            return -1;
        }

        child->objects = child_table;
    }

    // Build a switch_to_task-compatible frame so the child starts at task_bootstrap
    uint32_t *stk = (uint32_t *)(stack_mem + TASK_KERNEL_STACK_SIZE);
    *(--stk) = (uint32_t)task_bootstrap;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;

    child->esp = (uintptr_t)stk;

    // Add to scheduler
    sched_add_task(child);

    // Parent returns child PID
    return child->pid;
}

/**
 * task_execve - Replace current process with a new program
 * @path: Path to ELF executable
 * @argv: Argument vector
 * @envp: Environment vector
 * Returns: -1 on error, doesn't return on success
 */
int task_execve(const char *path, char *const argv[], char *const envp[])
{
    (void)argv;
    (void)envp;

    sched_task_t *current = sched_get_current();
    if (!current)
        return -1;

    // Load the ELF binary
    size_t size;
    void *elf_data = mupixfs_load_file(path, &size);

    if (!elf_data)
    {
        console_puts("Program not found in MUPIXFS"); console_putc('\n');
        return -1;
    }

    /*
     * Build a brand-new address space and switch to it before loading:
     * elf_load() maps into whatever directory is current.  The old
     * directory stays alive until the new image is in place, and is
     * never freed while still loaded in CR3.
     */
    const phys_addr_t old_dir = current->page_dir;
    const phys_addr_t new_dir = paging_create_user_dir();
    if (new_dir == 0)
        return -1;

    /*
     * Publish the descriptor before the CR3 write: if a timer interrupt
     * lands in between, sched_schedule() reloads CR3 from page_dir when
     * this task is resumed, so the two can never stay out of sync.
     */
    current->page_dir = new_dir;
    paging_switch(new_dir);

    void (*entry_point)(void);
    uintptr_t image_end = 0;
    if (elf_load(elf_data, &entry_point, &image_end) < 0)
    {
        console_puts("Failed to load program ELF"); console_putc('\n');
        current->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        return -1;
    }

    /* The old image is unreachable now; release it (0 = kernel dir: no-op). */
    task_release_mappings(current, old_dir);
    paging_destroy_dir(old_dir);

    /* exec starts a new image with the default FP environment. */
    arch_fpu_exec(current);

    /*
     * exec closes every FD_CLOEXEC descriptor.  The handle table survives
     * exec, so this must run before the new image is entered (and it goes
     * through the normal close path, so pipe ends are accounted for).
     */
    fd_close_cloexec();

    enter_user_mode(entry_point, image_end);

    return -1;
}

/*
 * First user process (the riscv64 counterpart is init_task in its main.c).
 * init is a user process: give it a private address space before loading.
 * Its first exec replaces and frees this directory.
 */
void init_wrapper(void)
{
    const phys_addr_t init_dir = paging_create_user_dir();
    if (init_dir == 0)
    {
        console_puts("[ERR]: no memory for init address space"); console_putc('\n');
        while (1)
            task_yield();
    }
    task_get_current()->page_dir = init_dir;
    paging_switch(init_dir);

    size_t size;
    void *elf_data = mupixfs_load_file("init", &size);
    if (!elf_data)
    {
        console_puts("[ERR]: init not found in MUPIXFS"); console_putc('\n');
        console_put_hex((phys_addr_t)elf_data);
        while (1)
            task_yield();
    }

    void (*entry_point)(void);
    uintptr_t image_end = 0;

    if (elf_load(elf_data, &entry_point, &image_end) < 0)
    {
        console_puts("[ERR]: failed to load init ELF"); console_putc('\n');
        while (1)
            task_yield();
    }

    enter_user_mode(entry_point, image_end);
}

/* Boot hook called by kernel_main(): spawn init on the i386 kernel. */
void arch_start_init(void)
{
    task_create(init_wrapper);
}

/*
 * arch_fpu_sync - Materialise @t's live FP state into its save area
 *
 * A task that used FP has CR0.TS clear and its registers are live; a
 * switch would save them, but fork needs the up-to-date image even
 * though no switch happens in between.
 */
void arch_fpu_sync(sched_task_t *t)
{
    if (t && !(fpu_read_cr0() & CR0_TS))
    {
        fpu_fxsave(fpu_state_data(&t->fpu));
        t->fpu.valid = 1;
    }
}

/*
 * arch_fpu_exec - Reset the FP environment for a new image
 *
 * The saved area is dropped and the live x87/SSE state returns to the
 * architectural defaults.  TS may still be set (the task never used FP),
 * so clear it before touching the FP unit; the next switch re-arms it.
 */
void arch_fpu_exec(sched_task_t *t)
{
    if (t)
        fpu_state_reset(&t->fpu);

    fpu_clts();
    fpu_init_live();
}
