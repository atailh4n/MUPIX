/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_GDT_H
#define ARCH_GDT_H

#include <stdint.h>

/**
 * 64-bit GDT and TSS (amd64)
 *
 * Selector layout chosen to match IA32_STAR for both syscall/sysret and iretq:
 *   0x00  Null descriptor
 *   0x08  Kernel 64-bit code (DPL 0)
 *   0x10  Kernel 64-bit data (DPL 0)
 *   0x18  User data          (DPL 3 -> selector 0x1B)
 *   0x20  User 64-bit code   (DPL 3 -> selector 0x23)
 *   0x28  64-bit TSS (16 bytes: occupies GDT entries 5 and 6)
 */

#define GDT_KERNEL_CS 0x08u
#define GDT_KERNEL_DS 0x10u
#define GDT_USER_DS   0x1Bu /* entry 3 | RPL 3 */
#define GDT_USER_CS   0x23u /* entry 4 | RPL 3 */
#define GDT_TSS_SEL   0x28u /* entries 5..6 */

#define CPU_GDT_ENTRIES 7

struct gdt_entry
{
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t base_middle;
    uint8_t access;
    uint8_t granularity;
    uint8_t base_high;
} __attribute__((packed));

struct gdt_tss_entry
{
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t base_mid1;
    uint8_t access;
    uint8_t granularity;
    uint8_t base_mid2;
    uint32_t base_high;
    uint32_t reserved;
} __attribute__((packed));

struct gdt_ptr
{
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct tss_entry
{
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

_Static_assert(sizeof(struct gdt_entry) == 8, "gdt_entry must be 8 bytes");
_Static_assert(sizeof(struct gdt_tss_entry) == 16, "gdt_tss_entry must be 16 bytes");
_Static_assert(sizeof(struct tss_entry) == 104, "tss_entry must be 104 bytes");

struct cpu;

void gdt_init(void);
void gdt_init_cpu(struct cpu *c);
void tss_set_stack(uintptr_t stack);

#endif /* ARCH_GDT_H */
