// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <cred.h>
#include <security.h>

#include <arch/paging.h>
#include <arch/percpu.h>

#include <kernel/config.h>
#include <kernel/audit.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/token.h>

#include "internal.h"

/** sys_yield - Yield CPU to next process */
intptr_t sys_yield(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    task_yield();
    return 0;
}

/**
 * sys_fork - Create a new process
 *
 * The arch glue publishes the parent's saved user registers in
 * task->user_regs for the duration of the syscall; task_fork() copies that
 * frame into the child (see arch/i386/kernel/task.c).  Architectures
 * without a fork implementation fail with a negative errno.
 */
intptr_t sys_fork(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const task_t *current = task_get_current();
    const int ret = task_fork(current ? current->user_regs : NULL);
    if (ret < 0)
    {
        console_puts("sys_fork: Failed"); console_putc('\n');
        /* task_fork() reports a single failure; it is always resource
         * exhaustion (address space, stack, descriptor table). */
        return -ENOMEM;
    }
    return ret;
}

/** sys_execve - Execute a new program (a0 = path, a1 = argv, a2 = envp) */
intptr_t sys_execve(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    char path_buf[256];

    // Copy path from userspace
    const int plen = strncpy_from_user(path_buf, (const char *)a0, sizeof(path_buf));
    if (plen < 0)
    {
        console_puts("sys_execve: Invalid path"); console_putc('\n');
        return plen;
    }

    /*
     * argv/envp stay user pointers here: task_execve() validates and
     * copies them out of the old address space before it switches to the
     * new one.  It reports a negative errno (-EFAULT/-E2BIG for a bad
     * vector, -ENOENT for a missing image, ...); the historical riscv64
     * executor still reports plain -1 for every failure, which keeps the
     * old -ENOENT result.
     */
    {
        const int rc = task_execve(path_buf, (char *const *)a1,
                                   (char *const *)a2);
        if (rc < 0)
            return rc == -1 ? -ENOENT : rc;
        return rc;
    }
}

/** sys_exit - Terminate current process (a0 = exit status) */
intptr_t sys_exit(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const int status = (int)a0;
    const task_t *current = task_get_current();

    /*
     * Quiet by default: every external command is a fork+exec+exit, so a
     * per-exit line would interleave with the shell prompt.  The init
     * process (PID 1) is the exception worth
     * reporting, and CONFIG_EXIT_TRACE turns it back on for every task.
     */
    if (CONFIG_EXIT_TRACE ||
        (current && current->proc && current->proc->pid == SCHED_INIT_PID))
    {
        console_puts("Process exiting with status: ");
        console_put_hex((uintptr_t)status);
        console_putc('\n');
    }
    task_exit(status);
    // task_exit should never return
    panic("sys_exit returned");
    return -EINVAL; /* unreachable */
}

/** sys_getpid - Get current process ID (thread-group id) */
intptr_t sys_getpid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const task_t *current = task_get_current();
    return (current && current->proc) ? (intptr_t)current->proc->pid : 0;
}

/**
 * sys_gettid - Get the current THREAD's id
 *
 * getpid() reports the thread-group id (the leader's tid), gettid() the
 * unique id of the calling thread.
 */
intptr_t sys_gettid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const task_t *current = task_get_current();
    return current ? (intptr_t)current->pid : 0;
}

/**
 * sys_clone - Create a thread (CLONE_THREAD) or a child process
 *
 * Args: a0 = flags, a1 = user stack pointer, a2 = parent tid out,
 *       a3 = child tid out, a4 = TLS pointer.
 *
 * The child resumes after the syscall with 0 as its result (the parent
 * gets the child's tid), on @a1 when it is non-zero.  Flag validation is
 * the pure process_clone_flags_ok() rule; every user pointer is checked
 * before any task is created.
 */
intptr_t sys_clone(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a5;

    if (a0 > 0xFFFFFFFFULL)
        return -EINVAL;
    const uint32_t flags = (uint32_t)a0;
    const task_t *current = task_get_current();
    int ret;

    if (!current || !current->proc)
        return -ESRCH;
    if (process_clone_flags_ok(flags) < 0)
        return -EINVAL;

    /* Validate every user pointer before creating anything. */
    if ((flags & CLONE_PARENT_SETTID) && a2 != 0 &&
        !paging_user_range_ok(a2, sizeof(int), true))
        return -EFAULT;
    if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) && a3 != 0 &&
        !paging_user_range_ok(a3, sizeof(int), true))
        return -EFAULT;

    /* clone() is fork() with a flag word: the arch glue copies the
     * parent's saved user frame into the child. */
    ret = task_clone(current->user_regs, flags, a1, (int *)a2, (int *)a3, a4);
    if (ret < 0)
        return ret == -1 ? -ENOMEM : ret;
    return ret;
}

/**
 * sys_getcpu - Index of the CPU executing the caller
 *
 * Diagnostic aid for SMP tests: the scheduler may migrate a task, so the
 * value is only a snapshot.
 */
intptr_t sys_getcpu(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return (intptr_t)this_cpu()->index;
}

/**
 * sys_set_tid_address - Record the tid word to clear at thread exit
 *
 * Args: a0 = user int pointer (NULL clears).  Returns the caller's tid,
 * like gettid().  The word is zeroed and its futex waiters woken when the
 * thread exits or execs, the same protocol as CLONE_CHILD_CLEARTID.
 */
intptr_t sys_set_tid_address(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    sched_task_t *current = sched_get_current();
    if (!current)
        return -ESRCH;

    if (a0 != 0 && !paging_user_range_ok(a0, sizeof(int), true))
        return -EFAULT;

    current->clear_child_tid = (int *)a0;
    return (intptr_t)current->pid;
}

/**
 * sys_exit_group - Terminate every thread of the process
 *
 * The process is waitable with @a0 as its status once every thread is
 * gone; the caller never returns.
 */
intptr_t sys_exit_group(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    sched_exit_group((int)a0);
    panic("sys_exit_group returned");
    return -EINVAL; /* unreachable */
}

/**
 * sys_wait - Wait for a child process to exit
 * Args: a0 = pointer to status (or NULL)
 * Returns: PID of exited child, or -ECHILD if there is no child
 */
intptr_t sys_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    int kstatus = 0;
    int pid;

    /*
     * Validate the status pointer BEFORE reaping: a bad pointer must not
     * lose the child's exit status (or the child itself).
     */
    if (a0 != 0 && !paging_user_range_ok(a0, sizeof(int), true))
        return -EFAULT;

    do
    {
        const sched_task_t *cur = sched_get_current();
        if (cur && cur->exit_requested)
            return -EINTR;
        pid = sched_wait_child(&kstatus);
    } while (pid == -2);

    if (pid < 0)
        return -ECHILD;

    if (a0 != 0)
    {
        if (copy_to_user((void *)a0, &kstatus, sizeof(int)) < 0)
            return -EFAULT;
    }

    return pid;
}

/*
 * Credentials (Auth-A A8): the process carries an immutable, refcounted
 * cred_t (real/effective/saved ids, groups and capability sets), and every
 * change is copy-on-write:
 *
 *     cur = cred_current_get();          snapshot
 *     next = cred_prepare(cur);          private copy
 *     ... check and edit next ...
 *     cred_commit(proc, next);           publish
 *
 * getuid/getgid report the REAL ids, geteuid/getegid the effective ones and
 * getcred the whole snapshot.  setuid/setgid follow POSIX.1-2017 (see
 * security_check_setuid_family): with CAP_SETUID/CAP_SETGID any value is
 * allowed and all three ids move, without it only the effective id may
 * move to the real or saved value.
 */
intptr_t sys_getuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    cred_t *cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    const uid_t uid = cred->uid;
    cred_put(cred);
    return (intptr_t)uid;
}

intptr_t sys_geteuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    cred_t *cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    const uid_t uid = cred->euid;
    cred_put(cred);
    return (intptr_t)uid;
}

intptr_t sys_getgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    cred_t *cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    const gid_t gid = cred->gid;
    cred_put(cred);
    return (intptr_t)gid;
}

intptr_t sys_getegid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    cred_t *cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    const gid_t gid = cred->egid;
    cred_put(cred);
    return (intptr_t)gid;
}

intptr_t sys_getgroups(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    cred_t *cred = cred_current_get();
    if (!cred)
        return -ESRCH;

    const uintptr_t size = a0;
    const gid_t *ulist = (const gid_t *)a1;
    const uint32_t n = cred->ngroups;
    intptr_t rc = (intptr_t)n;

    if (size == 0)
    {
        cred_put(cred);
        return rc;
    }
    if (size < n)
    {
        cred_put(cred);
        return -EINVAL;
    }
    if (n > 0)
    {
        if (!ulist || !paging_user_range_ok(a1, n * sizeof(gid_t), true))
        {
            cred_put(cred);
            return -EFAULT;
        }
        if (copy_to_user((void *)ulist, cred->groups,
                         n * sizeof(gid_t)) < 0)
        {
            cred_put(cred);
            return -EFAULT;
        }
    }

    cred_put(cred);
    return rc;
}

/* Shared body of setuid/seteuid/setgid/setegid. */
static intptr_t set_id_common(int which, uintptr_t arg)
{
    process_t *proc = current_proc();
    cred_t *cur;
    cred_t *next;
    int rc;

    if (!proc)
        return -ESRCH;

    uint32_t value;
    rc = arg_to_u32(arg, &value);
    if (rc < 0)
        return rc;

    cur = cred_current_get();
    if (!cur)
        return -ESRCH;

    /* A call that changes nothing is a pure success (POSIX). */
    const int noop =
        (which == SEC_SETUID || which == SEC_SETEUID)
            ? (value == cur->euid || value == cur->uid || value == cur->suid)
            : (value == cur->egid || value == cur->gid || value == cur->sgid);
    if (noop)
    {
        cred_put(cur);
        return 0;
    }

    next = cred_prepare(cur);
    if (!next)
    {
        cred_put(cur);
        return -ENOMEM;
    }

    rc = security_check_setuid_family(cur, which, value, next);
    cred_put(cur);
    if (rc < 0)
    {
        cred_put(next);
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "syscall",
                   "set id denied which=%d value=%u", which, (unsigned)value);
        return rc;
    }

    cred_commit(proc, next);
    return 0;
}

intptr_t sys_setuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return set_id_common(SEC_SETUID, a0);
}

intptr_t sys_seteuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return set_id_common(SEC_SETEUID, a0);
}

intptr_t sys_setgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return set_id_common(SEC_SETGID, a0);
}

intptr_t sys_setegid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return set_id_common(SEC_SETEGID, a0);
}

intptr_t sys_setgroups(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    process_t *proc = current_proc();
    gid_t list[NGROUPS_MAX];
    cred_t *cur;
    cred_t *next;
    uint32_t n;

    if (!proc)
        return -ESRCH;
    if (arg_to_u32(a0, &n) < 0 || n > NGROUPS_MAX)
        return -EINVAL;
    if (n > 0)
    {
        if (!a1 || !paging_user_range_ok(a1, n * sizeof(gid_t), false))
            return -EFAULT;
        if (copy_from_user(list, (const void *)a1, n * sizeof(gid_t)) < 0)
            return -EFAULT;
    }

    cur = cred_current_get();
    if (!cur)
        return -ESRCH;
    if (!cred_has_cap(cur, CAP_SETGID))
    {
        cred_put(cur);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "syscall",
                   "setgroups denied");
        return -EPERM;
    }

    next = cred_prepare(cur);
    cred_put(cur);
    if (!next)
        return -ENOMEM;

    int rc = cred_set_groups(next, list, n);
    if (rc < 0)
    {
        cred_put(next);
        return rc;
    }

    cred_commit(proc, next);
    return 0;
}

intptr_t sys_getcred(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    cred_info_t info;
    cred_t *cred;

    if (!a0 || !paging_user_range_ok(a0, sizeof(info), true))
        return -EFAULT;

    cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    cred_info_from_cred(&info, cred);
    cred_put(cred);

    if (copy_to_user((void *)a0, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_cap_drop(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    process_t *proc = current_proc();
    cred_t *cur;
    cred_t *next;

    if (!proc)
        return -ESRCH;

    cur = cred_current_get();
    if (!cur)
        return -ESRCH;

    next = cred_prepare(cur);
    cred_put(cur);
    if (!next)
        return -ENOMEM;

    /* The three arguments are masks of bits to REMOVE; nothing can grow. */
    cred_cap_drop(next, (cap_t)a0, (cap_t)a1, (cap_t)a2);
    cred_commit(proc, next);
    return 0;
}

intptr_t sys_cap_set_inheritable(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    process_t *proc = current_proc();
    cred_t *cur;
    cred_t *next;

    if (!proc)
        return -ESRCH;

    cur = cred_current_get();
    if (!cur)
        return -ESRCH;

    next = cred_prepare(cur);
    cred_put(cur);
    if (!next)
        return -ENOMEM;

    /* cap_set_inheritable only narrows: mask is intersected with the old
     * set and with permitted. */
    cred_cap_set_inheritable(next, (cap_t)a0);
    cred_commit(proc, next);
    return 0;
}

/*
 * Credential tokens (Auth-A A9, kernel/security/token.c).
 *
 * token_create takes a user cred_spec_t, a flag word and an absolute
 * monotonic deadline.  The deadline is 64-bit and the syscall ABI passes
 * machine words: on i386 it is a2 (low) and a3 (high), on the 64-bit
 * architectures a2 alone.
 */
intptr_t sys_token_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    cred_spec_t spec;
    uint64_t expires_ns;

    (void)a4; (void)a5;

    if (!a0 || !paging_user_range_ok(a0, sizeof(spec), false))
        return -EFAULT;
    if (copy_from_user(&spec, (const void *)a0, sizeof(spec)) < 0)
        return -EFAULT;

#if UINTPTR_MAX > 0xFFFFFFFFu
    expires_ns = (uint64_t)a2;
#else
    expires_ns = ((uint64_t)(uint32_t)a3 << 32) | (uint32_t)a2;
#endif
    return token_create(&spec, (unsigned)a1, expires_ns);
}

intptr_t sys_token_apply(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return token_apply(fd);
}

/*
 * kill(pid, sig): signal a process (see sched_kill_process).
 *
 * The whole rule -- permission by uid (or root), pid 1 and init refused,
 * sig 0 as a probe, sig 9/15 killing the thread group with status 128+sig --
 * lives in kernel/mm/sched.c, next to the task list it must touch under its
 * lock.
 */
intptr_t sys_kill(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int pid, sig;
    if (arg_to_i32(a0, &pid) < 0 || arg_to_i32(a1, &sig) < 0)
        return -EINVAL;
    return sched_kill_process(pid, sig);
}

/*
 * setpgid(pid, pgid) / getpgid(pid) (S3).
 *
 * The process-group rules live in sched_setpgid/sched_getpgid next to the
 * task list; these handlers only narrow the machine words to int.
 */
intptr_t sys_setpgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int pid, pgid;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_i32(a0, &pid) < 0 || arg_to_i32(a1, &pgid) < 0)
        return -EINVAL;
    return sched_setpgid(pid, pgid);
}

intptr_t sys_getpgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int pid;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_i32(a0, &pid) < 0)
        return -EINVAL;
    return sched_getpgid(pid);
}

intptr_t sys_waitpid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int target_pid, options;
    int kstatus = 0;
    int rc;

    (void)a3; (void)a4; (void)a5;
    if (arg_to_i32(a0, &target_pid) < 0 || arg_to_i32(a2, &options) < 0)
        return -EINVAL;
    if (a1 != 0 && !paging_user_range_ok(a1, sizeof(int), true))
        return -EFAULT;

    rc = sched_wait_child_opts(target_pid, &kstatus, options);
    if (rc <= 0)
        return rc;

    if (a1 != 0 && copy_to_user((void *)a1, &kstatus, sizeof(int)) < 0)
        return -EFAULT;
    return rc;
}

/*
 * Thread-local storage descriptors (i386, kernel/tls.h): the architecture
 * owns the LDT and validates the user_desc with the copy helpers.
 */
intptr_t sys_set_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return arch_syscall_set_thread_area(a0);
}

intptr_t sys_get_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return arch_syscall_get_thread_area(a0);
}
