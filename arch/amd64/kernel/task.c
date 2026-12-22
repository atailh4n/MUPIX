// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/boot.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/display.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/futex.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/user_vm.h>
#include <kernel/vfs.h>
#include <kernel/vma.h>
#include <cred.h>
#include <mount.h>
#include <arch/elf64.h>
#include <arch/fpu.h>
#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/task.h>
#include <arch/tls.h>
#include <string.h>

#define EXEC_MAX_FILE_SIZE (4u * 1024u * 1024u)
#define EXEC_MAX_VEC       40
#define EXEC_ARG_BUF       2048
#define EXEC_ENV_BUF       1024

/* First-switch stack image matching arch/amd64/boot/switch.S:
 * ret addr (task_bootstrap), then 6 saved callee regs (rbp, rbx, r12..r15). */
static uintptr_t prepare_switch_frame(uintptr_t kernel_stack_top)
{
    uintptr_t *stk = (uintptr_t *)kernel_stack_top;

    *(--stk) = (uintptr_t)task_bootstrap;
    for (int i = 0; i < 6; i++)
        *(--stk) = 0;
    return (uintptr_t)stk;
}

void arch_fpu_switch_out(sched_task_t *out)
{
    if (out && !(fpu_read_cr0() & CR0_TS))
    {
        fpu_save(fpu_state_data(&out->fpu));
        out->fpu.valid = 1;
    }

    fpu_set_ts();

    /* Restore incoming thread's IA32_FS_BASE (TLS). */
    sched_task_t *in = this_cpu()->current;
    if (in)
        arch_write_fs_base(in->fs_base);
}

void arch_fpu_sync(sched_task_t *t)
{
    if (!t)
        return;
    if (!(fpu_read_cr0() & CR0_TS))
    {
        fpu_save(fpu_state_data(&t->fpu));
        t->fpu.valid = 1;
    }
}

void arch_fpu_exec(sched_task_t *t)
{
    if (!t)
        return;
    fpu_state_reset(&t->fpu);
    fpu_set_ts();
}

void task_bootstrap(void)
{
    sched_finish_switch();

    sched_task_t *curr = sched_get_current();
    if (curr)
        arch_write_fs_base(curr->fs_base);

    if (curr && curr->user_regs)
    {
        if (curr->set_child_tid)
        {
            const int tid = (int)curr->pid;
            (void)copy_to_user(curr->set_child_tid, &tid, sizeof(tid));
            curr->set_child_tid = NULL;
        }
        arch_resume_user_frame(curr->user_regs);
    }

    __asm__ volatile("sti");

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
    task->kernel_stack_top =
        ((uintptr_t)stack + TASK_KERNEL_STACK_SIZE) & ~(uintptr_t)15;

    task->esp = prepare_switch_frame(task->kernel_stack_top);
    sched_add_task(task);
}

void task_yield(void)
{
    sched_schedule();
}

task_t *task_get_current(void)
{
    return sched_get_current();
}

void task_exit(int status)
{
    sched_exit(status);
}

int task_clone(struct regs *parent_regs, uint32_t flags, uintptr_t stack_ptr,
               int *ptid, int *ctid, uintptr_t tls)
{
    sched_task_t *parent = sched_get_current();
    if (!parent || !parent->proc)
        return -EINVAL;

    struct regs *pregs = parent_regs ? parent_regs : parent->user_regs;
    if (!pregs)
        return -EINVAL;

    const bool is_thread = (flags & CLONE_THREAD) != 0;
    if (stack_ptr >= USER_TOP)
        return -EINVAL;
    if (is_thread && stack_ptr == 0)
        return -EINVAL;
    if ((flags & CLONE_SETTLS) && tls >= USER_TOP)
        return -EINVAL;

    sched_task_t *child = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!child)
        return -ENOMEM;

    uint8_t *kstack = (uint8_t *)kmalloc(TASK_KERNEL_STACK_SIZE);
    if (!kstack)
    {
        kfree(child);
        return -ENOMEM;
    }

    struct regs *cregs = (struct regs *)kmalloc(sizeof(struct regs));
    if (!cregs)
    {
        kfree(kstack);
        kfree(child);
        return -ENOMEM;
    }

    memset(child, 0, sizeof(*child));
    const uint32_t tid = sched_alloc_pid();
    child->pid = tid;
    child->priority = parent->priority;
    child->time_slice = parent->time_slice ? parent->time_slice : 10;
    child->state = TASK_READY;
    child->stack_base = (uintptr_t)kstack;
    child->kernel_stack_top =
        ((uintptr_t)kstack + TASK_KERNEL_STACK_SIZE) & ~(uintptr_t)15;

    *cregs = *pregs;
    cregs->rax = 0; /* clone/fork returns 0 in child */
    if (stack_ptr)
        cregs->rsp = (uint64_t)stack_ptr;
    cregs->cs = GDT_USER_CS;
    cregs->ss = GDT_USER_DS;
    cregs->rflags = (cregs->rflags & ~0x3000ULL) | 0x202ULL;
    child->user_regs = cregs;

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
            kfree(cregs);
            kfree(kstack);
            kfree(child);
            return -ENOMEM;
        }
    }

    /* Signals across clone: inherit the caller's mask, empty pending set. */
    child->sig_blocked = parent->sig_blocked;

    arch_fpu_sync(parent);
    if (is_thread)
        fpu_state_reset(&child->fpu);
    else
        fpu_state_copy(&child->fpu, &parent->fpu);

    child->fs_base = (flags & CLONE_SETTLS) ? (uint64_t)tls : parent->fs_base;
    if (flags & CLONE_CHILD_SETTID)
        child->set_child_tid = ctid;
    if (flags & CLONE_CHILD_CLEARTID)
        child->clear_child_tid = ctid;
    child->esp = prepare_switch_frame(child->kernel_stack_top);

    if ((flags & CLONE_PARENT_SETTID) && ptid)
    {
        const int t = (int)tid;
        (void)copy_to_user(ptid, &t, sizeof(t));
    }

    sched_add_task(child);
    return (int)tid;
}

int task_fork(struct regs *parent_regs)
{
    return task_clone(parent_regs, CLONE_SIGCHLD, 0, NULL, NULL, 0);
}

static int copy_user_vec(char *const vec[], char *kbuf, size_t kbuf_size,
                         char *kvec[], int max_vec)
{
    int n = 0;
    for (;;)
    {
        if (n >= max_vec)
            return -E2BIG;
        char *ustr = NULL;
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

/* Read an executable image from the VFS into a kmalloc buffer. */
static int read_exec_image(const char *path, void **buf_out, size_t *size_out,
                           uid_t *uid_out, gid_t *gid_out,
                           uint16_t *mode_out, uint32_t *mnt_out)
{
    vfs_file_t *file = NULL;
    vfs_stat_t st;
    int rc;

    rc = vfs_open(path, VFS_O_RDONLY, &file);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_permission(file->inode, VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_close(file);
        return errno_from_vfs(rc);
    }

    rc = vfs_stat(file->inode, &st);
    if (rc != VFS_OK)
    {
        vfs_close(file);
        return errno_from_vfs(rc);
    }
    if (st.type != VFS_FILE || st.size == 0 || st.size > EXEC_MAX_FILE_SIZE)
    {
        vfs_close(file);
        return (st.type == VFS_DIR) ? -EISDIR : -ENOEXEC;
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

    uint8_t *buf = (uint8_t *)kmalloc(st.size);
    if (!buf)
    {
        vfs_close(file);
        return -ENOMEM;
    }

    size_t total = 0;
    while (total < st.size)
    {
        size_t chunk = 0;
        rc = vfs_read(file, buf + total, st.size - total, &chunk);
        if (rc != VFS_OK || chunk == 0)
        {
            kfree(buf);
            vfs_close(file);
            return rc != VFS_OK ? errno_from_vfs(rc) : -EIO;
        }
        total += chunk;
    }

    vfs_close(file);
    *buf_out = buf;
    *size_out = total;
    return 0;
}

static int execve_kernel(const char *path, const char *const kargv[], int argc,
                         const char *const kenvp[], int envc)
{
    sched_task_t *cur = sched_get_current();
    if (!cur || !cur->proc || !path || !*path)
        return -EINVAL;

    void *image = NULL;
    size_t image_size = 0;
    uid_t file_uid = 0;
    gid_t file_gid = 0;
    uint16_t file_mode = 0;
    uint32_t mnt_flags = 0;
    int rc = read_exec_image(path, &image, &image_size, &file_uid, &file_gid,
                             &file_mode, &mnt_flags);
    if (rc < 0)
        return rc;

    if (elf64_validate(image, image_size) < 0)
    {
        kfree(image);
        return -ENOEXEC;
    }

    /*
     * Prepare the credential transition (Auth-A K3/K4) before the point of
     * no return, from the executable's VFS security metadata.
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

    phys_addr_t new_dir = paging_create_user_dir();
    if (!new_dir)
    {
        kfree(image);
        cred_put(exec_cred);
        return -ENOMEM;
    }

    const phys_addr_t old_dir = cur->proc->page_dir;
    struct regs frame;
    uintptr_t image_end = 0;
    uintptr_t stack_base = 0;

    sched_de_thread(cur);

    /* exec: caught dispositions become SIG_DFL, ignored ones stay. */
    process_exec_signals(cur->proc);

    if (cur->clear_child_tid)
    {
        int *tidptr = cur->clear_child_tid;
        cur->clear_child_tid = NULL;
        futex_clear_tid(tidptr);
    }

    cur->proc->page_dir = new_dir;
    paging_switch(new_dir);

    rc = elf64_load(image, image_size, path, kargv, argc, kenvp, envc,
                    &frame, &image_end, &stack_base, NULL,
                    exec_cred->uid, exec_cred->euid, exec_cred->gid,
                    exec_cred->egid, exec_secure);
    kfree(image);

    if (rc < 0)
    {
        cur->proc->page_dir = old_dir;
        paging_switch(old_dir);
        paging_destroy_dir(new_dir);
        cred_put(exec_cred);
        return -ENOEXEC;
    }

    /* The new image is loaded: install the narrowed credential. */
    process_exec_cred_commit(cur->proc, exec_cred);

    process_release_mappings(cur->proc, old_dir);
    user_vm_setup(cur->proc, image_end, stack_base, USER_STACK_PAGES);
    if (old_dir)
        paging_destroy_dir(old_dir);

    arch_fpu_exec(cur);
    cur->fs_base = 0;
    arch_write_fs_base(0);

    fd_close_cloexec();
    fd_install_console_std();
    process_comm_from_path(cur->proc->comm, path);

    arch_resume_user_frame(&frame);
    return -1;
}

int task_execve(const char *path, char *const argv[], char *const envp[])
{
    char arg_buf[EXEC_ARG_BUF];
    char env_buf[EXEC_ENV_BUF];
    char *kargv[EXEC_MAX_VEC];
    char *kenvp[EXEC_MAX_VEC];
    int argc = 0;
    int envc = 0;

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

void arch_enter_init(void)
{
    static const char *const init_envp[] = { NULL };
    int argc = 0;
    char *const *argv = boot_init_argv(&argc);

    fd_install_console_std();
    display_install_fd_current();

    int rc = execve_kernel(BOOT_INIT_PATH, (const char *const *)argv, argc,
                           init_envp, 0);
    console_puts("[ERR] failed to exec /init (rc=");
    console_putdec((uint32_t)(-rc));
    console_puts(")\n");
    panic("init exec failed");
}
