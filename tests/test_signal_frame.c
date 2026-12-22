// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: S2 signal frames and encodings (plan 00 §3.1).
 *
 * The three user frames are pure data layouts shared by C and the sigreturn
 * stubs, so they can be checked on the host: sizes, field offsets the asm
 * depends on, and the generic mask/signum helpers.  Compiles the real
 * kernel/process/signal.c for the disposition lifecycle.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <kernel/signal.h>

/* All three arch headers in one TU: unique guards and struct names. */
#include "../arch/i386/include/arch/signal.h"
#include "../arch/amd64/include/arch/signal.h"
#include "../arch/riscv64/include/arch/signal.h"

/*
 * The frame layouts are pure data: every offset checked here is one the
 * sigreturn stubs in arch/<arch>/boot (or arch/riscv64/kernel) use directly.
 */
static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                       \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                       \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* Real handler/restorer pointers: only their addresses matter here. */
static void handler_fn(int sig)
{
    (void)sig;
}

static void restorer_fn(void)
{
}

static void test_i386_layout(void)
{
    printf("i386 frame:\n");

    CHECK("frame header then context",
          offsetof(struct i386_sigframe, restorer) == 0 &&
              offsetof(struct i386_sigframe, signum) == 4 &&
              offsetof(struct i386_sigframe, sc) == 8);
    CHECK("frame size", sizeof(struct i386_sigframe) == 56);
    CHECK("context size", sizeof(struct i386_sigcontext) == 48);
    CHECK("context field offsets",
          offsetof(struct i386_sigcontext, edi) == I386_SC_EDI &&
              offsetof(struct i386_sigcontext, eax) == I386_SC_EAX &&
              offsetof(struct i386_sigcontext, eip) == I386_SC_EIP &&
              offsetof(struct i386_sigcontext, eflags) == I386_SC_EFLAGS &&
              offsetof(struct i386_sigcontext, uesp) == I386_SC_UESP &&
              offsetof(struct i386_sigcontext, old_mask_lo) ==
                  I386_SC_OLD_MASK_LO &&
              offsetof(struct i386_sigcontext, old_mask_hi) ==
                  I386_SC_OLD_MASK_HI);
}

static void test_amd64_layout(void)
{
    printf("amd64 frame:\n");

    CHECK("frame header then context",
          offsetof(struct amd64_sigframe, restorer) == 0 &&
              offsetof(struct amd64_sigframe, signum) == 8 &&
              offsetof(struct amd64_sigframe, sc) == 16);
    CHECK("frame size", sizeof(struct amd64_sigframe) == 168);
    CHECK("context size", sizeof(struct amd64_sigcontext) == 152);
    CHECK("general registers are in struct regs order",
          offsetof(struct amd64_sigcontext, r15) == AMD64_GP_R15 &&
              offsetof(struct amd64_sigcontext, r8) == AMD64_GP_R8 &&
              offsetof(struct amd64_sigcontext, rdi) == AMD64_GP_RDI &&
              offsetof(struct amd64_sigcontext, rax) == AMD64_GP_RAX);
    CHECK("context tail offsets",
          offsetof(struct amd64_sigcontext, rip) == AMD64_SC_RIP &&
              offsetof(struct amd64_sigcontext, rflags) == AMD64_SC_RFLAGS &&
              offsetof(struct amd64_sigcontext, rsp) == AMD64_SC_RSP &&
              offsetof(struct amd64_sigcontext, old_mask) ==
                  AMD64_SC_OLD_MASK);
}

static void test_riscv_layout(void)
{
    printf("riscv64 frame:\n");

    CHECK("frame header then context",
          offsetof(struct riscv64_sigframe, restorer) == 0 &&
              offsetof(struct riscv64_sigframe, signum) == 8 &&
              offsetof(struct riscv64_sigframe, sc) == 16);
    CHECK("frame size", sizeof(struct riscv64_sigframe) == 280);
    CHECK("context is GPRs + sepc + old mask",
          sizeof(struct riscv64_sigcontext) == 33 * 8);
    CHECK("GPR order matches the trap frame",
          offsetof(struct riscv64_sigcontext, ra) == 0 &&
              offsetof(struct riscv64_sigcontext, sp) == 8 &&
              offsetof(struct riscv64_sigcontext, a0) == 72 &&
              offsetof(struct riscv64_sigcontext, t6) == 240 &&
              offsetof(struct riscv64_sigcontext, sepc) == 248);
}

static void test_helpers(void)
{
    const sigset_t kk = signal_mask(SIGKILL) | signal_mask(SIGSTOP);

    printf("generic helpers:\n");

    CHECK("signum 1..31 is a valid frame",
          signal_frame_signum_valid(1) && signal_frame_signum_valid(31));
    CHECK("signum 0/32 is not",
          !signal_frame_signum_valid(0) && !signal_frame_signum_valid(32));

    CHECK("sanitize drops bit 0 and unblockables",
          signal_mask_sanitize(SIGSET_FULL | 1ull) ==
              (SIGSET_FULL & ~kk));
    CHECK("sanitize keeps ordinary signals",
          signal_mask_sanitize(signal_mask(SIGUSR1)) ==
              signal_mask(SIGUSR1));

    struct k_sigaction act = {
        .handler = handler_fn,
        .sa_mask = signal_mask(SIGUSR2) | signal_mask(SIGKILL),
        .sa_flags = 0,
    };
    sigset_t m =
        signal_handler_mask(signal_mask(SIGTERM) | signal_mask(SIGSTOP),
                            &act, SIGUSR1);
    CHECK("handler mask = old | sa_mask | sig",
          (m & signal_mask(SIGTERM)) && (m & signal_mask(SIGUSR2)) &&
              (m & signal_mask(SIGUSR1)));
    CHECK("handler mask never hides unblockables",
          (m & kk) == 0 && (m & 1ull) == 0);

    act.sa_flags = SA_NODEFER;
    m = signal_handler_mask(0, &act, SIGUSR1);
    CHECK("SA_NODEFER does not add the delivered signal",
          (m & signal_mask(SIGUSR1)) == 0);
}

static void test_user_abi(void)
{
    printf("user ABI struct:\n");

    CHECK("sigset_t is 64 bits", sizeof(sigset_t) == sizeof(uint64_t));
    CHECK("SIG_DFL/SIG_IGN match the kernel",
          (uintptr_t)SIG_DFL == 0 && (uintptr_t)SIG_IGN == 1);
    CHECK("sa_flags values match",
          SA_NODEFER == 0x40000000u && SA_RESETHAND == 0x80000000u);

    /*
     * libc/include/signal.h declares the same struct with the same field
     * types; on an LP64 host the kernel layout is what libc sees on amd64
     * and riscv64 (i386 is ILP32 and checked by the guest test).
     */
#if UINTPTR_MAX > 0xFFFFFFFFu
    CHECK("mupix_sigaction LP64 layout",
          sizeof(struct mupix_sigaction) == 32 &&
              offsetof(struct mupix_sigaction, handler) == 0 &&
              offsetof(struct mupix_sigaction, sa_mask) == 8 &&
              offsetof(struct mupix_sigaction, sa_flags) == 16 &&
              offsetof(struct mupix_sigaction, restorer) == 24);
#endif
}

static void test_disposition_lifecycle(void)
{
    struct k_sigaction acts[_NSIG];

    printf("disposition lifecycle:\n");

    signal_actions_init(acts);
    CHECK("init clears the restorer", acts[SIGUSR1].restorer == SIG_RESTORER_DFL);

    acts[SIGUSR1].handler = handler_fn;
    acts[SIGUSR1].restorer = restorer_fn;
    acts[SIGUSR1].sa_flags = SA_RESETHAND;

    signal_actions_exec(acts);
    CHECK("exec resets handler and restorer",
          acts[SIGUSR1].handler == SIG_DFL &&
              acts[SIGUSR1].restorer == SIG_RESTORER_DFL &&
              acts[SIGUSR1].sa_flags == 0);

    acts[SIGUSR2].handler = SIG_IGN;
    signal_actions_exec(acts);
    CHECK("exec keeps ignored signals", acts[SIGUSR2].handler == SIG_IGN);
}

/* Run every layout/helper group and report the accumulated failures. */
int main(void)
{
    test_i386_layout();
    test_amd64_layout();
    test_riscv_layout();
    test_helpers();
    test_user_abi();
    test_disposition_lifecycle();

    printf("\n");
    if (failures == 0)
    {
        printf("test_signal_frame: all checks passed\n");
        return 0;
    }
    printf("test_signal_frame: %d check(s) FAILED\n", failures);
    return 1;
}
