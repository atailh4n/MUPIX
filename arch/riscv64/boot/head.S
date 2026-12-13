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
 * Secondary harts must be parked before touching the stack or .bss:
 * they share the same initial state as the boot hart and would
 * otherwise corrupt the boot hart's stack.  They keep running with
 * satp = 0 (paging is per hart), so the boot hart's mappings do not
 * affect them.  (Bringing them up is R3.)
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
     * Enter the kernel through the direct-map alias of its first
     * instruction.  a2 carries the physical load address of the kernel
     * image: a PC-relative reference from higher-half code to a 0x802...
     * symbol would not fit in a 32-bit relocation.
     */
    la      a2, __boot_end
    li      t0, 0xFFFFFFC000000000
    add     t0, t0, a2
    jr      t0

.Lpark:
    wfi
    j       .Lpark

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

    /* riscv64_main(hartid, dtb, kernel physical base): a0/a1/a2 pass
     * through unchanged. */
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
