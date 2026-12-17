// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <arch/user.h>

#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/display.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/futex.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/kmsg.h>
#include <kernel/net.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/random.h>
#include <kernel/sched.h>
#include <kernel/service.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include <kernel/user_vm.h>
#include <kernel/utsname.h>
#include <kernel/vfs.h>

// Maximum string length to copy from userspace
#define MAX_USER_STRING 1024

/*
 * Exception-table-protected usercopy helpers.
 *
 * Every user pointer is bounds-checked against arch_user_limit() in O(1)
 * (preventing wraparound or kernel-half access), then copied through the
 * per-arch .ex_table-protected raw routine so a concurrent munmap/mprotect
 * from a sibling thread produces -EFAULT cleanly instead of a kernel panic.
 */

int copy_from_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    if (!dest || !src || !paging_user_range_in_bounds((uintptr_t)src, n))
        return -EFAULT;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_usercopy_raw(dest, src, n);
    arch_user_access_end(old);
    return rc < 0 ? -EFAULT : 0;
}

int copy_to_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    if (!dest || !src || !paging_user_range_in_bounds((uintptr_t)dest, n))
        return -EFAULT;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_usercopy_raw(dest, src, n);
    arch_user_access_end(old);
    return rc < 0 ? -EFAULT : 0;
}

int strncpy_from_user(char *dest, const char *src, size_t n)
{
    if (!dest || !src || n == 0)
        return -EFAULT;

    const uintptr_t base = (uintptr_t)src;
    const uintptr_t ulimit = arch_user_limit();
    if (base >= ulimit)
        return -EFAULT;

    const size_t avail = (size_t)(ulimit - base);
    const size_t limit = (n < avail) ? n : avail;

    const uintptr_t old = arch_user_access_begin();
    const int rc = arch_strncpy_from_user_raw(dest, src, limit);
    arch_user_access_end(old);

    if (rc == -1)
        return -EFAULT;
    if (rc == -2)
    {
        /* Hit user/kernel boundary before NUL -> EFAULT; hit caller cap -> ENAMETOOLONG. */
        if (limit < n)
            return -EFAULT;
        return -ENAMETOOLONG;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Syscall implementations                                             */
/* ------------------------------------------------------------------ */

/**
 * sys_print - Write a string to the console
 * Args: a0 = string pointer (a1/a2 were the old color/newline hints and
 * are ignored, as before)
 */
static intptr_t sys_print(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char buf[MAX_USER_STRING];

    // Copy string from userspace with bounds checking
    const int len = strncpy_from_user(buf, (const char *)a0, MAX_USER_STRING);
    if (len < 0)
    {
        if (len == -ENAMETOOLONG)
        {
            console_puts(buf);
            return 0;
        }
        console_puts("sys_print: Invalid user string"); console_putc('\n');
        return len;
    }
    console_puts(buf);
    return 0;
}

/** sys_clear - Clear the screen (platform hook) */
static intptr_t sys_clear(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    arch_syscall_clear_console();
    return 0;
}

/** sys_yield - Yield CPU to next process */
static intptr_t sys_yield(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_fork(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_execve(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_exit(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const int status = (int)a0;
    const task_t *current = task_get_current();

    /*
     * Quiet by default: every external command is a fork+exec+exit, so a
     * per-exit line would interleave with the shell prompt.  The init
     * process (the first user task, init_pid()) is the exception worth
     * reporting, and CONFIG_EXIT_TRACE turns it back on for every task.
     */
    if (CONFIG_EXIT_TRACE ||
        (current && current->proc && current->proc->pid == init_pid()))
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
static intptr_t sys_getpid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_gettid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_clone(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_getcpu(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return (intptr_t)this_cpu()->index;
}

/**
 * sys_futex - Wait on / wake a user-space lock word
 *
 * Args: a0 = word address, a1 = operation, a2 = expected value / wake
 * count, a3 = timeout (or requeue address), a4 = second address, a5 =
 * bitset for the *_BITSET operations.  The implementation and the full
 * ABI notes live in kernel/ipc/futex.c and kernel/include/kernel/futex.h.
 */
static intptr_t sys_futex(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    return futex_syscall(a0, a1, a2, a3, a4, a5);
}

/**
 * sys_set_tid_address - Record the tid word to clear at thread exit
 *
 * Args: a0 = user int pointer (NULL clears).  Returns the caller's tid,
 * like gettid().  The word is zeroed and its futex waiters woken when the
 * thread exits or execs, the same protocol as CLONE_CHILD_CLEARTID.
 */
static intptr_t sys_set_tid_address(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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
static intptr_t sys_exit_group(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    sched_exit_group((int)a0);
    panic("sys_exit_group returned");
    return -EINVAL; /* unreachable */
}

/** sys_sleep - Sleep for n ticks (a0 = ticks) */
static intptr_t sys_sleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (a0 > 0x7FFFFFFFu)
        return -EINVAL;
    sched_sleep((uint32_t)a0);
    return 0;
}

/** sys_reboot - Reboot the system (root only) */
static intptr_t sys_reboot(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    const task_t *current = task_get_current();
    if (!current || !current->proc || current->proc->uid != 0)
        return -EPERM;
#if CONFIG_KMSG
    kmsg_emit("System rebooting...\n", 0x0F);
#endif
    arch_syscall_reboot();
    return 0;
}

/**
 * sys_shutdown - Power the system off (root only)
 */
static intptr_t sys_shutdown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    const task_t *current = task_get_current();
    if (!current || !current->proc || current->proc->uid != 0)
        return -EPERM;
#if CONFIG_KMSG
    kmsg_emit("System shutting down...\n", 0x0F);
#endif
    arch_syscall_shutdown();

    /* Only reached when the platform has no usable shutdown path. */
    return -ENOSYS;
}

/**
 * sys_wait - Wait for a child process to exit
 * Args: a0 = pointer to status (or NULL)
 * Returns: PID of exited child, or -ECHILD if there is no child
 */
static intptr_t sys_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2,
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

/**
 * sys_dmesg - Read the kernel log ring buffer
 * Args: a0 = user buffer, a1 = capacity
 * Returns: number of bytes copied (including terminator) or a negative errno
 */
static intptr_t sys_dmesg(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char *ubuf = (char *)a0;
    const size_t cap = (size_t)a1;

#if !CONFIG_KMSG
    (void)ubuf; (void)cap;
    return -ENOSYS;
#else
    const task_t *current = task_get_current();
    if (!current || !current->proc || current->proc->uid != 0)
        return -EPERM;

    if (!ubuf)
        return -EFAULT;
    if (cap <= 1 || cap > 0x7FFFFFFFu)
        return -EINVAL;

    /*
     * Allocate a bounce buffer on demand (or serialize access) and reserve
     * 1 byte for the NUL terminator so copy_to_user() NEVER exceeds @cap.
     */
    size_t want = cap - 1;
    if (want > KMSG_CAPACITY)
        want = KMSG_CAPACITY;

    char *kbuf = (char *)kmalloc(want + 1);
    if (!kbuf)
        return -ENOMEM;

    const size_t n = kmsg_read(kbuf, want, NULL);
    kbuf[n] = '\0';

    const int rc = copy_to_user(ubuf, kbuf, n + 1);
    kfree(kbuf);
    if (rc < 0)
        return -EFAULT;

    return (intptr_t)n;
#endif
}

/**
 * sys_read - Read one key
 * Args: a0 = destination buffer, a1 = size (must be >= 1)
 * Returns: 1 on success, or a negative errno (including -ENODEV when the
 * platform has no input source)
 */
static intptr_t sys_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char *buf = (char *)a0;
    const int max = (int)a1;

    if (!buf)
        return -EFAULT;
    if (max <= 0)
        return -EINVAL;

    /* Reject a bad destination before consuming a key. */
    if (!paging_user_range_ok(a0, 1, true))
        return -EFAULT;

    char c = 0;
    for (;;)
    {
        const sched_task_t *cur = sched_get_current();
        if (cur && cur->exit_requested)
            return -EINTR;
        const int got = arch_syscall_getchar();
        if (got < 0)
            return -ENODEV; // no input source on this platform
        if (got > 0)
        {
            c = (char)got;
            break;
        }
        task_yield();
    }

    /* No raw dereference: the range is validated again at store time. */
    if (copy_to_user(buf, &c, 1) < 0)
        return -EFAULT;
    return 1;
}

/*
 * File descriptors are small non-negative integers indexing the per-process
 * descriptor table (kernel/fs/fd.c).  The object handle behind an fd -- with
 * its slot generation -- is internal to that layer, so fds are reused like
 * POSIX ones and userland never sees a generation.
 *
 * This layer only validates/copies user arguments and forwards to fd_*
 * (kernel/fs/fd.c), which owns descriptor lifetime and VFS access.
 */
static intptr_t sys_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    uint32_t flags = (uint32_t)a1;
    const uint32_t fd_flags = flags & (FD_O_CLOEXEC | FD_O_NONBLOCK);
    int fd;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;

    /*
     * O_CLOEXEC and O_NONBLOCK are descriptor flags, not VFS open flags:
     * strip them before the VFS sees the mode, then record them on the
     * new descriptor through fcntl.
     */
    flags &= ~(FD_O_CLOEXEC | FD_O_NONBLOCK);

    /* No flags means read-only, the only mode the read-only VFS needs. */
    if (flags == 0)
        flags = VFS_O_RDONLY;

    fd = fd_open(path, flags);
    if (fd >= 0)
    {
        if (fd_flags & FD_O_CLOEXEC)
            fd_fcntl(fd, FD_F_SETFD, FD_CLOEXEC);
        if (fd_flags & FD_O_NONBLOCK)
            fd_fcntl(fd, FD_F_SETFL, FD_O_NONBLOCK);
    }
    return fd;
}

#define IO_BOUNCE_CHUNK 512u

static intptr_t sys_readfd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    uint8_t *ubuf = (uint8_t *)a1;
    const size_t total_req = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];
    size_t total_done = 0;

    if (!paging_user_range_in_bounds(a1, total_req))
        return -EFAULT;

    while (total_done < total_req)
    {
        size_t chunk = total_req - total_done;
        size_t got = 0;

        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);

        const int rc = fd_read(fd, kbuf, chunk, &got);
        if (rc < 0)
            return total_done > 0 ? (intptr_t)total_done : rc;
        if (got == 0)
            break;

        if (copy_to_user(ubuf + total_done, kbuf, got) < 0)
            return total_done > 0 ? (intptr_t)total_done : -EFAULT;

        total_done += got;
        /* Stop immediately on short read (pipes/console/IPC/EOF). */
        if (got < chunk)
            break;
    }

    return (intptr_t)total_done;
}

static intptr_t sys_writefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    const uint8_t *ubuf = (const uint8_t *)a1;
    const size_t total_req = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];
    size_t total_done = 0;

    if (!paging_user_range_in_bounds(a1, total_req))
        return -EFAULT;

    while (total_done < total_req)
    {
        size_t chunk = total_req - total_done;
        size_t wrote = 0;

        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);

        if (copy_from_user(kbuf, ubuf + total_done, chunk) < 0)
            return total_done > 0 ? (intptr_t)total_done : -EFAULT;

        const int rc = fd_write(fd, kbuf, chunk, &wrote);
        if (rc < 0)
            return total_done > 0 ? (intptr_t)total_done : rc;

        total_done += wrote;
        if (wrote < chunk)
            break;
    }

    return (intptr_t)total_done;
}

static intptr_t sys_closefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_close((int)a0);
}

/**
 * sys_readdir - Read one directory entry
 * Args: a0 = fd, a1 = name buffer, a2 = capacity
 * Returns: 0 on success, -ENOENT at the end of the directory, or another
 * negative errno
 */
static intptr_t sys_readdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    char *uname = (char *)a1;
    size_t cap = (size_t)a2;
    char name[VFS_NAME_MAX + 1];
    size_t len;

    if (cap > sizeof(name))
        cap = sizeof(name);

    if (!paging_user_range_ok(a1, cap, true))
        return -EFAULT;

    {
        const int rc = fd_readdir(fd, name, (size_t)cap);

        if (rc < 0)
            return rc;
    }

    len = strlen(name) + 1;
    if (copy_to_user(uname, name, len) < 0)
        return -EFAULT;
    return 0;
}

/**
 * sys_stat - Stat a path
 * Args: a0 = path, a1 = struct mupix_stat *
 * Returns: 0 on success or a negative errno
 */
static intptr_t sys_stat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    struct mupix_stat st;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    if (!paging_user_range_ok(a1, sizeof(st), true))
        return -EFAULT;
    {
        const int rc = fd_stat_path(path, &st);

        if (rc < 0)
            return rc;
    }
    if (copy_to_user((void *)a1, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

static intptr_t sys_unlink(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    return fd_unlink_path(path);
}

/*
 * mkdir(path): the mode argument is not part of this ABI yet.  FAT32 has
 * no permission bits, so there is nothing to forward; a1 is ignored.
 */
static intptr_t sys_mkdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    return fd_mkdir_path(path);
}

/*
 * Working directory (task A2).
 *
 *   50 chdir(path)       -> 0, or a negative errno
 *   51 getcwd(buf, size) -> 0, or -ERANGE (-EFAULT for a bad buffer)
 *   52 fchdir(fd)        -> -ENOTSUP after validating the descriptor
 *
 * chdir stores the CANONICAL normalized path, so getcwd always returns
 * an absolute path with no "." or ".." components.  The path argument is
 * resolved against the current cwd first, exactly like the fd layer
 * resolves open/stat/unlink/mkdir paths.
 */
static intptr_t sys_chdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    char resolved[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    task_t *current;
    int rc;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;

    rc = vfs_path_from_cwd(path, resolved, sizeof(resolved));
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_lookup(resolved, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);
    if (inode->type != VFS_DIR)
    {
        vfs_inode_dereference(inode);
        return -ENOTDIR;
    }
    rc = vfs_permission(inode, VFS_MAY_EXEC);
    vfs_inode_dereference(inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    current = task_get_current();
    if (!current || !current->proc)
        return -ESRCH;
    if (strlen(resolved) + 1 > sizeof(current->proc->cwd))
        return -ENAMETOOLONG;
    {
        uint32_t flags;
        spin_lock_irqsave(&current->proc->cwd_lock, &flags);
        strcpy(current->proc->cwd, resolved);
        spin_unlock_irqrestore(&current->proc->cwd_lock, flags);
    }
    return 0;
}

static intptr_t sys_getcwd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char *buf = (char *)a0;
    const size_t size = (size_t)a1;
    task_t *current = task_get_current();
    char snapshot[VFS_PATH_MAX];
    size_t len;

    if (!buf)
        return -EFAULT;

    if (current && current->proc)
    {
        uint32_t flags;
        spin_lock_irqsave(&current->proc->cwd_lock, &flags);
        strcpy(snapshot, current->proc->cwd[0] ? current->proc->cwd : "/");
        spin_unlock_irqrestore(&current->proc->cwd_lock, flags);
    }
    else
    {
        strcpy(snapshot, "/");
    }

    len = strlen(snapshot) + 1;
    if (size < len)
        return -ERANGE;
    if (copy_to_user(buf, snapshot, len) < 0)
        return -EFAULT;
    return 0;
}

static intptr_t sys_fchdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_fchdir((int)a0);
}

/*
 * openat(dirfd, path, flags, mode) - the path-based open with an explicit
 * directory descriptor.
 *
 * Only AT_FDCWD is meaningful: the VFS resolves relative paths against
 * the caller's cwd and keeps no path per inode, so a real directory fd
 * cannot be turned back into a path (fchdir has the same limit).  Any
 * other dirfd is -EBADF.  mode is ignored, like mkdir's.
 */
static intptr_t sys_openat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 != (intptr_t)AT_FDCWD && (int32_t)a0 != AT_FDCWD)
        return -EBADF;
    /* Reject upper-bit garbage on 64-bit targets unless sign-extended AT_FDCWD. */
    if ((intptr_t)a0 != (intptr_t)AT_FDCWD && a0 != (uintptr_t)(uint32_t)AT_FDCWD)
        return -EBADF;

    return sys_open(a1, a2, 0, 0, 0, 0);
}

/*
 * uname(struct mupix_utsname *) - system identification.
 *
 * The struct is six 65-byte fields (kernel/utsname.h), all zero-filled
 * before the strings are copied, so no kernel stack bytes reach the user
 * buffer through the padding.
 */
static intptr_t sys_uname(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    struct mupix_utsname u;

    if (!a0)
        return -EFAULT;
    if (!paging_user_range_ok(a0, sizeof(u), true))
        return -EFAULT;

    mupix_utsname_build(&u);
    if (copy_to_user((void *)a0, &u, sizeof(u)) < 0)
        return -EFAULT;
    return 0;
}

/*
 * Credentials: the task carries only an effective uid/gid (see sched.h).
 * setuid/setgid follow the simplified rule in sched_task_setuid/gid:
 * root may set anything, anyone else may only re-set their own value, so
 * dropping from 0 is irreversible.
 */
static intptr_t sys_getuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const task_t *current = task_get_current();
    return (current && current->proc) ? (intptr_t)current->proc->uid : 0;
}

static intptr_t sys_getgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const task_t *current = task_get_current();
    return (current && current->proc) ? (intptr_t)current->proc->gid : 0;
}

static intptr_t sys_setuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    task_t *current = task_get_current();
    if (!current)
        return -ESRCH;
    if (a0 > 0xFFFFFFFFULL)
        return -EINVAL;
    return sched_task_setuid(current, (uint32_t)a0) == 0 ? 0 : -EPERM;
}

static intptr_t sys_setgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    task_t *current = task_get_current();
    if (!current)
        return -ESRCH;
    if (a0 > 0xFFFFFFFFULL)
        return -EINVAL;
    return sched_task_setgid(current, (uint32_t)a0) == 0 ? 0 : -EPERM;
}

static intptr_t sys_ps(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    sched_dump();
    return 0;
}

static intptr_t sys_meminfo(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    const pmm_stats_t stats = pmm_get_stats();

    console_puts("Physical memory limit: ");
    console_put_hex((uintptr_t)pmm_max_phys());
    console_puts("\n");

    console_puts("Total frames: ");
    console_putdec((uint32_t)stats.total_frames);
    console_puts("\n");

    console_puts("Used frames:  ");
    console_putdec((uint32_t)stats.used_frames);
    console_puts("\n");

    console_puts("Free frames:  ");
    console_putdec((uint32_t)stats.free_frames);
    console_puts(" (");
    console_putdec((uint32_t)((stats.free_frames * PMM_FRAME_SIZE) / 1024));
    console_puts(" KiB)\n");

    /* Only mention the unmanaged tail when there actually is one. */
    if (stats.unmanaged_bytes > 0)
    {
        console_puts("Unmanaged:    ");
        console_putdec((uint32_t)(stats.unmanaged_bytes / 1024));
        console_puts(" KiB (above the direct map)\n");
    }

    return 0;
}

/*
 * IPC syscalls.
 *
 *   28 endpoint_create()
 *   29 send(ep, m0, m1, m2, m3, cap)
 *   30 recv(ep, buf, cap_out)
 *   31 call(ep, m0, m1, m2, m3, out_buf)
 *   32 reply(m0, m1, m2, m3)
 *
 * On i386: eax = number, ebx/ecx/edx/esi/edi/ebp = a0..a5.  send/call use
 * all six (ebp carries the last argument); recv uses three; reply four.
 * On riscv64: a7 = number, a0..a5 = arguments.
 */
static intptr_t sys_endpoint_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_ipc(ipc_endpoint_create());
}

static intptr_t sys_send(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    return errno_from_ipc(ipc_send((int)a0, a1, a2, a3, a4, a5));
}

static intptr_t sys_recv(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return errno_from_ipc(ipc_recv((int)a0, (uintptr_t *)a1, (int *)a2));
}

static intptr_t sys_call(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    return errno_from_ipc(ipc_call((int)a0, a1, a2, a3, a4, (uintptr_t *)a5));
}

static intptr_t sys_reply(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;
    return errno_from_ipc(ipc_reply(a0, a1, a2, a3));
}

/*
 * IPC-3 syscalls.
 *
 *   33 shm_create(size)          -> fd or -1
 *   34 shm_map(fd, vaddr, flags) -> 0 or -1
 *   35 shm_unmap(vaddr)          -> 0 or -1
 *   36 restrict(fd, mask)        -> new fd or -1
 *
 * All fit in the three-argument user wrapper.  On i386: eax = number,
 * ebx/ecx/edx = a0..a2.  On riscv64: a7 = number, a0..a2.
 */
static intptr_t sys_shm_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_shmem(shm_create((size_t)a0));
}

static intptr_t sys_shm_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return errno_from_shmem(shm_map((int)a0, a1, (uint32_t)a2));
}

static intptr_t sys_shm_unmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_shmem(shm_unmap(a0));
}

static intptr_t sys_restrict(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_restrict((int)a0, (uint32_t)a1);
}

/*
 * getrandom(buf, len): fill a user buffer from the kernel CSPRNG.
 *
 * len is capped at MAX_RANDOM_REQUEST (a short buffer keeps the kernel
 * stack small and bounds the work one syscall can do).  The whole range
 * is validated up front so a bad pointer cannot produce a partial fill;
 * the bytes are then generated and copied in small chunks, each through
 * copy_to_user() (which brackets SUM on riscv64).
 */
#define MAX_RANDOM_REQUEST 4096
#define RANDOM_CHUNK 256

static intptr_t sys_getrandom(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    uint8_t *ubuf = (uint8_t *)a0;
    size_t len = (size_t)a1;
    uint8_t tmp[RANDOM_CHUNK];
    size_t done = 0;

    if (len == 0)
        return 0;
    if (len > MAX_RANDOM_REQUEST)
        len = MAX_RANDOM_REQUEST;

    if (!paging_user_range_ok(a0, len, true))
        return -EFAULT;

    while (done < len)
    {
        size_t chunk = len - done;

        if (chunk > sizeof(tmp))
            chunk = sizeof(tmp);

        random_bytes(tmp, chunk);

        if (copy_to_user(ubuf + done, tmp, chunk) < 0)
        {
            memset_explicit(tmp, 0, sizeof(tmp));
            return done > 0 ? (intptr_t)done : -EFAULT;
        }

        done += chunk;
    }

    memset_explicit(tmp, 0, sizeof(tmp));
    return (intptr_t)done;
}

/*
 * Address-space syscalls (kernel/mm/user_vm.c).
 *
 * brk is POSIX-style: it never reports an error, an out-of-range request
 * simply leaves the break where it was.  mmap/munmap/mprotect return a
 * negative errno directly.
 */
static intptr_t sys_brk(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return user_brk(a0);
}

static intptr_t sys_mmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    /* Reject 64-bit upper-bit truncation bypasses on offset/fd/prot/flags. */
    if (a5 != 0)
        return -EINVAL;
    if (a2 > 0xFFFFFFFFULL || a3 > 0xFFFFFFFFULL)
        return -EINVAL;
    const intptr_t fd_full = (intptr_t)a4;
    if (fd_full >= 0)
        return -ENODEV;
    if (fd_full != -1 && (int32_t)a4 != -1)
        return -EBADF;
    return user_mmap((void *)a0, (size_t)a1, (int)a2, (int)a3, -1, 0);
}

static intptr_t sys_munmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return user_munmap((void *)a0, (size_t)a1);
}

static intptr_t sys_mprotect(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return user_mprotect((void *)a0, (size_t)a1, (int)a2);
}

/*
 * POSIX descriptor/IO surface (42..49, kernel/fs/fd.c).
 *
 * These only validate/copy user arguments and forward; the fd layer owns
 * descriptor lifetime, offset and pipe semantics.
 */
static intptr_t sys_lseek(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    const intptr_t off = (intptr_t)a1;
    if (off < -0x7FFFFFFFLL - 1 || off > 0x7FFFFFFFLL)
        return -EINVAL;
    return fd_lseek((int)a0, (int)off, (int)a2);
}

static intptr_t sys_fstat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    struct mupix_stat st;
    int rc;

    if (!paging_user_range_ok(a1, sizeof(st), true))
        return -EFAULT;

    rc = fd_fstat((int)a0, &st);
    if (rc < 0)
        return rc;

    if (copy_to_user((void *)a1, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

static intptr_t sys_dup(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_dup((int)a0);
}

static intptr_t sys_dup2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return fd_dup2((int)a0, (int)a1);
}

static intptr_t sys_dup3(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return fd_dup3((int)a0, (int)a1, (int)a2);
}

static intptr_t sys_pipe2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    int fds[2];
    int rc;

    /* Validate before creating anything: a bad pointer must leak nothing. */
    if (!paging_user_range_ok(a0, sizeof(fds), true))
        return -EFAULT;

    rc = fd_pipe2(fds, (int)a1);
    if (rc < 0)
        return rc;

    if (copy_to_user((void *)a0, fds, sizeof(fds)) < 0)
    {
        /* The user will never see the descriptors: close both. */
        fd_close(fds[0]);
        fd_close(fds[1]);
        return -EFAULT;
    }
    return 0;
}

static intptr_t sys_getdents64(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    void *ubuf = (void *)a1;
    size_t cap = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];

    if (cap > sizeof(kbuf))
        cap = sizeof(kbuf);
    if (!paging_user_range_ok(a1, cap, true))
        return -EFAULT;

    const intptr_t rc = fd_getdents64(fd, kbuf, cap);
    if (rc <= 0)
        return rc;

    if (copy_to_user(ubuf, kbuf, (size_t)rc) < 0)
        return -EFAULT;
    return rc;
}

static intptr_t sys_fcntl(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return fd_fcntl((int)a0, (int)a1, (int)a2);
}

/*
 * Display object (task D3).  The capability is an ordinary fd; the display
 * layer validates it and every user pointer.
 *
 *   55 display_info(fd, out)          struct mupix_display_info { w,h,pitch,bpp }
 *   56 display_map(fd, vaddr, write)  map the fb frames as a shm VMA
 *   57 display_flush(fd, x, y, w, h)  clamp and push to the display
 *   58 display_read_input(fd, buf, n) blocking console input, one byte
 */
static intptr_t sys_display_info(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return display_info((int)a0, (struct mupix_display_info *)a1);
}

static intptr_t sys_display_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return display_map((int)a0, a1, (int)a2);
}

static intptr_t sys_display_flush(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a5;
    return display_flush((int)a0, (int)a1, (int)a2, (int)a3, (int)a4);
}

static intptr_t sys_display_read_input(uintptr_t a0, uintptr_t a1,
                                       uintptr_t a2, uintptr_t a3,
                                       uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return display_read_input((int)a0, (char *)a1, (int)a2);
}

/*
 * POSIX time (kernel/time/timekeeper.c).
 *
 * The argument structs are two int64 fields (16 bytes) on both arches,
 * the same layout as the futex timeout.  Every pointer is validated
 * before use: NULL or unmapped is -EFAULT; an unknown clock id or a
 * malformed timespec is -EINVAL.  Sleeps are not interruptible yet, so
 * a completed nanosleep always reports a zero remainder.
 */
static intptr_t sleep_relative(int64_t sec, int64_t nsec, uintptr_t rem)
{
    uint64_t ticks;

    if (time_timespec_to_ticks(sec, nsec, &ticks) != 0)
        return -EINVAL;

    /* Validate the remainder buffer BEFORE sleeping: a bad pointer must
     * not cost the caller its sleep. */
    if (rem != 0 &&
        !paging_user_range_ok(rem, sizeof(mupix_timespec_t), true))
        return -EFAULT;

    if (ticks > 0)
        sched_sleep((uint32_t)ticks);

    if (rem != 0)
    {
        const mupix_timespec_t zero = {0, 0};

        if (copy_to_user((void *)rem, &zero, sizeof(zero)) < 0)
            return -EFAULT;
    }

    return 0;
}

/* 65 clock_gettime(clockid, tp) */
static intptr_t sys_clock_gettime(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t ts;

    if (time_clock_class((int)a0) == TIME_CLOCK_NONE)
        return -EINVAL;
    if (a1 == 0 || !paging_user_range_ok(a1, sizeof(ts), true))
        return -EFAULT;

    const int64_t ns = time_clock_ns((int)a0);

    if (ns < 0)
        return -EINVAL;

    time_ns_to_timespec((uint64_t)ns, &ts);

    if (copy_to_user((void *)a1, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

/* 66 clock_getres(clockid, tp): tp may be NULL (POSIX). */
static intptr_t sys_clock_getres(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t ts;

    if (time_clock_class((int)a0) == TIME_CLOCK_NONE)
        return -EINVAL;
    if (a1 == 0)
        return 0;
    if (!paging_user_range_ok(a1, sizeof(ts), true))
        return -EFAULT;

    time_ns_to_timespec(time_clock_resolution_ns(), &ts);

    if (copy_to_user((void *)a1, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

/* 67 gettimeofday(tv, tz): tz is obsolete, only NULL is accepted. */
static intptr_t sys_gettimeofday(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timeval_t tv;
    int64_t ns;

    if (a1 != 0)
        return -EINVAL;
    if (a0 == 0 || !paging_user_range_ok(a0, sizeof(tv), true))
        return -EFAULT;

    ns = time_realtime_ns();
    if (ns < 0)
        ns = 0;

    tv.sec = ns / 1000000000LL;
    tv.usec = (ns % 1000000000LL) / 1000LL;

    if (copy_to_user((void *)a0, &tv, sizeof(tv)) < 0)
        return -EFAULT;
    return 0;
}

/* 68 nanosleep(req, rem) */
static intptr_t sys_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    mupix_timespec_t req;

    if (a0 == 0 || !paging_user_range_ok(a0, sizeof(req), false))
        return -EFAULT;
    if (copy_from_user(&req, (const void *)a0, sizeof(req)) < 0)
        return -EFAULT;

    return sleep_relative(req.sec, req.nsec, a1);
}

/* 69 clock_nanosleep(clockid, flags, req, rem) */
static intptr_t sys_clock_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;

    const int clockid = (int)a0;
    const int flags = (int)a1;
    mupix_timespec_t req;

    /* POSIX requires at least these two; the sub-tick clocks are not
     * part of this call's contract. */
    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC)
        return -EINVAL;
    if (flags & ~TIMER_ABSTIME)
        return -EINVAL;

    if (a2 == 0 || !paging_user_range_ok(a2, sizeof(req), false))
        return -EFAULT;
    if (copy_from_user(&req, (const void *)a2, sizeof(req)) < 0)
        return -EFAULT;

    if (!(flags & TIMER_ABSTIME))
        return sleep_relative(req.sec, req.nsec, a3);

    /* Absolute: rem is unused (POSIX).  A deadline in the past returns
     * immediately. */
    uint64_t target_ns;

    if (time_timespec_to_ns(req.sec, req.nsec, &target_ns) != 0)
        return -EINVAL;

    int64_t now_ns = time_clock_ns(clockid);

    if (now_ns < 0)
        now_ns = 0;
    if (target_ns <= (uint64_t)now_ns)
        return 0;

    const uint64_t delta = target_ns - (uint64_t)now_ns;
    const uint64_t max_delta = (uint64_t)0x7FFFFFFFu * (uint64_t)MUPIX_TICK_NS;
    if (delta > max_delta)
        return -EINVAL;

    const uint64_t ticks = (delta + (uint64_t)MUPIX_TICK_NS - 1) /
                           (uint64_t)MUPIX_TICK_NS;

    if (ticks > (uint64_t)0x7FFFFFFF)
        return -EINVAL;

    sched_sleep((uint32_t)ticks);
    return 0;
}

/*
 * Temporary network interface (70..71) until a socket API exists.
 *
 *   70 net_resolve(name, ip_out)      DNS A lookup, 4 bytes written
 *   71 net_ping(ip, seq, rtt_out)     synchronous ICMP echo, RTT in ns
 *
 * Both validate every user pointer before doing anything.  A missing net
 * device is -ENODEV (the ping program reports that clearly); a ping with
 * no reply is -ETIMEDOUT, the existing bounded-wait result.
 */
static intptr_t sys_net_resolve(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char name[NET_DNS_MAX_NAME];
    uint32_t ip = 0;
    int rc;

    if (a1 == 0 || !paging_user_range_ok(a1, sizeof(ip), true))
        return -EFAULT;
    {
        const int nrc = strncpy_from_user(name, (const char *)a0, sizeof(name));
        if (nrc < 0)
            return nrc;
    }

    rc = dns_resolve(name, &ip);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)a1, &ip, sizeof(ip)) < 0)
        return -EFAULT;
    return 0;
}

static intptr_t sys_net_ping(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    uint32_t rtt = 0;
    int rc;

    if (!net_first())
        return -ENODEV;
    if (a2 != 0 && !paging_user_range_ok(a2, sizeof(rtt), true))
        return -EFAULT;

    rc = net_ping((uint32_t)a0, (uint16_t)a1, a2 ? &rtt : NULL);
    if (rc != 0)
        return -ETIMEDOUT;
    if (a2 != 0 && copy_to_user((void *)a2, &rtt, sizeof(rtt)) < 0)
        return -EFAULT;
    return 0;
}

/*
 * Experimental TCP client (72..75), the same temporary interface as
 * 70/71 until a socket API exists.  There is one kernel-global
 * connection; every user buffer is validated before it is touched and
 * copied through a small kernel bounce buffer.
 *
 *   72 net_connect(ip, port)           -> 0 or -errno
 *   73 net_send(buf, len)              -> bytes or -errno
 *   74 net_recv(buf, max, timeout)     -> bytes or -errno
 *   75 net_disconnect()                -> 0
 */
#define NET_IO_CHUNK 512

static uint32_t tcp_owner_pid;

static int tcp_caller_authorized(void)
{
    process_t *p = current_proc();

    if (!p)
        return 0;
    if (p->uid == 0)
        return 1;
    const uint32_t owner = __atomic_load_n(&tcp_owner_pid, __ATOMIC_ACQUIRE);
    return owner != 0 && owner == p->pid;
}

static intptr_t sys_net_connect(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    process_t *p = current_proc();
    int rc;

    (void)a2; (void)a3; (void)a4; (void)a5;

    if (!p)
        return -ESRCH;
    if (!net_first())
        return -ENODEV;

    /*
     * Only one global kernel TCP connection exists: do not let an
     * unprivileged process hijack or tear down another process's active
     * connection.
     */
    const uint32_t owner = __atomic_load_n(&tcp_owner_pid, __ATOMIC_ACQUIRE);
    if (p->uid != 0 && owner != 0 && owner != p->pid &&
        tcp_state() != NET_TCP_CLOSED)
        return -EACCES;

    rc = tcp_connect((uint32_t)a0, (uint16_t)a1,
                     NET_TCP_CONNECT_TIMEOUT_TICKS);
    if (rc == 0)
        __atomic_store_n(&tcp_owner_pid, p->pid, __ATOMIC_RELEASE);
    return rc;
}

static intptr_t sys_net_send(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    if (!tcp_caller_authorized())
        return -EACCES;

    const uint8_t *ubuf = (const uint8_t *)a0;
    if (a1 > 0x7FFFFFFFu)
        return -EINVAL;
    uint32_t len = (uint32_t)a1;
    uint8_t kbuf[NET_IO_CHUNK];
    uint32_t done = 0;

    if (len == 0)
        return 0;
    if (!ubuf)
        return -EFAULT;
    if (!paging_user_range_ok(a0, len, false))
        return -EFAULT;

    while (done < len)
    {
        uint32_t n = len - done;
        int rc;

        if (n > sizeof(kbuf))
            n = sizeof(kbuf);
        if (copy_from_user(kbuf, ubuf + done, n) < 0)
            return done ? (intptr_t)done : -EFAULT;

        rc = tcp_send(kbuf, n);
        if (rc < 0)
            return done ? (intptr_t)done : rc;
        if ((uint32_t)rc != n)
            return done ? (intptr_t)done : -EIO;
        done += n;
    }
    return (intptr_t)done;
}

static intptr_t sys_net_recv(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if (!tcp_caller_authorized())
        return -EACCES;

    uint8_t *ubuf = (uint8_t *)a0;
    if (a1 > 0x7FFFFFFFu)
        return -EINVAL;
    uint32_t max = (uint32_t)a1;
    uint8_t kbuf[NET_IO_CHUNK];
    int n;

    if (max == 0)
        return 0;
    if (!ubuf)
        return -EFAULT;
    if (max > sizeof(kbuf))
        max = sizeof(kbuf);
    if (!paging_user_range_ok(a0, max, true))
        return -EFAULT;

    n = tcp_recv(kbuf, max, (uint32_t)a2);
    if (n <= 0)
        return n;
    if (copy_to_user(ubuf, kbuf, (size_t)n) < 0)
        return -EFAULT;
    return n;
}

static intptr_t sys_net_disconnect(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (!tcp_caller_authorized())
        return -EACCES;
    tcp_close();
    __atomic_store_n(&tcp_owner_pid, 0, __ATOMIC_RELEASE);
    return 0;
}

/*
 * Device capabilities (76..81, kernel/device/device.c and kernel/mm/shmem.c).
 *
 * Every handler validates the descriptor through the object layer (the
 * handle's access mask is the capability) and returns a negative errno
 * unchanged.  dma_phys returns a physical address: it is a success value,
 * not an errno, unless it falls in the negative-errno range (a buffer at
 * the very top of the 32-bit physical space; see sdk/ABI.md 7.3).
 */
static intptr_t sys_mmio_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return device_mmio_map((int)a0, a1);
}

static intptr_t sys_io_in(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    return device_io_in((int)a0, (uint32_t)a1, (uint32_t)a2);
}

static intptr_t sys_io_out(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;
    return device_io_out((int)a0, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3);
}

static intptr_t sys_dma_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return dma_create((size_t)a0);
}

static intptr_t sys_dma_phys(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    phys_addr_t pa = 0;
    int rc;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    rc = dma_phys((int)a0, &pa);
    return rc < 0 ? rc : (intptr_t)pa;
}

static intptr_t sys_device_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[256];

    (void)a2; (void)a3; (void)a4; (void)a5;
    {
        const int nrc = strncpy_from_user(name, (const char *)a0, sizeof(name));
        if (nrc < 0)
            return nrc;
    }
    return device_open(name, (uint32_t)a1);
}

/*
 * kill(pid, sig): signal a process (see sched_kill_process).
 *
 * The whole rule -- permission by uid (or root), pid 1 and init refused,
 * sig 0 as a probe, sig 9/15 killing the thread group with status 128+sig --
 * lives in kernel/mm/sched.c, next to the task list it must touch under its
 * lock.
 */
static intptr_t sys_kill(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return sched_kill_process((int)a0, (int)a1);
}

/*
 * proc_list(buf, max): snapshot the process/thread list.
 *
 * The user range is validated before anything is read from the kernel side,
 * the count is capped at what one server page holds, and the snapshot is
 * taken under the scheduler lock into a bounce buffer (the copy to user
 * memory must happen outside that lock).  Returns the number of rows.
 */
static intptr_t sys_proc_list(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    const int max = (int)a1;
    int cap;
    int count;
    mupix_proc_info_t *snapshot;

    if (max < 0)
        return -EINVAL;
    if (max == 0)
        return 0;

    cap = max > PROC_LIST_MAX ? PROC_LIST_MAX : max;
    if (a0 == 0 || !paging_user_range_ok(a0, (uint32_t)(cap * sizeof(*snapshot)),
                                        true))
        return -EFAULT;

    snapshot = (mupix_proc_info_t *)kmalloc((size_t)cap * sizeof(*snapshot));
    if (!snapshot)
        return -ENOMEM;

    count = sched_snapshot_procs(snapshot, cap);

    if (count > 0 && copy_to_user((void *)a0, snapshot,
                                  (size_t)count * sizeof(*snapshot)) < 0)
    {
        kfree(snapshot);
        return -EFAULT;
    }

    kfree(snapshot);
    return count;
}

/*
 * Service namespace (85..87): publish an endpoint under a name, remove it,
 * and resolve a name to a descriptor.  The strings are copied in with the
 * usual bounded user-string helper; the policy lives in
 * kernel/object/service.c.
 */
static intptr_t sys_object_publish(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[256];

    (void)a2; (void)a3; (void)a4; (void)a5;
    {
        const int nrc = strncpy_from_user(name, (const char *)a1, sizeof(name));
        if (nrc < 0)
            return nrc;
    }
    return service_publish((int)a0, name);
}

static intptr_t sys_object_unpublish(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[256];

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    {
        const int nrc = strncpy_from_user(name, (const char *)a0, sizeof(name));
        if (nrc < 0)
            return nrc;
    }
    return service_unpublish(name);
}

static intptr_t sys_service_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[256];

    (void)a2; (void)a3; (void)a4; (void)a5;
    {
        const int nrc = strncpy_from_user(name, (const char *)a0, sizeof(name));
        if (nrc < 0)
            return nrc;
    }
    return service_open(name, (uint32_t)a1);
}

static intptr_t sys_shm_size(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    size_t sz = 0;
    int rc;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    rc = shm_size((int)a0, &sz);
    return rc < 0 ? rc : (intptr_t)sz;
}

/*
 * Thread-local storage descriptors (i386, kernel/tls.h): the architecture
 * owns the LDT and validates the user_desc with the copy helpers.
 */
static intptr_t sys_set_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return arch_syscall_set_thread_area(a0);
}

static intptr_t sys_get_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return arch_syscall_get_thread_area(a0);
}

// Syscall table - index = syscall number
static const syscall_fn_t syscall_table[] = {    NULL,           // 0  - invalid
    sys_print,      // 1  - print string
    sys_clear,      // 2  - clear screen
    sys_yield,      // 3  - yield CPU
    sys_fork,       // 4  - fork process
    sys_exit,       // 5  - exit process
    sys_execve,     // 6  - exec new program
    sys_getpid,     // 7  - get process ID
    sys_sleep,      // 8  - sleep for ticks
    sys_reboot,     // 9  - reboot system
    sys_wait,       // 10 - wait for child process
    sys_read,       // 11 - read userspace
    sys_dmesg,      // 12 - read kernel log ring buffer
    sys_open,       // 13 - open file
    sys_readfd,     // 14 - read file descriptor
    sys_writefd,    // 15 - write file descriptor
    sys_closefd,    // 16 - close file descriptor
    sys_ps,         // 17 - process listing
    sys_meminfo,    // 18 - memory information
    sys_readdir,    // 19 - read a directory entry
    sys_stat,       // 20 - stat a path
    sys_unlink,     // 21 - remove a file
    sys_mkdir,      // 22 - create a directory
    sys_getuid,     // 23 - effective user id
    sys_getgid,     // 24 - effective group id
    sys_setuid,     // 25 - set effective user id
    sys_setgid,     // 26 - set effective group id
    sys_shutdown,   // 27 - power off
    sys_endpoint_create, // 28 - create an IPC endpoint
    sys_send,       // 29 - send four words + a capability
    sys_recv,       // 30 - receive four words + a capability
    sys_call,       // 31 - send four words and wait for a reply
    sys_reply,      // 32 - reply to the pending call
    sys_shm_create, // 33 - create a shared-memory object
    sys_shm_map,    // 34 - map a shared-memory object
    sys_shm_unmap,  // 35 - unmap a shared-memory object
    sys_restrict,   // 36 - derive a handle with fewer rights
    sys_getrandom,  // 37 - fill a buffer from the kernel CSPRNG
    sys_brk,        // 38 - query/move the program break
    sys_mmap,       // 39 - anonymous private mapping
    sys_munmap,     // 40 - remove a mapping
    sys_mprotect,   // 41 - change mapping protection
    sys_lseek,      // 42 - set the file offset
    sys_fstat,      // 43 - stat an open descriptor
    sys_dup,        // 44 - duplicate a descriptor
    sys_dup2,       // 45 - duplicate onto a given descriptor
    sys_dup3,       // 46 - dup2 with flags (O_CLOEXEC)
    sys_pipe2,      // 47 - create a pipe
    sys_getdents64, // 48 - read directory entries as dirent64
    sys_fcntl,      // 49 - descriptor control
    sys_chdir,      // 50 - change working directory
    sys_getcwd,     // 51 - read working directory
    sys_fchdir,     // 52 - change working directory from an fd (unsupported)
    sys_openat,     // 53 - open with an explicit directory fd (AT_FDCWD)
    sys_uname,      // 54 - system identification
    sys_display_info,       // 55 - framebuffer geometry behind a display fd
    sys_display_map,        // 56 - map the framebuffer frames into the caller
    sys_display_flush,      // 57 - push a damaged rectangle to the display
    sys_display_read_input, // 58 - blocking console input via the display fd
    sys_clone,      // 59 - create a thread or a child process
    sys_gettid,     // 60 - current thread id
    sys_exit_group, // 61 - terminate every thread of the process
    sys_getcpu,     // 62 - index of the CPU executing the caller
    sys_futex,      // 63 - wait on / wake a user-space lock word
    sys_set_tid_address, // 64 - record the tid word cleared at thread exit
    sys_clock_gettime,   // 65 - read a clock
    sys_clock_getres,    // 66 - clock resolution
    sys_gettimeofday,    // 67 - wall clock as timeval
    sys_nanosleep,       // 68 - sleep for a timespec
    sys_clock_nanosleep, // 69 - sleep relative/absolute on a clock
    sys_net_resolve,     // 70 - DNS A lookup (temporary, no socket API yet)
    sys_net_ping,        // 71 - synchronous ICMP echo (temporary)
    sys_net_connect,     // 72 - TCP connect (experimental)
    sys_net_send,        // 73 - TCP send (experimental)
    sys_net_recv,        // 74 - TCP receive (experimental)
    sys_net_disconnect,  // 75 - TCP close (experimental)
    sys_mmio_map,        // 76 - map a device MMIO window into the caller
    sys_io_in,           // 77 - read a device I/O port
    sys_io_out,          // 78 - write a device I/O port
    sys_dma_create,      // 79 - allocate a DMA-capable buffer
    sys_dma_phys,        // 80 - physical address of a DMA buffer
    sys_device_open,     // 81 - open a /devices capability by name
    NULL,                // 82 - reserved
    sys_kill,            // 83 - signal a process
    sys_proc_list,       // 84 - snapshot the process/thread list
    sys_object_publish,  // 85 - name an object under /services
    sys_object_unpublish,// 86 - remove a /services name
    sys_service_open,    // 87 - open a service by name
    sys_set_thread_area, // 88 - install a TLS descriptor (i386 LDT)
    sys_get_thread_area, // 89 - read a TLS descriptor back
    sys_shm_size,        // 90 - query byte size of a shm or DMA capability
};

#define NUM_SYSCALLS (sizeof(syscall_table) / sizeof(syscall_table[0]))

/**
 * syscall_dispatch - Main syscall entry point (arch independent)
 * @number: syscall number
 * @args:   six machine-word arguments
 */
intptr_t syscall_dispatch(uint32_t number, uintptr_t args[6])
{
    // Validate syscall number
    if (number >= NUM_SYSCALLS || syscall_table[number] == NULL)
    {
        console_puts("[ERROR] Unknown syscall: ");
        console_put_hex((uintptr_t)number);
        console_puts(" called from process ");

        const task_t *current = task_get_current();
        if (current)
            console_put_hex((uintptr_t)current->pid);

        console_putc('\n');
        return -ENOSYS;
    }

    // Call the syscall implementation
    return syscall_table[number](args[0], args[1], args[2],
                                 args[3], args[4], args[5]);
}
