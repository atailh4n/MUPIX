#ifndef __ARCH_RISCV64_USER_H
#define __ARCH_RISCV64_USER_H

#include <stdint.h>
#include <stddef.h>
#include <arch/trap.h>

/*
 * Minimal riscv64 userland support (R6a).
 *
 * This is the first user-mode bring-up: one hand-written user program per
 * address space, a tiny temporary ecall dispatcher and the SUM-based user
 * copy.  ELF64 loading, fork/exec and the generic syscall layer are R6b/R6c.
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
 * Temporary syscall numbers.  They match the i386 table where the
 * operation exists there, so R6b can replace this dispatcher without
 * renumbering the user ABI:
 *   a7 = 15  write(fd, buf, len)  (i386 sys_writefd)
 *   a7 =  5  exit(status)        (i386 sys_exit)
 *   a7 =  7  getpid()            (i386 sys_getpid)
 * Arguments are a0..a2, the result returns in a0.
 */
#define SYS_WRITE  15
#define SYS_EXIT   5
#define SYS_GETPID 7

/*
 * SUM handling.  S-mode may only touch U=1 pages while sstatus.SUM is
 * set, so every copy from a user buffer brackets the access with these.
 * Both return/restore the previous state; interrupts are disabled inside
 * the trap handler, so nothing else can change sstatus in between.
 *
 * NOTE for R6b: the generic copy_from_user/copy_to_user must use these on
 * riscv64 (in addition to validating the range against the user address
 * space).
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
 * Temporary ecall dispatcher, called from trap_handler for scause 8
 * (ecall from U-mode).  Returns with f->sepc advanced, except for exit
 * which terminates the task and schedules away.
 */
struct trap_frame;
void user_syscall(struct trap_frame *f);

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
