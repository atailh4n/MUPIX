#ifndef ARCH_PERCPU_H
#define ARCH_PERCPU_H

#include <stdint.h>
#include <arch/spinlock.h>
#include <kernel/types.h>

/**
 * Per-CPU state (riscv64)
 *
 * The per-CPU pointer lives in the tp register: OpenSBI enters S-mode with
 * tp reserved for the supervisor, so the kernel owns it.  percpu_init()
 * sets tp = &cpus[0] on the boot hart (secondaries stay parked).  The trap
 * frame saves and restores tp, so a context switch can never leak one
 * hart's descriptor into another.
 *
 * Only fields the generic kernel (scheduler, PMM, console) actually uses
 * are present.  page_dir/page_dir_phys mirror the Sv39 root currently in
 * satp on this hart (the equivalent of i386's CR3 tracking).
 */

#define MAX_CPUS 8

struct sched_task;

struct cpu
{
    uint32_t index;              /* 0 = boot CPU */
    uint32_t hartid;             /* hardware hart id (diagnostics) */
    volatile uint32_t online;
    uintptr_t kernel_stack_top;

    /*
     * Address space loaded in this hart's satp.  Page tables are shared
     * through root entries 256..511 (the kernel half), so only the user
     * half and the root frame differ between address spaces.
     */
    uint64_t *page_dir;
    phys_addr_t page_dir_phys;

    /* ---- per-CPU scheduler state (kernel/mm/sched.c) ---- */
    struct sched_task *current;   /* running right now */
    struct sched_task *idle;      /* always-runnable task, never queued */
    struct sched_task *run_head;  /* local run queue */
    struct sched_task *run_tail;
    spinlock_t queue_lock;
    struct sched_task *prev_task; /* task being finished by the switcher */
    volatile uint32_t need_resched;
} __attribute__((aligned(64)));

extern struct cpu cpus[MAX_CPUS];

/** percpu_init - Zero the array and point tp at this hart's descriptor. */
void percpu_init(uint32_t boot_hartid);

/** cpu_count - Number of CPUs brought up so far (1 in this bring-up). */
uint32_t cpu_count(void);

/** percpu_set_count - Record how many CPUs are online. */
void percpu_set_count(uint32_t count);

/** cpu_for_index - Descriptor for @index, or NULL when out of range. */
struct cpu *cpu_for_index(uint32_t index);

/** this_cpu - Descriptor of the CPU executing this code (reads tp). */
static inline struct cpu *this_cpu(void)
{
    struct cpu *c;
    asm volatile("mv %0, tp" : "=r"(c));
    return c;
}

#endif // ARCH_PERCPU_H
