// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PERCPU_H
#define ARCH_PERCPU_H

#include <stdint.h>
#include <arch/gdt.h>
#include <arch/spinlock.h>
#include <kernel/types.h>

/**
 * Per-CPU state (amd64)
 *
 * IA32_GS_BASE holds the pointer to this CPU's struct cpu in Ring 0, and
 * IA32_KERNEL_GS_BASE holds user GS base (swapped via `swapgs` on Ring 3
 * entry/exit).  Offsets 0, 8 and 16 are fixed ABI for syscall_entry.S:
 *
 *   offset  0: struct cpu *self          (read by this_cpu() via %gs:0)
 *   offset  8: uint64_t kernel_stack_top (current task's Ring 0 stack)
 *   offset 16: uint64_t user_rsp_scratch (temporary user RSP on SYSCALL)
 */

#define MAX_CPUS 32

struct sched_task;

struct cpu
{
    struct cpu *self;            /* offset  0 */
    uint64_t kernel_stack_top;   /* offset  8 */
    uint64_t user_rsp_scratch;   /* offset 16 */

    uint32_t index;              /* 0 = BSP */
    uint32_t apic_id;
    volatile uint32_t online;

    struct tss_entry tss;
    struct gdt_entry gdt[CPU_GDT_ENTRIES];
    struct gdt_ptr gdt_ptr;

    /* An NMI can interrupt either fatal handler. Never share an IST. */
    _Alignas(16) uint8_t df_stack[4096];
    _Alignas(16) uint8_t nmi_stack[4096];
    _Alignas(16) uint8_t mc_stack[4096];

    /* Active 4-level PML4 for this CPU. */
    uint64_t *page_dir;
    phys_addr_t page_dir_phys;

    /* ---- per-CPU scheduler state (kernel/mm/sched.c) ---- */
    struct sched_task *current;
    struct sched_task *idle;
    struct sched_task *run_head;
    struct sched_task *run_tail;
    spinlock_t queue_lock;
    struct sched_task *prev_task;
    volatile uint32_t need_resched;
} __attribute__((aligned(64)));

_Static_assert(__builtin_offsetof(struct cpu, self) == 0, "cpu.self offset");
_Static_assert(__builtin_offsetof(struct cpu, kernel_stack_top) == 8, "cpu.kernel_stack_top offset");
_Static_assert(__builtin_offsetof(struct cpu, user_rsp_scratch) == 16, "cpu.user_rsp_scratch offset");

extern struct cpu cpus[MAX_CPUS];

void percpu_init(void);
void percpu_load_cpu(struct cpu *c);
uint32_t cpu_count(void);
void percpu_set_count(uint32_t count);
struct cpu *cpu_for_index(uint32_t index);

static inline struct cpu *this_cpu(void)
{
    struct cpu *c;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(c));
    return c;
}

#endif /* ARCH_PERCPU_H */
