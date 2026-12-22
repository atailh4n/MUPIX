// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _SCHED_H
#define _SCHED_H

#include <stdint.h>

/*
 * Threads and processes (MUPIX syscalls 59..62).
 *
 * clone(2) creates a thread or a process:
 *
 *   int clone(uint32_t flags, uintptr_t stack, int *ptid, int *ctid,
 *             uintptr_t tls);
 *
 * It returns the child's tid in the parent and 0 in the child.  The child
 * resumes after the syscall on @stack (0 inherits the parent's stack).
 * With CLONE_THREAD it shares the caller's address space, descriptor table,
 * cwd and credentials; without it, it is a fork-like new process.
 *
 * WARNING: the child runs on a different stack with the caller's C frame
 * gone.  A C wrapper cannot be used as an ordinary function when @stack is
 * non-zero; a thread launcher must switch stacks in assembly before calling
 * its C entry point (see libc/src/thread.c).
 *
 * The flag values are Linux's; only this subset is understood:
 */
#define CLONE_VM              0x00000100u
#define CLONE_FS              0x00000200u
#define CLONE_FILES           0x00000400u
#define CLONE_SIGHAND         0x00000800u
#define CLONE_THREAD          0x00010000u
#define CLONE_SYSVSEM         0x00040000u
#define CLONE_SETTLS          0x00080000u
#define CLONE_PARENT_SETTID   0x00100000u
#define CLONE_CHILD_SETTID    0x01000000u
#define CLONE_CHILD_CLEARTID  0x00200000u
#define SIGCHLD               0x00000011u

/*
 * The flag set every pthread-style thread needs: same address space,
 * descriptor table, cwd and credentials as the caller.
 */
#define CLONE_THREAD_FLAGS                                                     \
    (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |         \
     CLONE_SYSVSEM)

int clone(uint32_t flags, uintptr_t stack, int *ptid, int *ctid, uintptr_t tls);

/* Run fn(arg) on a caller-owned, 16-byte aligned stack top. Keep it alive
 * until the thread exits. Returning from fn exits just that thread.
 * Returns a positive TID or a negative value on failure. */
int mupix_thread_start(void (*fn)(void *), void *arg, uintptr_t stack,
                       uintptr_t tls, int *ptid, int *ctid, uintptr_t extra);

/* The calling THREAD's id (getpid() is the whole process's id). */
int gettid(void);

/* Terminate every thread of the process with @status; never returns. */
int exit_group(int status);

/* Index of the CPU executing the caller (diagnostic). */
int getcpu(void);

#endif /* _SCHED_H */
