/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_TLS_H
#define ARCH_I386_TLS_H

#include <stdint.h>

struct gdt_entry;
struct process;
struct sched_task;
struct regs;

/*
 * %gs-based thread-local storage through a per-process LDT (i386).
 *
 * Every process owns an LDT (kernel/process.h) whose layout is fixed:
 *
 *   entry 0  null
 *   entry 1  user code
 *   entry 2  user data
 *   entry 3  first TLS entry (LDT_TLS_COUNT of them)
 *
 * SELECTOR MATH
 *
 * A segment selector is  index<<3 | TI<<2 | RPL.  An LDT entry n is
 * addressed with index = n and TI = 1, and user code loads it at RPL 3:
 *
 *     LDT_SELECTOR(n) = n<<3 | 4 | 3 = n*8 + 7
 *
 * The LDT itself is described by GDT entry 6, so `lldt` takes the plain
 * GDT selector 6<<3 = 0x30.  The first TLS entry (3) is selector 0x1F,
 * then 0x27, 0x2F, ...
 *
 * The kernel never uses %gs (it uses %fs for per-CPU data), so returning
 * to user mode only has to reload %gs from the current thread's TLS
 * selector.  The CPU caches segment descriptors: after a process LDT is
 * loaded (or one of its entries changed) %gs MUST be reloaded, which is
 * what arch_user_return_gs() does on every trap return.
 */
#define LDT_TLS_FIRST 3
#define LDT_TLS_COUNT 8
#define LDT_ENTRY_COUNT (LDT_TLS_FIRST + LDT_TLS_COUNT)

#define LDT_SELECTOR(n) (((uint32_t)(n) << 3) | 7)
#define LDT_TLS_SELECTOR(n) LDT_SELECTOR((n) + LDT_TLS_FIRST)

/* GDT entry 6 holds the LDT descriptor (arch/i386/kernel/gdt.c). */
#define GDT_LDT_INDEX 6
#define GDT_LDT_SELECTOR (GDT_LDT_INDEX << 3)

/* Plain user data selector from the GDT: %gs when a task has no TLS. */
#define USER_DATA_SELECTOR 0x23

/* Fill GDT entry 6 with the boot LDT and load it (called once at boot). */
void ldt_init(void);

/* gdt_build_cpu() calls this for GDT entry 6. */
void arch_ldt_setup_gdt(struct gdt_entry *gdt);

/* Process lifetime hooks (called by kernel/process/process.c). */
void arch_process_init_tls(struct process *p);
void arch_process_clone_tls(struct process *child, struct process *parent);

/* Make @p's LDT the active one on this CPU (lldt only when it changed). */
void arch_ldt_activate(struct process *p);

/* The %gs selector the current thread must return to user mode with. */
uint16_t arch_tls_selector(const struct sched_task *t);

/* Trap-return hook (arch/i386/boot/{vectors,syscall_entry}.asm). */
void arch_user_return_gs(struct regs *r);

/*
 * set_thread_area(2) / get_thread_area(2) (syscalls 88/89): @u_info is
 * the user pointer to a struct user_desc.  Any process may manage the TLS
 * entries of its own LDT.
 */
int arch_set_thread_area(uintptr_t u_info);
int arch_get_thread_area(uintptr_t u_info);

/*
 * clone(CLONE_SETTLS): install the child's TLS entry.  @tls is the
 * user_desc pointer musl passes; 0 inherits the parent's selector.
 */
int arch_clone_tls(struct sched_task *child, struct sched_task *parent,
                   uintptr_t tls);

/* exec starts a new image: drop the old TLS entries. */
void arch_exec_reset_tls(struct sched_task *t);

/* Thread exit: release this thread's LDT entry. */
void arch_thread_exit_tls(struct sched_task *t);

#endif /* ARCH_I386_TLS_H */
