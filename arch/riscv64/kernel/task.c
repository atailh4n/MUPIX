// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/object.h>
#include <kernel/pmm.h>
#include <kernel/fd.h>
#include <kernel/futex.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/user_vm.h>
#include <kernel/vfs.h>
#include <kernel/vma.h>
#include <arch/elf64.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/task.h>
#include <arch/trap.h>
#include <arch/user.h>
#include <string.h>

/*
 * riscv64 kernel/user task support.
 *
 * task_create() builds a kernel task, task_fork() clones the current user
 * process and task_execve() replaces it with a new ELF64 image.  The
 * context switch itself is in switch.S; returning to U-mode goes through
 * arch_resume_user_frame() (trap_entry.S), which restores a trap frame on
 * the kernel stack and sret's.
 *
 * The scheduler's user_regs field is opaque (struct regs *).  On riscv64
 * it points at a struct trap_frame: the live one on the kernel stack while
 * a fork syscall runs (published by trap.c), or a heap copy owned by a
 * forked child until the child is reaped.  task_bootstrap copies the heap
 * frame onto the child's kernel stack and enters U-mode; the reaper frees
 * the heap copy later.
 */

/* First-switch stack image, matching switch.S: 13 slots, ra last. */
static uintptr_t prepare_switch_frame(uintptr_t kernel_stack_top)
{
    uintptr_t *stk = (uintptr_t *)kernel_stack_top;

    for (int i = 0; i < 12; i++)
        *(--stk) = 0;
    *(--stk) = (uintptr_t)task_bootstrap;
    return (uintptr_t)stk;
}

void task_bootstrap(void)
{
    /* The switch that brought us here left the outgoing task unqueued. */
    sched_finish_switch();

    /* A brand-new task starts with interrupts disabled (the switch came
     * from a trap or from an irqsave section); enable them here. */
    asm volatile("csrs sstatus, %0"
                 :
                 : "r"((uintptr_t)2)
                 : "memory");

    sched_task_t *curr = sched_get_current();

    /*
     * A forked/cloned child starts with a copied trap frame.  Resume
     * U-mode through it: the frame is placed at the top of this task's
     * kernel stack and the normal sret path restores it.  The heap copy
     * stays owned by the task and is freed when it is reaped.
     */
    if (curr && curr->user_regs)
    {
        /* CLONE_CHILD_SETTID: publish our tid in our own address space. */
        if (curr->set_child_tid)
        {
            const int tid = (int)curr->pid;

            copy_to_user(curr->set_child_tid, &tid, sizeof(tid));
            curr->set_child_tid = NULL;
        }
        arch_resume_user_frame((struct trap_frame *)curr->user_regs,
                               curr->kernel_stack_top);
    }

    if (curr && curr->entry)
        curr->entry();

    task_exit(0);
}

uint32_t task_create(void (*entry)(void))
{
    sched_task_t *task = (sched_task_t *)kmalloc_fatal(
        sizeof(sched_task_t), "task descriptor");
    uint8_t *stack = (uint8_t *)kmalloc_fatal(
        TASK_KERNEL_STACK_SIZE, "kernel stack");

    memset(task, 0, sizeof(*task));
    task->pid = sched_alloc_pid();
    const uint32_t pid = task->pid;
    task->proc = process_create(task->pid);
    if (!task->proc)
        panic("TASK: out of memory for process descriptor");
    task->time_slice = 10;
    task->entry = entry;
    task->stack_base = (uintptr_t)stack;

    /*
     * The trap frame is TF_SIZE below kernel_stack_top, so the top must
     * be 16-byte aligned for the RISC-V ABI.  stack_base stays the
     * original pointer for kfree().
     */
    task->kernel_stack_top =
        ((uintptr_t)stack + TASK_KERNEL_STACK_SIZE) & ~(uintptr_t)15;

    task->esp = prepare_switch_frame(task->kernel_stack_top);
    sched_add_task(task);
    return pid;
}

void task_yield(void)
{
    sched_schedule();
}

void task_exit(int status)
{
    sched_exit(status);
}

task_t *task_get_current(void)
{
    return (task_t *)sched_get_current();
}

/*
 * clone(2) on riscv64 (see kernel/include/kernel/task.h).
 *
 * CLONE_THREAD: the child joins the caller's process -- same address
 * space, handle table, cwd, credentials.  Otherwise it is a fork: a new
 * process whose Sv39 user address space is eagerly copied and whose
 * handle table is duplicated.
 *
 * The child kernel task starts in task_bootstrap, which sees the copied
 * trap frame in child->user_regs and resumes U-mode through
 * arch_resume_user_frame: exactly the normal trap return path, with
 * a0 = 0 (clone returns 0 in the child) and sepc past the ecall.
 */
int task_clone(struct regs *parent_regs, uint32_t flags, uintptr_t stack,
               int *ptid, int *ctid, uintptr_t tls)
{
    sched_task_t *parent = sched_get_current();
    const struct trap_frame *parent_frame =
        (const struct trap_frame *)parent_regs;
    sched_task_t *child;
    uint8_t *kstack;
    struct trap_frame *child_frame;
    uint32_t tid;
    const int is_thread = (flags & CLONE_THREAD) != 0;

    if (!parent || !parent->proc || !parent_frame)
        return -1;

    child = (sched_task_t *)kmalloc(sizeof(*child));
    if (!child)
        return -1;
    memset(child, 0, sizeof(*child));

    tid = sched_alloc_pid();
    child->pid = tid;
    child->priority = parent->priority;
    child->time_slice = parent->time_slice;
    child->state = TASK_READY;
    child->entry = NULL; /* user task */

    /*
     * Every allocation that can fail happens before the process state is
     * touched, so no failure path has to undo a half-created process.
     */
    kstack = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    if (!kstack)
    {
        kfree(child);
        return -1;
    }
    child->stack_base = (uintptr_t)kstack;
    child->kernel_stack_top =
        ((uintptr_t)kstack + TASK_KERNEL_STACK_SIZE) & ~(uintptr_t)15;

    child_frame = (struct trap_frame *)kmalloc(sizeof(*child_frame));
    if (!child_frame)
    {
        kfree(kstack);
        kfree(child);
        return -1;
    }
    memcpy(child_frame, parent_frame, sizeof(*child_frame));
    child_frame->a0 = 0; /* clone/fork return 0 in the child */
    /*
     * The parent frame still points at the ecall instruction: the trap
     * glue advances sepc only after the dispatcher returns.  The child
     * must resume after it, or it would re-execute the syscall forever.
     */
    child_frame->sepc += 4;
    if (stack)
        child_frame->sp = stack;
    /*
     * TLS lives in tp: the kernel uses tp for its per-CPU pointer while in
     * S-mode but the trap frame saves the user value and restores it on
     * the way out, so CLONE_SETTLS just writes the child's saved tp.
     */
    if (flags & CLONE_SETTLS)
        child_frame->tp = tls;
    child->user_regs = (struct regs *)child_frame;

    if (is_thread)
    {
        child->proc = parent->proc;
        process_attach_thread(child->proc);
    }
    else
    {
        child->proc = process_fork(parent->proc, tid);
        if (!child->proc)
        {
            kfree(child_frame);
            kfree(kstack);
            kfree(child);
            return -1;
        }
    }

    /*
     * A new thread starts with a default FP environment (POSIX); a forked
     * child inherits the parent's saved context.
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

    child->esp = prepare_switch_frame(child->kernel_stack_top);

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

/* fork() is clone(SIGCHLD): a new process, never a thread. */
int task_fork(struct regs *parent_regs)
{
    return task_clone(parent_regs, CLONE_SIGCHLD, 0, NULL, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* execve                                                             */
/* ------------------------------------------------------------------ */

#define EXEC_MAX_VEC  32
#define EXEC_ARG_BUF  2048
#define EXEC_ENV_BUF  1024

/* Read a whole file through the VFS into a kmalloc buffer. */
static void *load_program(const char *path, size_t *out_size)
{
    struct mupix_stat st;
    void *buf;
    int fd;
    size_t total = 0;

    if (fd_stat_path(path, &st) < 0 || st.type != MUPIX_S_IFREG || st.size == 0)
        return NULL;

    fd = fd_open(path, VFS_O_RDONLY);
    if (fd < 0)
        return NULL;

    buf = kmalloc(st.size);
    if (!buf)
    {
        fd_close(fd);
        return NULL;
    }

    while (total < st.size)
    {
        size_t done = 0;

        if (fd_read(fd, (uint8_t *)buf + total, st.size - total, &done) < 0 ||
            done == 0)
        {
            fd_close(fd);
            kfree(buf);
            return NULL;
        }
        total += done;
    }

    fd_close(fd);
    *out_size = total;
    return buf;
}

/*
 * Copy a NULL-terminated user string vector into kernel memory.  The
 * pointer array and every string are validated and copied with the
 * generic helpers (SUM bracketed on riscv64) while the OLD address space
 * is still active.  Returns the count or -1.
 */
static int copy_user_vec(char *const vec[], char *kbuf, size_t kbuf_size,
                         char *kvec[], int max)
{
    int n = 0;

    if (!vec)
        return 0;

    for (;;)
    {
        char *ustr;

        if (n >= max)
            return -1;
        if (copy_from_user(&ustr, &vec[n], sizeof(ustr)) < 0)
            return -1;
        if (!ustr)
            return n;

        int len = strncpy_from_user(kbuf, ustr, kbuf_size);
        if (len < 0)
            return -1;
        kvec[n++] = kbuf;
        kbuf += (size_t)len;
        kbuf_size -= (size_t)len;
    }
}

int task_execve(const char *path, char *const argv[], char *const envp[])
{
    sched_task_t *current = sched_get_current();
    char arg_buf[EXEC_ARG_BUF];
    char env_buf[EXEC_ENV_BUF];
    char *kargv[EXEC_MAX_VEC];
    char *kenvp[EXEC_MAX_VEC];
    int argc = 0, envc = 0;
    void *image;
    size_t size;
    struct trap_frame frame;
    phys_addr_t old_dir, new_dir;
    uintptr_t image_end = 0;
    uintptr_t stack_base = 0;

    if (!current || !path || !*path)
        return -1;

    /*
     * The kernel's own caller (boot exec of /init) passes argv == NULL;
     * anything non-NULL is a user vector and must be copied out of the
     * old address space before it is destroyed.
     */
    if (argv)
    {
        argc = copy_user_vec(argv, arg_buf, sizeof(arg_buf), kargv,
                             EXEC_MAX_VEC);
        if (argc < 0)
            return -1;
    }
    if (argc == 0)
    {
        kargv[0] = (char *)path; /* kernel memory, valid for this call */
        argc = 1;
    }

    if (envp)
    {
        envc = copy_user_vec(envp, env_buf, sizeof(env_buf), kenvp,
                             EXEC_MAX_VEC);
        if (envc < 0)
            return -1;
    }

    image = load_program(path, &size);
    if (!image)
    {
        /* Ordinary failure (the shell reports it); see CONFIG_EXEC_TRACE. */
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] not found: ");
            console_puts(path);
            console_putc('\n');
        }
        return -1;
    }

    /*
     * exec replaces the whole process: retire every other thread before
     * touching the shared address space, handle table or cwd.  This runs
     * only once the image is known to exist, so a failed lookup leaves
     * the other threads alone (a documented TH1 deviation from POSIX:
     * a failure after this point keeps the process single-threaded).
     */
    sched_de_thread(current);

    /*
     * Build the new address space and switch to it before loading:
     * elf64_load maps into the active directory.  The old directory is
     * still alive (and active in satp only until the switch) until the
     * new image is fully in place.
     */
    old_dir = current->proc->page_dir;
    new_dir = paging_create_user_dir();
    if (new_dir == 0)
    {
        kfree(image);
        return -1;
    }

    /*
     * exec releases the old address space: clear this thread's tid word
     * and wake its futex waiters first, while the old space is still the
     * active one (the physical futex key comes from it).  mm_release()
     * does the same on Linux.
     */
    if (current->clear_child_tid)
    {
        int *tidptr = current->clear_child_tid;

        current->clear_child_tid = NULL;
        futex_clear_tid(tidptr);
    }

    current->proc->page_dir = new_dir;
    paging_switch(new_dir);

    if (elf64_load(image, size, path, (const char *const *)kargv, argc,
                   (const char *const *)kenvp, envc, &frame, &image_end,
                   &stack_base, NULL) < 0)
    {
        kfree(image);
        current->proc->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] invalid ELF64 image: ");
            console_puts(path);
            console_putc('\n');
        }
        return -1;
    }
    kfree(image);

    /* The old image is unreachable now (0 = kernel dir: no-op). */
    process_release_mappings(current->proc, old_dir);

    /*
     * Define the new process's regions: brk heap above the image, mmap
     * area below the stack, and the stack VMA itself.
     */
    user_vm_setup(current->proc, image_end, stack_base, USER_STACK_PAGES);

    paging_destroy_dir(old_dir);

    /*
     * exec starts a new image: drop the old FP context.  The resume path
     * sees an invalid area and sets FS = Initial for the new program.
     */
    arch_fpu_exec(current);

    /*
     * exec closes every FD_CLOEXEC descriptor.  The handle table survives
     * exec, so this must run before the new image is entered (and it goes
     * through the normal close path, so pipe ends are accounted for).
     */
    fd_close_cloexec();

    /*
     * Keep fds 0/1/2 usable: existing ones (including a shell dup2
     * redirection) survive exec, missing ones are re-created as console
     * objects.
     */
    fd_install_console_std();

    /* ps name: the executable's basename, shared by every thread. */
    if (current->proc)
        process_comm_from_path(current->proc->comm, path);

    /* Never returns: the frame is placed on the kernel stack and sret'd. */
    arch_resume_user_frame(&frame, current->kernel_stack_top);
    return -1;
}

/*
 * task_handle_table - Current task's object handle table, created on demand
 *
 * A task gets exactly one table for its lifetime; exec keeps it and only
 * reap destroys it.  The boot task allocates one lazily the first time
 * the fd layer runs, exactly like i386.
 */
struct object_handle_table *task_handle_table(void)
{
    sched_task_t *current = sched_get_current();
    if (!current)
        return NULL;

    if (!current->proc)
        return NULL;

    if (!current->proc->objects)
    {
        object_handle_table_t *table = kmalloc(sizeof(*table));
        if (!table)
            return NULL;
        object_handle_table_init(table);
        current->proc->objects = table;
    }

    return current->proc->objects;
}
