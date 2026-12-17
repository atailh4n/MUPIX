/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_USER_H
#define ARCH_I386_USER_H

#include <stdint.h>

/*
 * i386 user-access hooks.
 *
 * Ring 0 can read and write user pages directly (the U/S bit only gates
 * ring 3), so there is no supervisor state to toggle around a user copy:
 * both hooks are no-ops that keep the generic copy helpers uniform across
 * architectures.  The riscv64 equivalent brackets the access with
 * sstatus.SUM (see arch/riscv64/include/arch/user.h).
 */

static inline uintptr_t arch_user_access_begin(void)
{
    return 0;
}

static inline void arch_user_access_end(uintptr_t old)
{
    (void)old;
}

#endif /* ARCH_I386_USER_H */
