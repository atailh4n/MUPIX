#ifndef ARCH_PERCPU_H
#define ARCH_PERCPU_H

#include <stdint.h>
#include <arch/gdt.h>

/**
 * Per-CPU state (i386)
 *
 * Every CPU owns one struct cpu.  The BSP is index 0.  A per-CPU data
 * segment (GDT entry 7, selector 0x38) has its base set to that CPU's
 * struct cpu, and kernel mode keeps %fs loaded with it.  this_cpu() is
 * therefore a single %fs:0 load -- no MMIO, no table walk.
 *
 * The struct starts with a self pointer precisely so that %fs:0 yields a
 * usable pointer to the whole descriptor: in 32-bit protected mode there
 * is no instruction to read a segment base directly.
 *
 * The segment selector is the same value on every CPU (0x38): each CPU
 * has its own GDT whose entry 7 points at its own descriptor, so the
 * selector is portable while the base is per-CPU.
 */

#define MAX_CPUS 8

/* GDT layout is unchanged for entries 0..6; entry 7 is the per-CPU data. */
#define CPU_GDT_ENTRIES 8
#define CPU_SELF_SELECTOR 0x38

struct sched_task;

struct cpu
{
    struct cpu *self;            /* offset 0: read by this_cpu() via %fs:0 */
    uint32_t index;              /* 0 = BSP */
    uint32_t apic_id;
    volatile uint32_t online;
    uint32_t kernel_stack_top;

    struct tss_entry tss;
    struct gdt_entry gdt[CPU_GDT_ENTRIES];
    struct gdt_ptr gdt_ptr;

    /* Reserved for 7c: the task running on this CPU.  Unused in 7b. */
    struct sched_task *current;
} __attribute__((aligned(64)));

extern struct cpu cpus[MAX_CPUS];

/** percpu_init - Zero the array, wire the self pointers, BSP = index 0. */
void percpu_init(void);

/** cpu_count - Number of CPUs brought up so far (1 before smp_init). */
uint32_t cpu_count(void);

/** percpu_set_count - Record how many CPUs are online (used by smp_init). */
void percpu_set_count(uint32_t count);

/** cpu_for_index - Descriptor for @index, or NULL when out of range. */
struct cpu *cpu_for_index(uint32_t index);

/** this_cpu - Descriptor of the CPU executing this code (O(1), %fs:0). */
static inline struct cpu *this_cpu(void)
{
    struct cpu *c;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(c));
    return c;
}

#endif // ARCH_PERCPU_H
