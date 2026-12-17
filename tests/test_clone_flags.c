// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: clone(2) flag validation (process_clone_flags_ok).
 *
 * The rule is a pure function in kernel/include/kernel/process.h, shared
 * with the syscall, so it is tested directly here.
 */
#include <stdio.h>

#include <kernel/process.h>

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                        \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                        \
            failures++;                                                        \
        }                                                                      \
    } while (0)

int main(void)
{
    const uint32_t thread_base =
        CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND;

    printf("clone flag validation:\n");

    /* Valid combinations. */
    CHECK("plain fork flags (0)", process_clone_flags_ok(0) == 0);
    CHECK("clone(SIGCHLD) is fork", process_clone_flags_ok(CLONE_SIGCHLD) == 0);
    CHECK("thread base without THREAD is a process",
          process_clone_flags_ok(thread_base) == 0);
    CHECK("CLONE_THREAD with VM|FS|FILES|SIGHAND",
          process_clone_flags_ok(thread_base | CLONE_THREAD) == 0);
    CHECK("thread + SETTLS/SETTIDs/CLEARTID",
          process_clone_flags_ok(thread_base | CLONE_THREAD | CLONE_SETTLS |
                                 CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                                 CLONE_CHILD_CLEARTID) == 0);
    CHECK("CLONE_SYSVSEM is accepted and ignored",
          process_clone_flags_ok(thread_base | CLONE_THREAD |
                                 CLONE_SYSVSEM) == 0);
    CHECK("CLONE_DETACHED is accepted and ignored",
          process_clone_flags_ok(thread_base | CLONE_THREAD |
                                 CLONE_DETACHED) == 0);
    CHECK("CLONE_CHILD_CLEARTID alone is accepted",
          process_clone_flags_ok(CLONE_CHILD_CLEARTID) == 0);

    /*
     * These are Linux's numbers and a libc's flag word must mean the same
     * here.  An earlier MUPIX release had the two child-tid bits swapped,
     * which silently turned musl's CLEARTID into SETTID.
     */
    CHECK("CLONE_CHILD_CLEARTID is Linux's 0x00200000",
          CLONE_CHILD_CLEARTID == 0x00200000u);
    CHECK("CLONE_CHILD_SETTID is Linux's 0x01000000",
          CLONE_CHILD_SETTID == 0x01000000u);

    /* Rejections. */
    CHECK("CLONE_THREAD alone", process_clone_flags_ok(CLONE_THREAD) == -1);
    CHECK("CLONE_THREAD missing FILES",
          process_clone_flags_ok(CLONE_VM | CLONE_FS | CLONE_SIGHAND |
                                 CLONE_THREAD) == -1);
    CHECK("CLONE_THREAD missing SIGHAND",
          process_clone_flags_ok(CLONE_VM | CLONE_FS | CLONE_FILES |
                                 CLONE_THREAD) == -1);
    CHECK("CLONE_THREAD forbids a termination signal",
          process_clone_flags_ok(thread_base | CLONE_THREAD |
                                 CLONE_SIGCHLD) == -1);
    CHECK("CLONE_SIGHAND requires CLONE_VM",
          process_clone_flags_ok(CLONE_SIGHAND | CLONE_SIGCHLD) == -1);
    CHECK("only SIGCHLD is a supported signal",
          process_clone_flags_ok(0x0000000F) == -1);
    CHECK("unknown bit rejected",
          process_clone_flags_ok(0x80000000u) == -1);
    CHECK("CLONE_NEWNS-style bit rejected",
          process_clone_flags_ok(CLONE_VM | 0x00020000u) == -1);

    if (failures)
    {
        printf("clone flags: %d FAILED\n", failures);
        return 1;
    }
    printf("clone flags: all passed\n");
    return 0;
}
