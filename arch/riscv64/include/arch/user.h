#ifndef __ARCH_RISCV64_USER_H
#define __ARCH_RISCV64_USER_H

#include <stdint.h>
#include <stddef.h>
#include <arch/trap.h>

/*
 * Minimal riscv64 userland support.
 *
 * First user-mode bring-up: one hand-written user program per address
 * space, the SUM-based user copy and the demo tasks.  Syscalls go through
 * the generic dispatcher (kernel/syscall/syscall.c); ELF64 loading,
 * fork/exec and real userland are R6c.
 */

/*
 * Fixed user virtual layout (well inside the Sv39 lower half).  One code
 * page and one stack page are mapped per demo address space:
 *
 *   0x00010000 - 0x00010fff   code (R+X, U)
 *   0x00020000 - 0x00020fff   stack (R+W, U), top at 0x00021000
 */
#define USER_CODE_VA  0x00010000ULL
#define USER_STACK_VA 0x00020000ULL
#define USER_STACK_TOP (USER_STACK_VA + 0x1000ULL)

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

/*
 * Enter U-mode.  Sets sscratch to @kernel_sp, sepc to @entry, sp to
 * @user_sp and sstatus (SPP=0, SPIE=1, SIE=0, SUM=0), then sret.  Never
 * returns.  Defined in arch/riscv64/kernel/trap_entry.S.
 */
void arch_enter_user(void (*entry)(void), uintptr_t user_sp,
                     uintptr_t kernel_sp) __attribute__((noreturn));

/*
 * Demo tasks created at boot: one runs the hello program, the other runs
 * a program that dereferences an unmapped address.
 */
void user_demo_task(void);
void user_fault_task(void);

/* True once each demo has finished (exit or fault). */
extern volatile int user_demo_done;
extern volatile int user_fault_done;

/*
 * Called by the trap glue before the generic dispatcher runs an ecall.
 * Records the demo completion signal for syscalls that never return
 * (exit); keeps the demo bookkeeping in this file.
 */
void user_note_syscall(uint32_t number);

/*
 * Terminate the current user task from a trap it cannot recover from.
 * Prints a one-line diagnostic (caller supplies cause/sepc/stval) and
 * marks the task zombie; never returns.
 */
void user_task_abort(uint64_t cause, uint64_t sepc, uint64_t stval)
    __attribute__((noreturn));

/* Embedded hand-written user programs (arch/riscv64/user/hello.S and fault.S). */
extern const unsigned char user_hello_blob[];
extern const unsigned int user_hello_blob_len;
extern const unsigned char user_fault_blob[];
extern const unsigned int user_fault_blob_len;

#endif /* __ARCH_RISCV64_USER_H */
