// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_IDT_H
#define ARCH_IDT_H

#include <stdint.h>

/**
 * 64-bit IDT and uniform interrupt/syscall register frame (amd64).
 *
 * Ordinary traps, IRQs, int 0x80 and SYSCALL share this frame.
 * NMI, #DF and #MC have dedicated IST entries in vectors.S.
 */

struct regs
{
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t int_no, err_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

_Static_assert(sizeof(struct regs) == 22 * 8, "struct regs size mismatch");

typedef void (*isr_t)(struct regs *);

void idt_init(void);
void idt_load_ap(void);
void idt_register_handler(uint8_t vector, isr_t handler);

/* Enter Ring 3 directly using a prepared struct regs (in vectors.S). */
void arch_resume_user_frame(const struct regs *r) __attribute__((noreturn));

#endif /* ARCH_IDT_H */
