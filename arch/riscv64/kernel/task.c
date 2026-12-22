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
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/futex.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/user_vm.h>
#include <kernel/vfs.h>
#include <kernel/vma.h>
#include <cred.h>
#include <mount.h>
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

    sched_task_t *curr = sched_get_current();

    /*
     * A forked/cloned child starts with a copied trap frame.  Publish
     * CLONE_CHILD_SETTID BEFORE enabling SIE so a timer preemption cannot
     * disturb sstatus.SUM, then enter U-mode (arch_resume_user_frame keeps
     * interrupts off until sret sets SPIE -> SIE).
     */
    if (curr && curr->user_regs)
    {
        if (curr->set_child_tid)
        {
            const int tid = (int)curr->pid;

            (void)copy_to_user(curr->set_child_tid, &tid, sizeof(tid));
            curr->set_child_tid = NULL;
        }
        arch_resume_user_frame((struct trap_frame *)curr->user_regs,
                               curr->kernel_stack_top);
    }

    /* Kernel task: enable interrupts before entering its body. */
    asm volatile("csrs sstatus, %0"
                 :
                 : "r"((uintptr_t)2)
                 : "memory");

    if (curr && curr->entry)
        curr->entry();

    task_exit(0);
}

void arch_create_task(uint32_t pid, void (*entry)(void))
{
    sched_task_t *task = (sched_task_t *)kmalloc_fatal(
        sizeof(sched_task_t), "task descriptor");
    uint8_t *stack = (uint8_t *)kmalloc_fatal(
        TASK_KERNEL_STACK_SIZE, "kernel stack");

    memset(task, 0, sizeof(*task));
    task->pid = pid;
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

    /* Signals across clone: inherit the caller's mask, empty pending set. */
    child->sig_blocked = parent->sig_blocked;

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

#define EXEC_MAX_VEC        40
#define EXEC_ARG_BUF        2048
#define EXEC_ENV_BUF        1024
#define EXEC_MAX_IMAGE_SIZE (2u * 1024u * 1024u) /* cap ELF load to protect kmalloc */

/*
 * Read a whole executable directly through the VFS (never touching the
 * caller's user FD table, so sibling threads cannot race or close it and a
 * full FD table cannot break execve).  Verifies VFS_MAY_EXEC permission.
 */
static void *load_program(const char *path, size_t *out_size, int *err_out,
                          uid_t *uid_out, gid_t *gid_out, uint16_t *mode_out,
                          uint32_t *mnt_out)
{
    char resolved[VFS_PATH_MAX];
    vfs_file_t *file = NULL;
    vfs_stat_t st;
    void *buf;
    size_t total = 0;
    int rc;

    rc = vfs_path_from_cwd(path, resolved, sizeof(resolved));
    if (rc != VFS_OK)
    {
        *err_out = errno_from_vfs(rc);
        return NULL;
    }

    rc = vfs_open(resolved, VFS_O_RDONLY, &file);
    if (rc != VFS_OK)
    {
        *err_out = errno_from_vfs(rc);
        return NULL;
    }

    if (file->inode->type != VFS_FILE)
    {
        vfs_close(file);
        *err_out = -EACCES;
        return NULL;
    }

    rc = vfs_permission(file->inode, VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_close(file);
        *err_out = errno_from_vfs(rc);
        return NULL;
    }

    rc = vfs_stat(file->inode, &st);
    if (rc != VFS_OK || st.size == 0)
    {
        vfs_close(file);
        *err_out = (rc != VFS_OK) ? errno_from_vfs(rc) : -ENOEXEC;
        return NULL;
    }
    if (st.size > EXEC_MAX_IMAGE_SIZE)
    {
        vfs_close(file);
        *err_out = -ENOMEM;
        return NULL;
    }

    /* Executable metadata for the credential transition (Auth-A K3/K4). */
    if (uid_out)
        *uid_out = file->inode->security.owner_uid;
    if (gid_out)
        *gid_out = file->inode->security.owner_gid;
    if (mode_out)
        *mode_out = file->inode->security.mode;
    if (mnt_out)
        *mnt_out = file->inode->sb ? file->inode->sb->mount_sec.flags : 0u;

    buf = kmalloc(st.size);
    if (!buf)
    {
        vfs_close(file);
        *err_out = -ENOMEM;
        return NULL;
    }

    while (total < st.size)
    {
        size_t done = 0;

        rc = vfs_read(file, (uint8_t *)buf + total, st.size - total, &done);
        if (rc != VFS_OK || done == 0)
        {
            vfs_close(file);
            kfree(buf);
            *err_out = (rc != VFS_OK) ? errno_from_vfs(rc) : -EIO;
            return NULL;
        }
        total += done;
    }

    vfs_close(file);
    *out_size = total;
    *err_out = 0;
    return buf;
}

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
            return -E2BIG;
        if (copy_from_user(&ustr, &vec[n], sizeof(ustr)) < 0)
            return -EFAULT;
        if (!ustr)
            return n;

        if (kbuf_size == 0)
            return -E2BIG;

        int len = strncpy_from_user(kbuf, ustr, kbuf_size);
        if (len == -ENAMETOOLONG)
            return -E2BIG;
        if (len < 0)
            return -EFAULT;
        kvec[n++] = kbuf;
        kbuf += (size_t)len;
        kbuf_size -= (size_t)len;
    }
}

static int execve_kernel(const char *path, const char *const kargv[], int argc,
                         const char *const kenvp[], int envc);

int task_execve(const char *path, char *const argv[], char *const envp[])
{
    char arg_buf[EXEC_ARG_BUF];
    char env_buf[EXEC_ENV_BUF];
    char *kargv[EXEC_MAX_VEC];
    char *kenvp[EXEC_MAX_VEC];
    int argc = 0, envc = 0;

    if (!path || !*path)
        return -EINVAL;

    if (argv)
    {
        argc = copy_user_vec(argv, arg_buf, sizeof(arg_buf), kargv,
                             EXEC_MAX_VEC);
        if (argc < 0)
            return argc;
    }
    if (argc == 0)
    {
        kargv[0] = (char *)path;
        argc = 1;
    }

    if (envp)
    {
        envc = copy_user_vec(envp, env_buf, sizeof(env_buf), kenvp,
                             EXEC_MAX_VEC);
        if (envc < 0)
            return envc;
    }

    return execve_kernel(path, (const char *const *)kargv, argc,
                         (const char *const *)kenvp, envc);
}

/*
 * arch_exec_kernel - exec with kernel-resident vectors
 *
 * The first user process is started before any user address space
 * exists, so PID 1's argv cannot be a user pointer array.  The strings
 * live in kernel memory and elf64_load copies them onto the new user
 * stack exactly like the execve path.
 */
int arch_exec_kernel(const char *path, const char *const argv[], int argc,
                     const char *const envp[], int envc)
{
    return execve_kernel(path, argv, argc, envp, envc);
}

static int execve_kernel(const char *path, const char *const kargv[], int argc,
                         const char *const kenvp[], int envc)
{
    sched_task_t *current = sched_get_current();
    void *image;
    size_t size;
    int load_err = -ENOENT;
    struct trap_frame frame;
    phys_addr_t old_dir, new_dir;
    uintptr_t image_end = 0;
    uintptr_t stack_base = 0;
    uid_t file_uid = 0;
    gid_t file_gid = 0;
    uint16_t file_mode = 0;
    uint32_t mnt_flags = 0;

    if (!current || !path || !*path)
        return -EINVAL;

    image = load_program(path, &size, &load_err, &file_uid, &file_gid,
                         &file_mode, &mnt_flags);
    if (!image)
    {
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] not found: ");
            console_puts(path);
            console_putc('\n');
        }
        return load_err;
    }

    /* Validate ELF64 headers BEFORE killing sibling threads or waking joiners. */
    if (elf64_validate(image, size) < 0)
    {
        kfree(image);
        if (CONFIG_EXEC_TRACE)
        {
            console_puts("[exec] invalid ELF64 image: ");
            console_puts(path);
            console_putc('\n');
        }
        return -ENOEXEC;
    }

    /*
     * Prepare the credential transition (Auth-A K3) before the point of no
     * return, from the executable's VFS security metadata.
     */
    cred_t *exec_cred = process_exec_cred_prepare(file_uid, file_gid,
                                                  file_mode, mnt_flags);
    if (!exec_cred)
    {
        kfree(image);
        return -ENOMEM;
    }

    const int exec_secure =
        (file_mode & (MUPIX_MODE_SETUID | MUPIX_MODE_SETGID)) &&
        !(mnt_flags & MS_NOSUID);

    old_dir = current->proc->page_dir;
    new_dir = paging_create_user_dir();
    if (new_dir == 0)
    {
        kfree(image);
        cred_put(exec_cred);
        return -ENOMEM;
    }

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

    if (elf64_load(image, size, path, (const char *const *)kargv, argc,
                   (const char *const *)kenvp, envc, &frame, &image_end,
                   &stack_base, NULL, exec_cred->uid, exec_cred->euid,
                   exec_cred->gid, exec_cred->egid, exec_secure) < 0)
    {
        kfree(image);
        current->proc->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        cred_put(exec_cred);
        return -ENOMEM;
    }
    kfree(image);

    /* The new image is loaded: install the narrowed credential. */
    process_exec_cred_commit(current->proc, exec_cred);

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
