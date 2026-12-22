// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/boot.h>
#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <kernel/config.h>
#include <arch/fpu.h>
#include <arch/task.h>
#include <arch/gdt.h>
#include <arch/memlayout.h>
#include <string.h>
#include <arch/idt.h>
#include <kernel/fd.h>
#include <kernel/fs.h>
#include <kernel/futex.h>
#include <kernel/errno_map.h>
#include <kernel/object.h>
#include <kernel/user_vm.h>
#include <kernel/vma.h>
#include <arch/elf32.h>
#include <kernel/shmem.h>
#include <kernel/aslr.h>
#include <arch/vga.h>
#include <kernel/console.h>
#include <kernel/display.h>
#include <kernel/panic.h>
#include <kernel/errno.h>
#include <kernel/syscall.h>
#include <kernel/vfs.h>
#include <cred.h>
#include <arch/paging.h>
#include <arch/tls.h>

/*
 * execve argument limits (i386).  They bound the copy out of the old
 * address space and therefore the initial user stack: MAX_VEC entries per
 * vector, each string at most MAX_STR bytes including the NUL, and the
 * string storage per vector bounded by ARG_BUF/ENV_BUF.  Worst case is
 * ~3.2 KiB, well inside the 16 KiB user stack.
 */
#define EXEC_MAX_VEC 40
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
    object_handle_table_t *table;
    uint32_t irq;

    if (!current || !current->proc)
        return NULL;

    table = __atomic_load_n(&current->proc->objects, __ATOMIC_ACQUIRE);
    if (table)
        return table;

    table = kmalloc(sizeof(*table));
    if (!table)
        return NULL;
    object_handle_table_init(table);

    spin_lock_irqsave(&current->proc->fd_lock, &irq);
    if (!current->proc->objects)
    {
        __atomic_store_n(&current->proc->objects, table, __ATOMIC_RELEASE);
        table = NULL;
    }
    object_handle_table_t *res = current->proc->objects;
    spin_unlock_irqrestore(&current->proc->fd_lock, irq);

    if (table)
        kfree(table);
    return res;
}

/**
 * arch_create_task - Create a new kernel-mode task
 * @entry: Function to start execution at
 */
void arch_create_task(uint32_t pid, void (*entry)(void))
{
    sched_task_t *new_task = (sched_task_t *)kmalloc_fatal(
        sizeof(sched_task_t), "task descriptor");
    memset(new_task, 0, sizeof(sched_task_t));

    uint8_t *stack_mem = (uint8_t *)kmalloc_fatal(
        TASK_KERNEL_STACK_SIZE, "kernel stack");
    new_task->pid = pid;
    /* Kernel tasks run as root with no address space of their own. */
    new_task->proc = process_create(new_task->pid);
    if (!new_task->proc)
        panic("TASK: out of memory for process descriptor");
    new_task->stack_base = (uintptr_t)stack_mem;
    new_task->kernel_stack_top = (uintptr_t)stack_mem + TASK_KERNEL_STACK_SIZE;
    new_task->time_slice = 10;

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
    sched_task_t *current = sched_get_current();

    /* Keep interrupts off between LDT activation and iret (no CPU migration). */
    asm volatile("cli" ::: "memory");

    /* Make this process's LDT active and pick the thread's %gs. */
    if (current && current->proc)
        arch_ldt_activate(current->proc);
    const uint16_t gs_sel = arch_tls_selector(current);

    /* Preserve user arithmetic flags only; force IF=1, IOPL=0, DF=0. */
    const uint32_t safe_eflags = (r->eflags & 0x00000DD5u) | 0x202u;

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
        .eflags = safe_eflags,
        .useresp = r->useresp,
        .ss = 0x23,
    };

    asm volatile(
        "mov %0, %%esp \n"
        "mov $0x23, %%ax \n"
        "mov %%ax, %%ds \n"
        "mov %%ax, %%es \n"
        "mov %%ax, %%fs \n"
        "movw %1, %%gs \n"
        "popal \n"
        "iret \n"
        : : "r"(&frame), "d"(gs_sel) : "eax", "memory");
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
        /* CLONE_CHILD_SETTID: publish our tid in our own address space. */
        if (curr->set_child_tid)
        {
            const int tid = (int)curr->pid;

            copy_to_user(curr->set_child_tid, &tid, sizeof(tid));
            curr->set_child_tid = NULL;
        }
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
        if (len == -ENAMETOOLONG)
            return -E2BIG;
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
                                 const cred_t *cred, int secure)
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
    if (sp < stack_base + sizeof(random) + 4u)
        return 0;
    random_bytes(random, sizeof(random));
    sp -= sizeof(random);
    sp &= ~3u;
    if (sp < stack_base)
        return 0;
    random_va = sp;
    memcpy((void *)sp, random, sizeof(random));

    auxv_build(auxv, img, path_va, random_va,
               cred ? cred->uid : 0, cred ? cred->euid : 0,
               cred ? cred->gid : 0, cred ? cred->egid : 0, secure, 0);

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
 * @secure: AT_SECURE (the exec changed the identity through a set-id bit)
 */
void enter_user_mode(void (*entry_point)(void), uintptr_t image_end,
                     const char *path, char *const argv[], int argc,
                     char *const envp[], int envc, const auxv_image_t *aux,
                     int secure)
{
    /*
     * The first user process gets its handle table here; exec calls this
     * again but task_handle_table() never replaces an existing table.
     * fds 0/1/2 are console objects (installed only when missing).
     */
    task_handle_table();
    fd_install_console_std();

    /*
     * Reuse this task's existing kernel stack instead of allocating a fresh
     * 32 KiB stack on every execve (which leaked permanently on every exec).
     * Once iret enters ring 3, the current kernel stack frame is abandoned
     * and the next trap enters cleanly at kernel_stack_top.
     */
    sched_task_t *current = sched_get_current();
    uintptr_t kernel_stack_top;
    if (current && current->kernel_stack_top)
    {
        kernel_stack_top = current->kernel_stack_top;
    }
    else
    {
        void *ks = kmalloc_fatal(TASK_KERNEL_STACK_SIZE, "user kernel stack");
        kernel_stack_top = (uintptr_t)ks + TASK_KERNEL_STACK_SIZE;
        if (current)
        {
            current->stack_base = (uintptr_t)ks;
            current->kernel_stack_top = kernel_stack_top;
        }
    }
    tss_set_stack(kernel_stack_top);

    /*
     * User stack: 4 pages = 16KB, just below the user/kernel boundary.
     */
    const uint32_t stack_offset = (uint32_t)aslr_stack_offset();
    const uint32_t stack_base = 0xBFFFC000u - stack_offset;

    for (int i = 0; i < 4; i++) {
        const uint32_t phys = pmm_alloc();
        if (!phys)
            panic("enter_user_mode: no memory for user stack");
        /* Zero every stack page so stale physical RAM is never leaked. */
        memset(phys_to_virt(phys), 0, PMM_FRAME_SIZE);
        if (map_page(stack_base + i * 4096, phys,
                     PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_USER) < 0)
            panic("enter_user_mode: failed to map user stack");
    }
    /*
     * Kernel callers (arch_enter_init) pass no vector: synthesize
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
    cred_t *stack_cred = cred_current_get();
    const uint32_t user_esp = build_user_stack(
        user_stack_top, stack_base, argv, argc, envp, envc, path, aux,
        stack_cred, secure);
    cred_put(stack_cred);
    if (!user_esp)
        panic("enter_user_mode: argv/envp/auxv do not fit on the user stack");

    /*
     * Now that both the image and the stack are mapped, define the
     * per-process regions: the brk heap above the image, the top-down
     * mmap area below the stack, and the stack's own VMA.  The old
     * image's VMAs were released by task_execve() before this call.
     */
    user_vm_setup(current ? current->proc : NULL, image_end, stack_base, 4);

    /* ps name: the executable's basename, shared by every thread. */
    if (current && current->proc)
        process_comm_from_path(current->proc->comm, path);

    /*
     * user_esp is 16-byte aligned (build_user_stack pads for it), so the
     * user stack is deterministic at _start and the i386 SysV ABI's
     * 16-byte call-site expectation holds for main.
     */
    asm volatile("cli" ::: "memory");
    if (current && current->proc)
        arch_ldt_activate(current->proc);
    const uint16_t gs_sel = arch_tls_selector(current);

    /*
     * Clear all general-purpose registers and push a clean EFLAGS (0x202:
     * IF=1, DF=0, IOPL=0) so no kernel pointers or flags leak into ring 3.
     */
    asm volatile(
        "mov $0x23, %%ax \n"
        "mov %%ax, %%ds  \n"
        "mov %%ax, %%es  \n"
        "mov %%ax, %%fs  \n"
        "movw %2, %%gs   \n"
        "pushl $0x23     \n"
        "pushl %1        \n"
        "pushl $0x202    \n"
        "pushl $0x1B     \n"
        "pushl %0        \n"
        "xorl %%eax, %%eax \n"
        "xorl %%ebx, %%ebx \n"
        "xorl %%ecx, %%ecx \n"
        "xorl %%edx, %%edx \n"
        "xorl %%esi, %%esi \n"
        "xorl %%edi, %%edi \n"
        "xorl %%ebp, %%ebp \n"
        "iret            \n"
        : : "r"(entry_point), "r"(user_esp), "d"(gs_sel)
        : "eax", "memory");
    __builtin_unreachable();
}
/**
 * task_clone - clone(2) core (see kernel/include/kernel/task.h)
 * @parent_regs: parent's saved registers from the syscall
 * @flags:       CLONE_* subset (validated by the syscall layer)
 * @stack:       child user stack pointer, 0 = inherit
 * @ptid:        parent-side tid output (CLONE_PARENT_SETTID)
 * @ctid:        child-side tid word (CLONE_CHILD_SETTID/CLEARTID)
 * @tls:         CLONE_SETTLS argument: on i386 a pointer to a struct
 *               user_desc (the Linux clone ABI, what musl passes), on
 *               riscv64 the thread pointer itself
 *
 * With CLONE_THREAD the child is a new thread of the caller's process: it
 * shares the address space, handle table, cwd and credentials (the process
 * is only reference-counted).  Without it, the child gets a new process
 * with a copied address space and duplicated handles -- fork.
 *
 * Returns the child's tid to the parent and 0 in the child (the copied
 * frame has eax = 0).
 */
int task_clone(struct regs *parent_regs, uint32_t flags, uintptr_t stack,
               int *ptid, int *ctid, uintptr_t tls)
{
    sched_task_t *parent = sched_get_current();
    sched_task_t *child;
    struct regs *child_regs;
    uint8_t *stack_mem;
    uint32_t tid;
    const int is_thread = (flags & CLONE_THREAD) != 0;

    if (!parent || !parent->proc || !parent_regs)
        return -1;

    child = (sched_task_t *)kmalloc(sizeof(*child));
    if (!child)
        return -1;
    memset(child, 0, sizeof(*child));

    tid = sched_alloc_pid();
    child->pid = tid;
    child->priority = parent->priority;
    child->time_slice = parent->time_slice;
    child->run_time = 0;
    child->state = TASK_READY;
    child->entry = NULL; /* user task */

    /*
     * Every allocation that can fail happens before the process state is
     * touched, so no failure path has to undo a half-created process.
     */
    stack_mem = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    if (!stack_mem)
    {
        kfree(child);
        return -1;
    }
    child->stack_base = (uintptr_t)stack_mem;
    child->kernel_stack_top = (uintptr_t)stack_mem + TASK_KERNEL_STACK_SIZE;

    child_regs = (struct regs *)kmalloc(sizeof(*child_regs));
    if (!child_regs)
    {
        kfree(stack_mem);
        kfree(child);
        return -1;
    }
    memcpy(child_regs, parent_regs, sizeof(*child_regs));
    child_regs->eax = 0; /* clone/fork return 0 in the child */
    if (stack)
        child_regs->useresp = (uint32_t)stack;
    child->user_regs = child_regs;

    if (is_thread)
    {
        /* Same address space, same descriptor table, same process. */
        child->proc = parent->proc;
        process_attach_thread(child->proc);
    }
    else
    {
        /*
         * fork-like: a new process with its own copy of the address
         * space, handle table, VMAs, credentials and cwd.  CLONE_VM/FS/
         * FILES without CLONE_THREAD fall back to this copy (documented
         * TH1 deviation: one address space per process).
         */
        child->proc = process_fork(parent->proc, tid);
        if (!child->proc)
        {
            kfree(child_regs);
            kfree(stack_mem);
            kfree(child);
            return -1;
        }
    }

    /*
     * Signals across clone: the new thread/process inherits the caller's
     * mask.  Its thread-directed pending set starts empty (memset above);
     * a forked process also gets a clean process pending set from
     * process_fork().
     */
    child->sig_blocked = parent->sig_blocked;

    /*
     * TLS: always go through arch_clone_tls() so a CLONE_THREAD child that
     * inherits the parent's selector properly increments ldt_tls_refs[].
     */
    {
        const uintptr_t tls_arg = (flags & CLONE_SETTLS) ? tls : 0;
        const int tls_rc = arch_clone_tls(child, parent, tls_arg);

        if (tls_rc < 0)
        {
            if (is_thread)
            {
                process_detach_thread(child->proc);
            }
            else
            {
                process_detach_thread(child->proc);
                process_dereference(child->proc);
            }
            kfree(child_regs);
            kfree(stack_mem);
            kfree(child);
            return tls_rc;
        }
    }

    /*
     * A new thread starts with a default FP environment (POSIX); a
     * forked child inherits the parent's.  The parent may still have live
     * FP registers, so materialise them first.
     */
    arch_fpu_sync(parent);
    if (is_thread)
        fpu_state_reset(&child->fpu);
    else
        fpu_state_copy(&child->fpu, &parent->fpu);

    if (flags & CLONE_CHILD_SETTID)
        child->set_child_tid = ctid;
    if (flags & CLONE_CHILD_CLEARTID)
        child->clear_child_tid = ctid;

    /* Build a switch_to_task-compatible frame: the child starts in
     * task_bootstrap, which resumes the copied user frame. */
    uint32_t *stk = (uint32_t *)(stack_mem + TASK_KERNEL_STACK_SIZE);
    *(--stk) = (uint32_t)task_bootstrap;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;
    *(--stk) = 0;
    child->esp = (uintptr_t)stk;

    /*
     * Publish the tid BEFORE the child can run: a fast-exiting child
     * clears *ctid at exit, and a later parent-side store would resurrect
     * the tid and hang the joiner (CLONE_PARENT_SETTID and
     * CLONE_CHILD_CLEARTID often share one word, as in musl).
     */
    if ((flags & CLONE_PARENT_SETTID) && ptid)
        copy_to_user(ptid, &tid, sizeof(tid));

    sched_add_task(child);

    return (int)tid;
}

/**
 * task_fork - Create a child process from current one
 * @parent_regs: Parent's saved registers from syscall
 * Returns: Child PID to parent, 0 to child, -1 on error
 *
 * fork() is exactly clone(SIGCHLD): a new process, never a thread.
 */
int task_fork(struct regs *parent_regs)
{
    return task_clone(parent_regs, CLONE_SIGCHLD, 0, NULL, NULL, 0);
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
    void *elf_data = mupixfs_load_file(path[0] == '/' ? path + 1 : path, &size);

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

    /* Validate the ELF headers BEFORE destroying sibling threads or waking joiners. */
    if (elf_validate(elf_data, size) < 0)
    {
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] invalid ELF image: ");
            console_puts(path);
            console_putc('\n');
        }
        return -ENOEXEC;
    }

    /*
     * Executable metadata for the credential transition (Auth-A K3/K4):
     * the VFS inode carries the set-uid/set-gid bits, owner and mount
     * flags.  The exec permission (X plus MS_NOEXEC) is enforced here too;
     * a missing VFS inode is the same -ENOENT the loader would give.
     */
    uid_t file_uid = 0;
    gid_t file_gid = 0;
    uint16_t file_mode = 0;
    uint32_t mnt_flags = 0;
    {
        vfs_inode_t *exec_inode = NULL;
        int vrc = vfs_lookup(path, &exec_inode);

        if (vrc == VFS_OK)
        {
            vrc = vfs_permission(exec_inode, VFS_MAY_EXEC);
            if (vrc == VFS_OK)
            {
                file_uid = exec_inode->security.owner_uid;
                file_gid = exec_inode->security.owner_gid;
                file_mode = exec_inode->security.mode;
                mnt_flags = exec_inode->sb ? exec_inode->sb->mount_sec.flags
                                          : 0u;
            }
            vfs_inode_dereference(exec_inode);
        }
        if (vrc != VFS_OK)
            return errno_from_vfs(vrc);
    }

    const int exec_secure =
        (file_mode & (MUPIX_MODE_SETUID | MUPIX_MODE_SETGID)) &&
        !(mnt_flags & MS_NOSUID);

    /*
     * Prepare the credential transition now (Auth-A K3), while a failure
     * can still return cleanly; it is installed only once the new image
     * has loaded.
     */
    cred_t *exec_cred = process_exec_cred_prepare(file_uid, file_gid,
                                                  file_mode, mnt_flags);
    if (!exec_cred)
        return -ENOMEM;

    const phys_addr_t old_dir = current->proc->page_dir;
    const phys_addr_t new_dir = paging_create_user_dir();
    if (new_dir == 0)
    {
        cred_put(exec_cred);
        return -ENOMEM;
    }

    /*
     * Point of no return for multi-threading: image is validated and the new
     * page directory exists.  Retire sibling threads and clear tid now.
     */
    sched_de_thread(current);

    /* exec: caught dispositions become SIG_DFL, ignored ones stay. */
    process_exec_signals(current->proc);

    if (current->clear_child_tid)
    {
        int *tidptr = current->clear_child_tid;

        current->clear_child_tid = NULL;
        futex_clear_tid(tidptr);
    }

    current->proc->page_dir = new_dir;
    paging_switch(new_dir);

    void (*entry_point)(void);
    uintptr_t image_end = 0;
    auxv_image_t aux = {0, 0, 0, 0};
    if (elf_load(elf_data, size, &entry_point, &image_end, &aux) < 0)
    {
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] failed to load ELF image: ");
            console_puts(path);
            console_putc('\n');
        }
        current->proc->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        cred_put(exec_cred);
        return -ENOMEM;
    }

    /* The new image is loaded: install the narrowed credential. */
    process_exec_cred_commit(current->proc, exec_cred);

    /* The old image is unreachable now; release it (0 = kernel dir: no-op). */
    process_release_mappings(current->proc, old_dir);
    paging_destroy_dir(old_dir);

    /* exec starts a new image with the default FP environment. */
    arch_fpu_exec(current);

    /*
     * exec closes every FD_CLOEXEC descriptor.  The handle table survives
     * exec, so this must run before the new image is entered (and it goes
     * through the normal close path, so pipe ends are accounted for).
     */
    fd_close_cloexec();

    /*
     * exec replaces the image: its TLS entries pointed into the old
     * address space and the new image's runtime sets up its own.
     */
    arch_exec_reset_tls(current);

    enter_user_mode(entry_point, image_end, path, kargv, argc, kenvp, envc,
                    &aux, exec_secure);

    return -1;
}

/*
 * First user process, already scheduled with the reserved PID.
 * init is a user process: give it a private address space before loading.
 * Its first exec replaces and frees this directory.
 */
void arch_enter_init(void)
{
    const phys_addr_t init_dir = paging_create_user_dir();
    if (init_dir == 0)
        panic("no memory for init address space");
    task_get_current()->proc->page_dir = init_dir;
    paging_switch(init_dir);

    size_t size;
    void *elf_data = mupixfs_load_file(BOOT_INIT_FILE, &size);
    if (!elf_data)
        panic("init not found in MUPIXFS");

    void (*entry_point)(void);
    uintptr_t image_end = 0;
    auxv_image_t aux = {0, 0, 0, 0};

    if (elf_load(elf_data, size, &entry_point, &image_end, &aux) < 0)
        panic("failed to load init ELF");

    /*
     * Standard descriptors first, then the display capability (fd 3).
     * enter_user_mode() keeps existing descriptors and re-creates only
     * missing ones, so the display fd survives init's exec of its first
     * program and is inherited by the display server.
     */
    fd_install_console_std();
    display_install_fd_current();

    /*
     * PID 1 argv comes from the boot command line (plan 0.10-03 B3):
     * argv[0] is the init path, then every accepted boot token.  envp is
     * empty, so the boot parameters exist nowhere but in this argv.
     */
    int argc = 0;
    char *const *argv = boot_init_argv(&argc);

    enter_user_mode(entry_point, image_end, BOOT_INIT_PATH, argv, argc, NULL, 0,
                    &aux, 0);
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
