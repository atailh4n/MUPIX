#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <kernel/config.h>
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
#include <kernel/display.h>
#include <kernel/panic.h>
#include <kernel/errno.h>
#include <kernel/syscall.h>
#include <arch/paging.h>

/*
 * execve argument limits (i386).  They bound the copy out of the old
 * address space and therefore the initial user stack: MAX_VEC entries per
 * vector, each string at most MAX_STR bytes including the NUL, and the
 * string storage per vector bounded by ARG_BUF/ENV_BUF.  Worst case is
 * ~3.2 KiB, well inside the 16 KiB user stack.
 */
#define EXEC_MAX_VEC 16
#define EXEC_MAX_STR 256
#define EXEC_ARG_BUF 2048
#define EXEC_ENV_BUF 1024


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

/*
 * Copy a NULL-terminated user string vector into kernel memory.
 *
 * The pointer array and every string are validated with the generic
 * helpers while the OLD address space is still active (the caller runs
 * this before switching directories).  Each string is copied through a
 * bounded temporary so an over-long argument is rejected (-E2BIG)
 * instead of being silently truncated.  Returns the entry count, or
 * -EFAULT / -E2BIG.
 */
static int copy_user_vec(char *const vec[], char *kbuf, size_t kbuf_size,
                         char *kvec[], int max)
{
    char tmp[EXEC_MAX_STR + 1];
    int n = 0;

    if (!vec)
        return 0;

    for (;;)
    {
        char *ustr;
        int len;

        if (n >= max)
            return -E2BIG;
        if (copy_from_user(&ustr, &vec[n], sizeof(ustr)) < 0)
            return -EFAULT;
        if (!ustr)
            return n;

        len = strncpy_from_user(tmp, ustr, sizeof(tmp));
        if (len < 0)
            return -EFAULT;
        if (len > EXEC_MAX_STR)
            return -E2BIG;
        if ((size_t)len > kbuf_size)
            return -E2BIG;

        memcpy(kbuf, tmp, (size_t)len);
        kvec[n++] = kbuf;
        kbuf += len;
        kbuf_size -= (size_t)len;
    }
}

/*
 * Build the initial user stack, mirroring arch/riscv64/kernel/elf64.c:
 * the argv/envp strings, the executed path and the 16 random bytes sit at
 * the top, then the auxiliary vector, the envp and argv pointer arrays,
 * and argc at the lowest address:
 *
 *   high  +----------------------------+
 *         | strings (path, argv, envp) |
 *         +----------------------------+
 *         | 16 random bytes (AT_RANDOM)|
 *         +----------------------------+
 *         | auxv: {type, value} pairs, |
 *         |       AT_NULL last         |
 *         +----------------------------+
 *         | envp[envc-1] ... envp[0], 0 |
 *         +----------------------------+
 *         | argv[argc-1] ... argv[0], 0 |
 *         +----------------------------+
 *   low   | argc                       | <- esp, 16-byte aligned
 *         +----------------------------+
 *
 * The block is contiguous and in the conventional order argc, argv,
 * envp, auxv, so a runtime locates the vector by walking past the
 * NULL-terminated envp array (exactly what musl does).  Padding goes
 * between the random bytes and the auxv so argc lands on a 16-byte
 * boundary.  Returns the new esp, or 0 if the data does not fit
 * (impossible with the EXEC_* limits, but checked).
 */
static uintptr_t build_user_stack(uint32_t stack_top, uint32_t stack_base,
                                 char *const argv[], int argc,
                                 char *const envp[], int envc,
                                 const char *path, const auxv_image_t *img,
                                 uint32_t uid, uint32_t gid)
{
    uint32_t arg_ptrs[EXEC_MAX_VEC];
    uint32_t env_ptrs[EXEC_MAX_VEC];
    uint32_t auxv_bytes = AUXV_PAIRS * AUXV_PAIR_WORDS * 4;
    uint32_t sp = stack_top;
    uint32_t block;
    uint32_t pad;
    uint32_t path_va;
    uint32_t random_va;
    auxv_pair_t auxv[AUXV_PAIRS];
    uint8_t random[AUXV_RANDOM_BYTES];

    /* The executed path goes first: AT_EXECFN points at it. */
    {
        const uint32_t len = (uint32_t)strlen(path) + 1;

        sp -= len;
        if (sp < stack_base)
            return 0;
        memcpy((void *)sp, path, len);
        path_va = sp;
    }
    for (int i = argc - 1; i >= 0; i--)
    {
        const uint32_t len = (uint32_t)strlen(argv[i]) + 1;

        sp -= len;
        if (sp < stack_base)
            return 0;
        memcpy((void *)sp, argv[i], len);
        arg_ptrs[i] = sp;
    }
    for (int i = envc - 1; i >= 0; i--)
    {
        const uint32_t len = (uint32_t)strlen(envp[i]) + 1;

        sp -= len;
        if (sp < stack_base)
            return 0;
        memcpy((void *)sp, envp[i], len);
        env_ptrs[i] = sp;
    }

    /* AT_RANDOM: 16 CSPRNG bytes, 4-byte aligned (i386 words are 4). */
    random_bytes(random, sizeof(random));
    sp -= sizeof(random);
    sp &= ~3u;
    random_va = sp;
    memcpy((void *)sp, random, sizeof(random));

    auxv_build(auxv, img, path_va, random_va, uid, gid, 0);

    sp &= ~3u;
    block = auxv_bytes + (uint32_t)(envc + 1) * 4 +
            (uint32_t)(argc + 1) * 4 + 4;
    if (sp < stack_base + block)
        return 0;
    pad = (sp - block) & 15u;
    sp -= pad;

    /* Highest first: auxv, envp, argv, argc ends up lowest. */
    sp -= auxv_bytes;
    memcpy((void *)sp, auxv, auxv_bytes);

    sp -= (uint32_t)(envc + 1) * 4;
    {
        uint32_t *ep = (uint32_t *)sp;

        for (int i = 0; i < envc; i++)
            ep[i] = env_ptrs[i];
        ep[envc] = 0;
    }

    sp -= (uint32_t)(argc + 1) * 4;
    {
        uint32_t *ap = (uint32_t *)sp;

        for (int i = 0; i < argc; i++)
            ap[i] = arg_ptrs[i];
        ap[argc] = 0;
    }

    sp -= 4;
    *(uint32_t *)sp = (uint32_t)argc;
    return sp;
}

/**
 * enter_user_mode - Transition to Ring 3
 * @entry_point: User-mode address to start execution
 * @image_end: Highest loaded image address (brk heap start)
 * @path: Program name, used as argv[0] when @argv is empty, and AT_EXECFN
 * @argv/@envp: Kernel copies of the argument and environment vectors
 * @aux: Program header information for the auxiliary vector (may be NULL)
 */
void enter_user_mode(void (*entry_point)(void), uintptr_t image_end,
                     const char *path, char *const argv[], int argc,
                     char *const envp[], int envc, const auxv_image_t *aux)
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
    /*
     * Kernel callers (init_wrapper) pass no vector: synthesize
     * argv = { path, NULL } and envp = { NULL }.  argc/envc are clamped
     * to the array limit; the execve path already validated them.
     */
    char *default_argv[2];

    if (argc <= 0 || !argv)
    {
        default_argv[0] = (char *)(path ? path : "");
        default_argv[1] = NULL;
        argv = default_argv;
        argc = 1;
    }
    if (!envp || envc < 0)
        envc = 0;
    if (argc > EXEC_MAX_VEC)
        argc = EXEC_MAX_VEC;
    if (envc > EXEC_MAX_VEC)
        envc = EXEC_MAX_VEC;

    const uint32_t user_stack_top = stack_base + 4 * 4096;
    const uint32_t user_esp = build_user_stack(
        user_stack_top, stack_base, argv, argc, envp, envc, path, aux,
        current ? current->uid : 0, current ? current->gid : 0);
    if (!user_esp)
        panic("enter_user_mode: argv/envp/auxv do not fit on the user stack");

    /*
     * Now that both the image and the stack are mapped, define the
     * per-process regions: the brk heap above the image, the top-down
     * mmap area below the stack, and the stack's own VMA.  The old
     * image's VMAs were released by task_execve() before this call.
     */
    user_vm_setup(current, image_end, stack_base, 4);

    /*
     * user_esp is 16-byte aligned (build_user_stack pads for it), so the
     * user stack is deterministic at _start and the i386 SysV ABI's
     * 16-byte call-site expectation holds for main.
     */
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
        : : "r"(entry_point), "r"(user_esp) : "eax");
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
 * @argv: Argument vector (user pointers, may be NULL)
 * @envp: Environment vector (user pointers, may be NULL)
 * Returns: a negative errno on error, doesn't return on success
 */
int task_execve(const char *path, char *const argv[], char *const envp[])
{
    char arg_buf[EXEC_ARG_BUF];
    char env_buf[EXEC_ENV_BUF];
    char *kargv[EXEC_MAX_VEC];
    char *kenvp[EXEC_MAX_VEC];
    int argc = 0;
    int envc = 0;

    sched_task_t *current = sched_get_current();
    if (!current || !path || !*path)
        return -EINVAL;

    /*
     * Validate and copy argv/envp FIRST, while the caller's address space
     * is still active: a bad pointer or an oversized vector returns an
     * error and leaves the old process untouched.  Kernel callers pass
     * NULL; enter_user_mode() then synthesizes argv = { path, NULL } and
     * envp = { NULL }.
     */
    if (argv)
    {
        argc = copy_user_vec(argv, arg_buf, sizeof(arg_buf), kargv,
                             EXEC_MAX_VEC);
        if (argc < 0)
            return argc;
    }
    if (envp)
    {
        envc = copy_user_vec(envp, env_buf, sizeof(env_buf), kenvp,
                             EXEC_MAX_VEC);
        if (envc < 0)
            return envc;
    }

    // Load the ELF binary
    size_t size;
    void *elf_data = mupixfs_load_file(path, &size);

    if (!elf_data)
    {
        /* Ordinary failure (the shell reports it); see CONFIG_EXEC_TRACE. */
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] not found: ");
            console_puts(path);
            console_putc('\n');
        }
        return -ENOENT;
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
        return -ENOMEM;

    /*
     * Publish the descriptor before the CR3 write: if a timer interrupt
     * lands in between, sched_schedule() reloads CR3 from page_dir when
     * this task is resumed, so the two can never stay out of sync.
     */
    current->page_dir = new_dir;
    paging_switch(new_dir);

    void (*entry_point)(void);
    uintptr_t image_end = 0;
    auxv_image_t aux = {0, 0, 0, 0};
    if (elf_load(elf_data, &entry_point, &image_end, &aux) < 0)
    {
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] invalid ELF image: ");
            console_puts(path);
            console_putc('\n');
        }
        current->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        return -ENOEXEC;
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

    enter_user_mode(entry_point, image_end, path, kargv, argc, kenvp, envc,
                    &aux);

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
        console_puts("[ERR]: no memory for init address space\n");
        while (1)
            task_yield();
    }
    task_get_current()->page_dir = init_dir;
    paging_switch(init_dir);

    size_t size;
    void *elf_data = mupixfs_load_file("init", &size);
    if (!elf_data)
    {
        console_puts("[ERR]: init not found in MUPIXFS\n");
        while (1)
            task_yield();
    }

    void (*entry_point)(void);
    uintptr_t image_end = 0;
    auxv_image_t aux = {0, 0, 0, 0};

    if (elf_load(elf_data, &entry_point, &image_end, &aux) < 0)
    {
        console_puts("[ERR]: failed to load init ELF\n");
        while (1)
            task_yield();
    }

    /*
     * Standard descriptors first, then the display capability (fd 3).
     * enter_user_mode() keeps existing descriptors and re-creates only
     * missing ones, so the display fd survives init's exec of its first
     * program and is inherited by the display server.
     */
    fd_install_console_std();
    display_install_fd_current();

    enter_user_mode(entry_point, image_end, "init", NULL, 0, NULL, 0, &aux);
}

/*
 * Boot hook called by kernel_main(): spawn init on this kernel.
 *
 * The PID the spawn will use is read from the counter FIRST; the task's
 * own sched_alloc_pid() in task_create() then consumes exactly that
 * value, so init_pid() is known without task_create() returning a
 * descriptor (sys_exit() reports only init's exit).
 */
void arch_start_init(void)
{
    const uint32_t pid = sched_alloc_pid();

    task_create(init_wrapper);
    sched_set_init_pid(pid);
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
