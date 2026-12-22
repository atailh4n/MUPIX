// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include <kernel/sched.h>
#include <kernel/auxv.h>

/* Saved user register set; defined by the arch (arch/idt.h on i386). */
struct regs;

/* Unified task type: the scheduler's descriptor is the only one. */
typedef sched_task_t task_t;

struct object_handle_table;

/*
 * task_handle_table - Get the current task's handle table, creating it
 * if the task has none yet.  NULL for the boot task or on OOM.  An
 * existing table is never replaced (exec keeps its descriptors).
 */
struct object_handle_table *task_handle_table(void);

void task_init(void);
void task_bootstrap(void);
/* Publish only after both the task and its process have their final ID. */
void arch_create_task(uint32_t pid, void (*entry)(void));

static inline uint32_t task_create(void (*entry)(void))
{
    uint32_t pid = sched_alloc_pid();
    arch_create_task(pid, entry);
    return pid;
}
void task_yield(void);
void enter_user_mode(void (*entry_point)(void), uintptr_t image_end,
                     const char *path, char *const argv[], int argc,
                     char *const envp[], int envc, const auxv_image_t *aux,
                     int secure);
task_t *task_get_current(void);
void task_exit(int status);
int task_fork(struct regs *parent_regs);
/*
 * task_clone - clone(2) core: copy the caller's saved user frame into a
 * new thread (CLONE_THREAD: same process) or process (fork-like: a new
 * process with a copied address space).  @stack is the child's user stack
 * pointer (0 = inherit the parent's), @ptid receives the child tid in the
 * parent (CLONE_PARENT_SETTID), @ctid is stored for the child
 * (CLONE_CHILD_SETTID / CLONE_CHILD_CLEARTID) and @tls becomes the child's
 * thread pointer (CLONE_SETTLS, riscv64) or a user_desc pointer (i386).
 * Returns the child tid, or a negative value: -1 for a resource failure,
 * or the arch TLS error (-EFAULT / -ESRCH) on i386.
 */
int task_clone(struct regs *parent_regs, uint32_t flags, uintptr_t stack,
               int *ptid, int *ctid, uintptr_t tls);
int task_execve(const char *path, char *const argv[], char *const envp[]);

#endif
