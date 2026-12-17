/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_TLS_H
#define KERNEL_TLS_H

#include <stdint.h>

/*
 * struct user_desc: the descriptor set_thread_area(2) installs (i386).
 *
 * This is Linux's 16-byte layout (asm/ldt.h), bitfield packing included:
 * on a little-endian machine the flags word at offset 12 is laid out with
 * the first declared field in the least significant bit:
 *
 *   bit 0      seg_32bit       32-bit segment (D/B)
 *   bits 1-2   contents        0 data, 1 code (expand-down for data)
 *   bit 3      read_exec_only  read-only / execute-only
 *   bit 4      limit_in_pages  limit is in 4 KiB units (G)
 *   bit 5      seg_not_present descriptor is not present
 *   bit 6      useable         available for software (AVL)
 *
 * musl's i386 __set_thread_area() builds exactly this structure on its
 * stack (0x51 in the flags word: seg_32bit | limit_in_pages | useable)
 * with base_addr = the thread pointer and entry_number = -1, and
 * clone(CLONE_SETTLS) passes a pointer to one as the tls argument.
 * The ABI is documented in sdk/ABI.md.
 */
struct user_desc
{
    unsigned int entry_number;
    unsigned int base_addr;
    unsigned int limit;
    unsigned int seg_32bit : 1;
    unsigned int contents : 2;
    unsigned int read_exec_only : 1;
    unsigned int limit_in_pages : 1;
    unsigned int seg_not_present : 1;
    unsigned int useable : 1;
};

#endif /* KERNEL_TLS_H */
