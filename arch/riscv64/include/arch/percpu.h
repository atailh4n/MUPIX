/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PERCPU_H
#define ARCH_PERCPU_H

#include <stdint.h>
#include <arch/spinlock.h>
#include <kernel/types.h>

/**
 * Per-CPU state (riscv64)
 *
 * The per-CPU pointer lives in tp: OpenSBI enters S-mode with tp reserved
 * for the supervisor, so the kernel owns it.  U-mode owns tp (the user
 * thread pointer / TLS), so a trap from U must restore the kernel pointer
 * before any C code runs: stvec points at a per-hart entry stub that
 * knows its own CPU index (trap_entry_table, arch/riscv64/kernel/
 * trap_entry.S) and reloads tp from cpu_by_index[].  In S-mode tp is
 * simply the descriptor of the current hart.
 *
 * HART MAPPING
 * -------------
 * hartid -> CPU index is an explicit table (percpu.c), never hartid ==
 * index: OpenSBI may pick any hart as the cold boot hart (QEMU -smp 4
 * boots hart 2).  The boot hart is CPU 0 BY CHOICE: the generic scheduler
 * treats the online CPUs as the contiguous range 0..cpu_count()-1, and
 * early bring-up only knows the BSP, so it must be index 0.  The APs fill
 * 1..n-1 in device-tree order.  cpus[i].hartid keeps the hardware id for
 * diagnostics and cpu_for_hartid() maps back.
 */

#define MAX_CPUS 8
/*
 * HART ids index the AP stacks and the AP boot parameter table, so they
 * are bounded by the same limit as the CPU count.  QEMU virt numbers its
 * harts 0..n-1; a hart id above this is reported and skipped.
 */
#define MAX_HARTS MAX_CPUS

struct sched_task;

struct cpu
{
    uint32_t index;              /* 0 = boot hart (BSP) */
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

/*
 * cpu_by_index - &cpus[i] as a loadable table
 *
 * The per-hart trap entry stub cannot do address arithmetic on a struct
 * whose size the assembler does not know: it loads tp from this table
 * with its index baked into the instruction stream.
 */
extern struct cpu *const cpu_by_index[MAX_CPUS];

/** percpu_init - Zero the array, the index fields and the hart mapping. */
void percpu_init(void);

/**
 * percpu_boot_hart - Install the boot hart as CPU 0 and load tp.
 * @hartid: hardware hart id of the hart running the boot flow.
 */
void percpu_boot_hart(uint64_t hartid);

/**
 * percpu_map_hart - Map a secondary hart id to a CPU index.
 * @hartid: hardware hart id (must be < MAX_HARTS).
 * @index: CPU index to assign (1..MAX_CPUS-1).
 * Returns 0 on success, -1 when the id or index is out of range or taken.
 */
int percpu_map_hart(uint64_t hartid, uint32_t index);

/** cpu_for_hartid - Descriptor mapped to @hartid, or NULL. */
struct cpu *cpu_for_hartid(uint64_t hartid);

/** cpu_count - Number of CPU slots the scheduler must scan (>= 1). */
uint32_t cpu_count(void);

/** percpu_set_count - Record how many CPU slots are in use. */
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
