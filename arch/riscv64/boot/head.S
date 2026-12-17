// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/smp.h>

/*
 * MUPIX riscv64 entry point.
 *
 * OpenSBI enters S-mode at 0x80200000 (QEMU virt) with:
 *   a0 = hart id
 *   a1 = physical address of the device tree
 * paging disabled and interrupts disabled.
 *
 * This file is the identity-mapped bootstrap.  It builds a two-entry
 * Sv39 root (identity for the boot stub itself, direct map for RAM),
 * enables paging and enters the kernel through its direct-map alias.
 * paging_init() (kernel/paging.c) then builds the final, permission-
 * precise tables and enters the higher half.
 *
 * Why not jump straight to the higher half from here?  Empirically
 * (QEMU 11.1.3, OpenSBI 1.8.1) a jump to a not-yet-translated virtual
 * address immediately after `csrw satp` raises a page fault even though
 * the tables are correct (verified with `info mem` and debugger walks),
 * while the same access succeeds once the switch has settled.  The
 * direct-map hop gives us a working translation to run the final switch
 * from.
 *
 * Cold-boot secondary harts (if the firmware hands them the payload at
 * all) must be parked before touching the stack or .bss: they share the
 * same initial state as the boot hart and would otherwise corrupt its
 * stack.  They keep running with satp = 0 (paging is per hart), so the
 * boot hart's mappings do not affect them.  They are brought up later
 * through SBI HSM (ap_entry_stub below), not from here.
 */

    .section .text.boot
    .globl _start
_start:
    /*
     * Exactly one hart runs the kernel, the others park.  The boot hart
     * id is not assumed to be 0: OpenSBI may pick any hart as the cold
     * boot hart (with -smp 4 on QEMU it boots hart 2).  The first hart
     * to arrive claims the lock.
     */
    la      t0, boot_lock
    li      t1, 1
    amoswap.d t2, t1, (t0)
    bnez    t2, .Lpark

    /* 16-byte aligned boot stack, in .boot.data (identity mapped). */
    la      sp, boot_stack_top
    andi    sp, sp, -16

    /* Zero the bootstrap root table (one 4 KiB page). */
    la      t0, boot_root
    li      t1, 4096
    add     t1, t0, t1
.Lzero_root:
    sd      zero, 0(t0)
    addi    t0, t0, 8
    bltu    t0, t1, .Lzero_root

    /*
     * Leaf PTE for physical 0x80000000 (QEMU virt RAM).
     * PTE = (PA >> 12) << 10 | flags, flags V=1 R=2 W=4 X=8 A=64 D=128.
     * A and D are set in software: cores with Svade fault on a clear
     * A/D bit, and setting them is harmless where hardware updates them.
     */
    li      t0, 0x80000000
    srli    t0, t0, 12
    slli    t0, t0, 10
    la      t2, boot_root

    /* root[2]: identity map of [0x80000000, 0xC0000000), R+W+X, so the
     * instructions after `csrw satp` are still fetchable. */
    li      t1, 0xCF
    or      t3, t0, t1
    sd      t3, 2*8(t2)

    /* root[258]: direct map of RAM at 0xFFFFFFC080000000, R+W+X.  X is
     * needed because the kernel is entered through this alias; the
     * final direct map built by paging_init() is R+W. */
    li      t1, 0xCF
    or      t3, t0, t1
    li      t4, 258*8
    add     t4, t2, t4
    sd      t3, 0(t4)

    /*
     * Also map the 1 GiB direct-map leaf that contains the device tree:
     * with more than a gigabyte of RAM OpenSBI places the DTB high in
     * memory, and both paging_init() and the memmap builder read it
     * through the direct map before any of the final tables exist.
     * a1 is the DTB physical address and is preserved.
     */
    li      t0, 0xFFFFFFC000000000
    add     t0, t0, a1           /* direct-map VA of the DTB */
    srli    t0, t0, 30
    andi    t0, t0, 0x1FF        /* L2 index */
    slli    t0, t0, 3
    add     t2, t2, t0
    srli    t0, a1, 30
    slli    t0, t0, 30           /* 1 GiB chunk base */
    srli    t0, t0, 12
    slli    t0, t0, 10
    li      t1, 0xCF
    or      t0, t0, t1
    sd      t0, 0(t2)

    /* satp = Sv39 mode | root PPN. */
    la      t0, boot_root
    srli    t0, t0, 12
    li      t1, 8
    slli    t1, t1, 60
    or      t0, t0, t1
    csrw    satp, t0
    sfence.vma

    /*
     * Boot hand-off values the higher half cannot compute for itself
     * (it cannot take a PC-relative reference to this identity-linked
     * region):
     *   a3 = physical base of the boot region   (for the AP trampoline map)
     *   a4 = AP boot parameter table            (written by the BSP)
     *   a5 = AP entry stub                     (HSM start address)
     *   a2 = physical load address of the kernel image
     */
    la      a3, _start
    la      a4, ap_boot_params
    la      a5, ap_entry_stub
    la      a2, __boot_end
    li      t0, 0xFFFFFFC000000000
    add     t0, t0, a2
    jr      t0

.Lpark:
    wfi
    j       .Lpark

/*
 * ap_entry_stub - secondary-hart entry, reached through SBI HSM
 * hart_start(hartid, ap_entry_stub, 0).
 *
 * The hart is in S-mode with paging OFF (satp = 0), interrupts off,
 * a0 = hartid and a1 = opaque (unused).  Registers only until satp is
 * loaded: every address touched here is a physical one.
 *
 * Sequence:
 *   1. bounds-check the hart id against the parameter table,
 *   2. read {satp, stack top, C entry} for this hart from .boot.data,
 *   3. write satp and flush the TLB (and the instruction cache),
 *   4. from now on the hart executes at this same identity address, which
 *      paging_init() maps in the kernel root for exactly this hand-off,
 *   5. switch to the kernel stack and jump to the higher-half C entry.
 *
 * Nothing is shared between harts: each one reads its own table slot.
 */
    .balign 4
    .globl ap_entry_stub
ap_entry_stub:
    li      t0, AP_PARAM_HARTS
    bgeu    a0, t0, .Lap_park

    /* t1 = &ap_boot_params[hartid] (32-byte stride, AP_PARAM_SHIFT). */
    slli    t1, a0, AP_PARAM_SHIFT
    la      t0, ap_boot_params
    add     t1, t0, t1

    ld      t0, AP_PARAM_SATP(t1)
    ld      a2, AP_PARAM_STACK_TOP(t1)   /* higher-half VA */
    ld      a3, AP_PARAM_ENTRY(t1)       /* higher-half VA */

    /*
     * The next fetch after this write still happens at the identity
     * address above: the final root keeps the boot region mapped so the
     * switch can complete.  sfence.vma drops stale translations;
     * fence.i makes the new instruction stream visible.
     */
    csrw    satp, t0
    sfence.vma
    fence.i

    mv      sp, a2
    andi    sp, sp, -16
    jr      a3

.Lap_park:
    wfi
    j       .Lap_park

    /*
     * Kernel entry, first executed through the direct-map alias.
     * Clears .bss and switches to the kernel stack before calling C.
     */
    .section .text
    .globl higher_half_entry
higher_half_entry:
    /* Clear .bss between the linker-provided bounds (8-byte aligned). */
    la      t0, __bss_start
    la      t1, __bss_end
    bgeu    t0, t1, .Lbss_done
.Lbss_clear:
    sd      zero, 0(t0)
    addi    t0, t0, 8
    bltu    t0, t1, .Lbss_clear
.Lbss_done:

    la      sp, kernel_stack_top
    andi    sp, sp, -16

    /* riscv64_main(hartid, dtb, kernel physical base, boot base,
     * AP parameter table, AP stub): a0-a5 pass through unchanged. */
    call    riscv64_main

.Lhang:
    wfi
    j       .Lhang

    .section .boot.data, "aw", @progbits
    .balign 8
boot_lock:
    .dword 0

    .balign 16
boot_stack:
    .space 4096
boot_stack_top:

    .balign 4096
boot_root:
    .space 4096

    /*
     * AP boot parameter table, one 32-byte slot per hart id (see
     * arch/smp.h).  The BSP fills it through the direct map just before
     * SBI HSM hart_start; the stub reads it with paging off.
     */
    .balign 32
    .globl ap_boot_params
ap_boot_params:
    .space AP_PARAM_HARTS * AP_PARAM_STRIDE

    .section .bss
    .balign 16
/*
 * 64 KiB: the boot VFS self-test walks a path through vfs_lookup()
 * (~10 KiB of component/path arrays) and then into FAT32, whose read
 * path keeps a 4 KiB bounce buffer on the stack.  The i386 task stack is
 * sized for the same chain (TASK_KERNEL_STACK_SIZE = 32 KiB); the boot
 * stack here is the only stack before the first task switch, so it gets
 * double that for headroom.
 */
kernel_stack:
    .space 65536
kernel_stack_top:
