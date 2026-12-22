// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <sched.h>

/*
 * Thread launcher.
 *
 * The clone syscall returns twice: in the parent with the child tid, in the
 * child with 0 -- and the child's stack pointer has already been switched
 * to the requested stack.  A C frame cannot survive that, so the syscall is
 * issued from a naked assembly function that, in the child, moves to the
 * new stack and only then calls the C entry point.
 *
 * The spawn descriptor is all machine words so its layout differs only by
 * the word size between architectures.
 */
typedef struct spawn
{
    uintptr_t flags;
    uintptr_t stack;
    uintptr_t ptid;
    uintptr_t ctid;
    uintptr_t tls;
    uintptr_t fn;
    uintptr_t arg;
} spawn_t;

#if defined(__i386__)
/*
 * int thread_spawn(spawn_t *s)
 *
 * [s+0] flags [s+4] stack [s+8] ptid [s+12] ctid [s+16] tls
 * [s+20] fn  [s+24] arg
 *
 * fn/arg are parked below the new stack top. The parent keeps esp in ebp.
 * After int 0x80 the restored registers still hold the
 * stack pointer (ecx), so the child can find everything and the parent can
 * return on its own stack.
 */
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "pushl %ebx\n"
        "pushl %esi\n"
        "pushl %edi\n"
        "pushl %ebp\n"
        "movl 20(%esp), %eax\n"  /* s */
        "movl 4(%eax), %ecx\n"   /* stack */
        "movl 20(%eax), %edx\n"  /* fn */
        "movl %edx, -8(%ecx)\n"
        "movl 24(%eax), %edx\n"  /* arg */
        "movl %edx, -4(%ecx)\n"
        "movl %esp, %ebp\n"     /* keep parent esp off the child stack */
        "movl 0(%eax), %ebx\n"   /* flags */
        "movl 8(%eax), %edx\n"   /* ptid */
        "movl 12(%eax), %esi\n"  /* ctid */
        "movl 16(%eax), %edi\n"  /* tls */
        "movl $59, %eax\n"
        "int $0x80\n"
        "testl %eax, %eax\n"
        "jz 1f\n"
        "movl %ebp, %esp\n" /* parent */
        "popl %ebp\n"
        "popl %edi\n"
        "popl %esi\n"
        "popl %ebx\n"
        "ret\n"
        "1:\n"                  /* child: esp is already the new stack */
        "movl %ecx, %esp\n"
        "subl $8, %esp\n"
        "popl %eax\n"           /* fn */
        "popl %edi\n"           /* arg */
        "subl $12, %esp\n"      /* align before the cdecl call */
        "pushl %edi\n"
        "call *%eax\n"
        "xorl %ebx, %ebx\n"
        "movl $5, %eax\n"       /* SYS_EXIT: only the returning thread */
        "int $0x80\n"
        "ud2\n");
}

#elif defined(__x86_64__)
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "pushq %rbx\n"
        "pushq %rbp\n"
        "movq %rsp, %rbp\n"
        "movq %rdi, %rbx\n"       /* s */
        "movq 8(%rbx), %rsi\n"    /* stack */
        "movq 40(%rbx), %rax\n"   /* fn */
        "movq %rax, -8(%rsi)\n"
        "movq 48(%rbx), %rax\n"   /* arg */
        "movq %rax, -16(%rsi)\n"
        "movq 0(%rbx), %rdi\n"    /* flags */
        "movq 16(%rbx), %rdx\n"   /* ptid */
        "movq 24(%rbx), %r10\n"   /* ctid */
        "movq 32(%rbx), %r8\n"    /* tls */
        "movq $59, %rax\n"
        "syscall\n"
        "testq %rax, %rax\n"
        "jnz 1f\n"
        "movq -8(%rsp), %rax\n"   /* child: fn */
        "movq -16(%rsp), %rdi\n"  /* child: arg */
        "subq $16, %rsp\n"
        "call *%rax\n"
        "xorq %rdi, %rdi\n"
        "movq $5, %rax\n"
        "syscall\n"
        "ud2\n"
        "1:\n"
        "movq %rbp, %rsp\n"
        "popq %rbp\n"
        "popq %rbx\n"
        "ret\n");
}
#elif defined(__riscv)

/*
 * int thread_spawn(spawn_t *s)
 *
 * The descriptor's fields are 8 bytes apart.  Callee-saved registers
 * survive the syscall, so the parent stack pointer, the descriptor and the
 * child function/argument stay valid across the ecall.
 */
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "addi sp, sp, -48\n"
        "sd ra, 40(sp)\n"
        "sd s0, 32(sp)\n"
        "sd s1, 24(sp)\n"
        "sd s2, 16(sp)\n"
        "sd s3, 8(sp)\n"
        "mv s0, sp\n"          /* parent sp */
        "mv s1, a0\n"          /* s */
        "ld a0, 0(s1)\n"       /* flags */
        "ld a1, 8(s1)\n"       /* stack */
        "ld a2, 16(s1)\n"      /* ptid */
        "ld a3, 24(s1)\n"      /* ctid */
        "ld a4, 32(s1)\n"      /* tls */
        /* Park fn/arg below the new stack top: the caller's frame may be
         * gone by the time the child first runs. */
        "ld t0, 40(s1)\n"      /* fn */
        "sd t0, -8(a1)\n"
        "ld t0, 48(s1)\n"      /* arg */
        "sd t0, -16(a1)\n"
        "li a7, 59\n"
        "ecall\n"
        "bnez a0, 1f\n"
        "ld s2, -8(sp)\n"      /* fn */
        "ld s3, -16(sp)\n"     /* arg */
        "addi sp, sp, -16\n"
        "mv a0, s3\n"
        "jalr s2\n"
        "li a0, 0\n"
        "li a7, 5\n"
        "ecall\n"
        "unimp\n"
        "1:\n"
        "mv sp, s0\n"
        "ld ra, 40(sp)\n"
        "ld s0, 32(sp)\n"
        "ld s1, 24(sp)\n"
        "ld s2, 16(sp)\n"
        "ld s3, 8(sp)\n"
        "addi sp, sp, 48\n"
        "ret\n");
}

#else
#error "thread launcher: unsupported architecture"
#endif

/*
 * Create a thread on an explicit stack top.  @extra adds flags (e.g.
 * CLONE_CHILD_CLEARTID); @ptid/@ctid are the matching user words.
 * Returns the child tid or a negative error.
 */
int mupix_thread_start(void (*fn)(void *), void *arg, uintptr_t stack,
                       uintptr_t tls, int *ptid, int *ctid, uintptr_t extra)
{
    spawn_t s;

    if (!fn || !stack || (stack & 15u))
        return -1;

    s.flags = CLONE_THREAD_FLAGS | extra | (tls ? CLONE_SETTLS : 0);
    s.stack = stack;
    s.ptid = (uintptr_t)ptid;
    s.ctid = (uintptr_t)ctid;
    s.tls = tls;
    s.fn = (uintptr_t)fn;
    s.arg = (uintptr_t)arg;

    return thread_spawn(&s);
}
