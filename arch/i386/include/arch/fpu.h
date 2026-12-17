/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_FPU_H
#define ARCH_I386_FPU_H

#include <stdint.h>

/*
 * i386 floating-point / SSE context support.
 *
 * The kernel is built with -mno-sse -mno-mmx and never executes an x87
 * or SSE instruction, so the FPU belongs to userland.  Context switching
 * is lazy, exactly like the classic x86 design:
 *
 *   - CR0.TS is set on every switch away.  The first FP/SSE instruction
 *     in the incoming task raises #NM (vector 7).
 *   - The #NM handler clears TS, restores the task's FXSAVE image (or
 *     initialises a fresh x87/SSE state), and returns; the instruction
 *     re-executes.
 *   - Before switching away from a task whose TS is clear (it used FP),
 *     sched_schedule() FXSAVEs the live state into the task's area.
 *
 * SSE is enabled for userland in arch_init() (CR4.OSFXSR |
 * CR4.OSXMMEXCPT); the kernel itself still never uses it.
 */

/* CR0 bits */
#define CR0_MP (1u << 1)  /* monitor coprocessor */
#define CR0_EM (1u << 2)  /* emulation: must be clear for native FP */
#define CR0_TS (1u << 3)  /* task switched: FP raises #NM */
#define CR0_NE (1u << 5)  /* native x87 error reporting */

/* CR4 bits */
#define CR4_OSFXSR     (1u << 9)  /* FXSAVE/FXRSTOR and SSE save XMM state */
#define CR4_OSXMMEXCPT (1u << 10) /* unmasked SSE exceptions raise #XF */

/* Default MXCSR: all exceptions masked, round to nearest. */
#define FPU_MXCSR_DEFAULT 0x1F80u

static inline uint32_t fpu_read_cr0(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void fpu_write_cr0(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint32_t fpu_read_cr4(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void fpu_write_cr4(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

static inline void fpu_clts(void)
{
    __asm__ volatile("clts" : : : "memory");
}

/* Save x87 + SSE + MXCSR to @area (16-byte aligned). */
static inline void fpu_fxsave(void *area)
{
    __asm__ volatile("fxsave (%0)" : : "r"(area) : "memory");
}

/* Restore x87 + SSE + MXCSR from @area (16-byte aligned). */
static inline void fpu_fxrstor(const void *area)
{
    __asm__ volatile("fxrstor (%0)" : : "r"(area) : "memory");
}

/* Reset the live x87 state and MXCSR to their power-on defaults. */
static inline void fpu_init_live(void)
{
    uint32_t mxcsr = FPU_MXCSR_DEFAULT;

    __asm__ volatile("fninit" : : : "memory");
    __asm__ volatile("ldmxcsr (%0)" : : "r"(&mxcsr) : "memory");
}

#endif /* ARCH_I386_FPU_H */
