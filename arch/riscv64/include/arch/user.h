// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_USER_H
#define __ARCH_RISCV64_USER_H

#include <stdint.h>
#include <stddef.h>
#include <arch/paging.h>
#include <arch/trap.h>

/*
 * riscv64 userland support: the SUM-based user copy hooks, U-mode entry
 * and the user-fault path.  Real userland (ELF64 loading, fork/exec) is
 * in arch/elf64.h and arch/riscv64/kernel/task.c.
 */

/*
 * SUM handling.  S-mode may only touch U=1 pages while sstatus.SUM is
 * set, so every copy from a user buffer brackets the access with these.
 * Both return/restore the previous state; interrupts are disabled inside
 * the trap handler, so nothing else can change sstatus in between.
 *
 * The generic copy_from_user/copy_to_user/strncpy_from_user call these
 * (in addition to validating the range against the user address space).
 */
static inline uintptr_t arch_user_access_begin(void)
{
    uintptr_t old;

    asm volatile("csrrs %0, sstatus, %1"
                 : "=r"(old)
                 : "r"((uintptr_t)SSTATUS_SUM)
                 : "memory");
    return old;
}

static inline void arch_user_access_end(uintptr_t old)
{
    if (!(old & SSTATUS_SUM))
        asm volatile("csrrc zero, sstatus, %0"
                     :
                     : "r"((uintptr_t)SSTATUS_SUM)
                     : "memory");
}

static inline uintptr_t arch_user_limit(void)
{
    return (uintptr_t)USER_TOP;
}

/* Exception-table-protected usercopy helpers (arch/riscv64/kernel/usercopy.S). */
int arch_usercopy_raw(void *dst, const void *src, size_t n);
int arch_strncpy_from_user_raw(char *dst, const char *src, size_t max);

/*
 * Enter U-mode.  Sets sscratch to @kernel_sp, sepc to @entry, sp to
 * @user_sp and sstatus (SPP=0, SPIE=1, SIE=0, SUM=0), then sret.  Never
 * returns.  Defined in arch/riscv64/kernel/trap_entry.S.
 */
void arch_enter_user(void (*entry)(void), uintptr_t user_sp,
                     uintptr_t kernel_sp) __attribute__((noreturn));

/*
 * Resume U-mode from a prepared trap frame.  The frame is copied to
 * kernel_stack_top - TF_SIZE and the normal sret return path runs.
 * Used by a forked child's first switch and by execve.  Never returns.
 */
void arch_resume_user_frame(struct trap_frame *frame, uintptr_t kernel_stack_top)
    __attribute__((noreturn));

/*
 * Terminate the current user task from a trap it cannot recover from.
 * Prints a one-line diagnostic (caller supplies cause/sepc/stval) and
 * marks the task zombie; never returns.
 */
void user_task_abort(uint64_t cause, uint64_t sepc, uint64_t stval)
    __attribute__((noreturn));

/*
 * Execute @path with kernel-resident argv/envp vectors (arch/riscv64/
 * kernel/task.c).  Used by arch_enter_init() to start PID 1 before any
 * user address space exists: kernel pointers cannot go through
 * task_execve(), which reads the vectors from user memory.
 */
int arch_exec_kernel(const char *path, const char *const argv[], int argc,
                     const char *const envp[], int envc);

#endif /* __ARCH_RISCV64_USER_H */
