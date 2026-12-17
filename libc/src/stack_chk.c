// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * Userland stack-protector runtime.
 *
 * Linked into user binaries only (LIBC_USER_OBJS in the Makefile); the
 * kernel has its own definition in kernel/panic.c.  crt0 seeds the
 * guard from getrandom() before calling main(), so every protected C
 * function runs with a real canary.
 */
uintptr_t __stack_chk_guard;

__attribute__((noreturn, no_stack_protector))
void __stack_chk_fail(void)
{
    printf("stack smashing detected\n");
    exit(127);
    for (;;)
        ;
}
