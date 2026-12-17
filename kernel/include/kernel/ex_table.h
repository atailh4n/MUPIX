/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_EX_TABLE_H
#define KERNEL_EX_TABLE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel exception fixup table (__ex_table).
 *
 * Every low-level usercopy instruction that directly touches user memory
 * records (insn, fixup) in the read-only .ex_table section.  If a
 * concurrent munmap/mprotect or bad pointer causes a supervisor page fault
 * at @insn, the fault handler redirects execution to @fixup instead of
 * panicking the kernel, and the usercopy helper returns -EFAULT cleanly.
 */
typedef struct ex_table_entry
{
    uintptr_t insn;
    uintptr_t fixup;
} ex_table_entry_t;

extern const ex_table_entry_t __ex_table_start[];
extern const ex_table_entry_t __ex_table_end[];

static inline uintptr_t ex_table_lookup(uintptr_t fault_pc)
{
    for (const ex_table_entry_t *e = __ex_table_start;
         e < __ex_table_end; e++)
    {
        if (e->insn == fault_pc)
            return e->fixup;
    }
    return 0;
}

#endif /* KERNEL_EX_TABLE_H */
