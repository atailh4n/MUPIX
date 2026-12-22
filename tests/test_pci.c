// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the pure PCI helpers (kernel/pci.h plus the
 * riscv64 ECAM addressing in arch/riscv64/include/arch/pci.h): ECAM offset
 * computation with bounds, BAR size decoding (32-bit, I/O and the 64-bit
 * pair), the MMIO window allocator with alignment and occupancy, the x86
 * mechanism-#1 config address encoding, BAR address validation and range
 * overlap checks.
 *
 * The helpers are header-only inline functions, so this suite compiles the
 * real code with no arch dependencies beyond <stdint.h>.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <arch/pci.h>

static int tests_passed;
static int tests_failed;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                        \
            tests_passed++;                                                    \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                        \
            tests_failed++;                                                    \
        }                                                                      \
    } while (0)

/* 256 buses * 1 MiB, the QEMU virt ECAM size. */
#define ECAM_SIZE (256ull << 20)

static void test_ecam_offset(void)
{
    uint64_t off;

    printf("ECAM offsets\n");

    CHECK(pci_ecam_offset(0, 0, 0, 0, 4, ECAM_SIZE, 0, 255, &off) == 0 &&
          off == 0, "bus 0 dev 0 fn 0 off 0 is the ECAM base");

    CHECK(pci_ecam_offset(1, 2, 3, 0x10, 4, ECAM_SIZE, 0, 255, &off) == 0 &&
          off == ((1ull << 20) | (2ull << 15) | (3ull << 12) | 0x10),
          "bus/dev/fn/off compose the documented layout");

    CHECK(pci_ecam_offset(255, 31, 7, 0xffc, 4, ECAM_SIZE, 0, 255, &off) == 0 &&
          off == (ECAM_SIZE - 4), "last bus, last register, 4 bytes fits");

    CHECK(pci_ecam_offset(0, 0, 0, 0, 5, ECAM_SIZE, 0, 255, &off) == -1,
          "width 5 rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 0, 0, ECAM_SIZE, 0, 255, &off) == -1,
          "width 0 rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 2, 4, ECAM_SIZE, 0, 255, &off) == -1,
          "unaligned 4-byte access rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 0xffe, 4, ECAM_SIZE, 0, 255, &off) == -1,
          "access straddling the 4 KiB config space rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 0x1000, 4, ECAM_SIZE, 0, 255, &off) == -1,
          "offset past 0xfff rejected");
    CHECK(pci_ecam_offset(0, 32, 0, 0, 4, ECAM_SIZE, 0, 255, &off) == -1,
          "slot 32 rejected");
    CHECK(pci_ecam_offset(0, 0, 8, 0, 4, ECAM_SIZE, 0, 255, &off) == -1,
          "function 8 rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 0, 4, 0x1000, 0, 255, &off) == 0 &&
          off == 0, "small ECAM accepts bus 0 only");

    /* Bus range: with first=1, bus 0 is outside even though it is inside
     * the ECAM size. */
    CHECK(pci_ecam_offset(0, 0, 0, 0, 4, ECAM_SIZE, 1, 255, &off) == -1,
          "bus below bus-range rejected");
    CHECK(pci_ecam_offset(1, 0, 0, 0, 4, ECAM_SIZE, 1, 255, &off) == 0,
          "first bus of bus-range accepted");
    CHECK(pci_ecam_offset(2, 0, 0, 0, 4, 0x300000, 0, 2, &off) == 0,
          "last bus inside a 3-bus ECAM accepted");
    CHECK(pci_ecam_offset(3, 0, 0, 0, 4, 0x300000, 0, 2, &off) == -1,
          "bus above bus-range rejected");
    CHECK(pci_ecam_offset(0, 0, 0, 0, 4, 0x200000, 0, 2, &off) == 0 &&
          off == 0, "bus 0 is within the ECAM size");
    CHECK(pci_ecam_offset(2, 0, 0, 0, 4, 0x200000, 0, 2, &off) == -1,
          "bus inside bus-range but past the ECAM size rejected");
}

static void test_bar_sizes(void)
{
    printf("BAR size decoding\n");

    /* A 4 KiB memory BAR: mask has address bits 31:12 set. */
    CHECK(pci_bar_size32(0xfffff000u, 0) == 0x1000u, "4 KiB memory BAR");
    /* 16 MiB: mask 0xff000000 | flags. */
    CHECK(pci_bar_size32(0xff000000u | 0x4u, 0) == 0x1000000u,
          "16 MiB memory BAR ignores the type bits");
    /* A 256-byte I/O BAR: mask 0xffffff00 | 0x1. */
    CHECK(pci_bar_size32(0xffffff01u, 1) == 0x100u, "256-byte I/O BAR");
    /* I/O keeps bit 1 as a flag: 0xfffffffd is a 4-byte I/O BAR. */
    CHECK(pci_bar_size32(0xfffffffdu, 1) == 4u, "4-byte I/O BAR");

    CHECK(pci_bar_size32(0xffffffffu, 0) == 0, "all-ones memory mask is absent");
    CHECK(pci_bar_size32(0xffffffffu, 1) == 0, "all-ones I/O mask is absent");
    CHECK(pci_bar_size32(0xfffffff0u, 0) == 0x10u, "minimum 16-byte memory BAR");
    CHECK(pci_bar_size32(0xffff0000u, 0) == 0x10000u, "64 KiB BAR");

    /* 64-bit pair: low word flags only, high word pure address. */
    CHECK(pci_bar_size64(0xfffff004u, 0xffffffffu) == 0x1000u,
          "64-bit 4 KiB BAR from the pair");
    CHECK(pci_bar_size64(0x00000004u, 0xfffffff0u) == (1ull << 36),
          "64-bit 64 GiB BAR spans into the high word");
    CHECK(pci_bar_size64(0x00000004u, 0xffffffffu) == (1ull << 32),
          "64-bit BAR with only the low word sized");
    CHECK(pci_bar_size64(0xffffffffu, 0xffffffffu) == 0,
          "all-ones pair is absent");
    CHECK(pci_bar_size64(0x00000000u, 0x00000000u) == 0,
          "all-zero pair is absent");

    CHECK(pci_bar_is_io(0x1u) == 1, "I/O BAR flag");
    CHECK(pci_bar_is_io(0x4u) == 0, "memory BAR is not I/O");
    CHECK(pci_bar_is_64bit(0x4u) == 1, "64-bit memory BAR type");
    CHECK(pci_bar_is_64bit(0x0u) == 0, "32-bit memory BAR type");
    CHECK(pci_bar_is_64bit(0x1u) == 0, "I/O BAR is never 64-bit");

    CHECK(pci_header_multifunction(0x80u) == 1, "header type bit 7 is multifunction");
    CHECK(pci_header_multifunction(0x00u) == 0, "normal header is single-function");
    CHECK(pci_header_bar_count(0x00u) == 6, "normal header has 6 BARs");
    CHECK(pci_header_bar_count(0x80u) == 6, "multifunction bit is not the layout");
    CHECK(pci_header_bar_count(0x01u) == 2, "bridge header has 2 BARs");
    CHECK(pci_header_bar_count(0x02u) == 0, "cardbus header has no BARs");
}

static void test_window_alloc(void)
{
    pci_window_t win;
    pci_range_t taken[4];
    uint64_t a, b, c;

    printf("MMIO window allocation\n");

    /* Natural alignment: a 64 KiB BAR in a window based at 0x40000000+0x1000
     * lands at the next 64 KiB boundary. */
    win = (pci_window_t){ .base = 0x40001000u, .size = 0x100000u,
                          .next = 0x40001000u };
    CHECK(pci_window_alloc(&win, 0x10000u, NULL, 0, &a) == 0 &&
          a == 0x40010000u, "64 KiB BAR is aligned up");
    CHECK(win.next == 0x40020000u, "cursor advances past the allocation");

    /* Sequential allocations pack without overlap. */
    CHECK(pci_window_alloc(&win, 0x1000u, NULL, 0, &b) == 0 &&
          b == 0x40020000u, "next 4 KiB BAR follows");
    CHECK(pci_window_alloc(&win, 0x1000u, NULL, 0, &c) == 0 &&
          c == 0x40021000u, "and the one after");

    /* Occupancy: a taken range forces the allocator past it. */
    win = (pci_window_t){ .base = 0x40000000u, .size = 0x10000u,
                          .next = 0x40000000u };
    taken[0] = (pci_range_t){ .base = 0x40000000u, .size = 0x1000u };
    CHECK(pci_window_alloc(&win, 0x1000u, taken, 1, &a) == 0 &&
          a == 0x40001000u, "allocation skips an occupied range");

    /* Overlapping ranges and alignment combined: cursor starts inside the
     * taken range, the first candidate overlaps, the next aligned hole wins. */
    win = (pci_window_t){ .base = 0x40000000u, .size = 0x100000u,
                          .next = 0x40000000u };
    taken[0] = (pci_range_t){ .base = 0x40000000u, .size = 0x3000u };
    taken[1] = (pci_range_t){ .base = 0x40010000u, .size = 0x10000u };
    CHECK(pci_window_alloc(&win, 0x10000u, taken, 2, &a) == 0 &&
          a == 0x40020000u, "skips two occupied ranges and stays aligned");

    /* Exhaustion: a BAR larger than the remaining window fails without
     * moving the cursor. */
    win = (pci_window_t){ .base = 0x40000000u, .size = 0x1000u,
                          .next = 0x40000000u };
    CHECK(pci_window_alloc(&win, 0x2000u, NULL, 0, &a) == -1,
          "BAR larger than the window is rejected");
    CHECK(win.next == 0x40000000u, "cursor unchanged on failure");

    win = (pci_window_t){ .base = 0x40000000u, .size = 0x2000u,
                          .next = 0x40001000u };
    CHECK(pci_window_alloc(&win, 0x2000u, NULL, 0, &a) == -1,
          "BAR that no longer fits the tail is rejected");

    /* Invalid sizes. */
    win = (pci_window_t){ .base = 0x40000000u, .size = 0x10000u,
                          .next = 0x40000000u };
    CHECK(pci_window_alloc(&win, 0, NULL, 0, &a) == -1, "size 0 rejected");
    CHECK(pci_window_alloc(&win, 0x3000u, NULL, 0, &a) == -1,
          "non-power-of-two size rejected");
    CHECK(pci_window_alloc(&win, 0x1000u, NULL, 0, NULL) == -1,
          "NULL output rejected");

    /* An empty window (no matching DTB ranges entry) never allocates. */
    win = (pci_window_t){ .base = 0, .size = 0, .next = 0 };
    CHECK(pci_window_alloc(&win, 0x10u, NULL, 0, &a) == -1,
          "empty window rejected");

    /* Occupancy exactly adjacent: not an overlap. */
    win = (pci_window_t){ .base = 0x40000000u, .size = 0x10000u,
                          .next = 0x40000000u };
    taken[0] = (pci_range_t){ .base = 0x40000000u, .size = 0x1000u };
    CHECK(pci_window_alloc(&win, 0x1000u, taken, 1, &b) == 0 &&
          b == 0x40001000u, "adjacent range is not an overlap");

    /* Alignment helpers. */
    CHECK(pci_align_up(0x1000u, 0x1000u) == 0x1000u, "aligned value unchanged");
    CHECK(pci_align_up(0x1001u, 0x1000u) == 0x2000u, "unaligned value rounded up");
    CHECK(pci_align_up(5u, 8u) == 8u, "small alignment");
    CHECK(pci_is_power_of_two(0x1000u) == 1, "0x1000 is a power of two");
    CHECK(pci_is_power_of_two(0x1800u) == 0, "0x1800 is not");
    CHECK(pci_is_power_of_two(0) == 0, "0 is not a power of two");
}

static void test_config_address(void)
{
    printf("x86 mechanism #1 config address\n");

    CHECK(pci_config_address_x86(0, 0, 0, 0) == 0x80000000u,
          "bus 0 dev 0 fn 0 reg 0 is the enable bit alone");
    CHECK(pci_config_address_x86(0, 3, 0, 0) == 0x80001800u,
          "slot 3 sits at bits 15:11");
    CHECK(pci_config_address_x86(0, 0, 1, 0x10) == 0x80000110u,
          "function and register compose");
    CHECK(pci_config_address_x86(0xff, 31, 7, 0xfc) == 0x80fffffcu,
          "last bus/slot/function/register");
    CHECK(pci_config_address_x86(256, 0, 0, 0) == 0,
          "bus 256 rejected");
    CHECK(pci_config_address_x86(0, 32, 0, 0) == 0,
          "slot 32 rejected");
    CHECK(pci_config_address_x86(0, 0, 8, 0) == 0,
          "function 8 rejected");
    CHECK(pci_config_address_x86(0, 0, 0, 0x100) == 0,
          "register past 0xff rejected");
    CHECK(pci_config_address_x86(0, 0, 0, 2) == 0,
          "unaligned register rejected");
}

static void test_bar_addr_ok(void)
{
    printf("BAR address validation\n");

    CHECK(pci_bar_addr_ok(0xfe000000u, 0x4000u, 0x100000000ull) == 1,
          "aligned 32-bit MMIO BAR accepted");
    CHECK(pci_bar_addr_ok(0, 0x1000u, 0x100000000ull) == 0,
          "address 0 is unassigned");
    CHECK(pci_bar_addr_ok(0x1000u, 0, 0x100000000ull) == 0,
          "zero size rejected");
    CHECK(pci_bar_addr_ok(0x1008u, 0x1000u, 0x100000000ull) == 0,
          "misaligned BAR rejected");
    CHECK(pci_bar_addr_ok(0x1000u, 0x3000u, 0x100000000ull) == 0,
          "size not a power of two is rejected");
    CHECK(pci_bar_addr_ok(0x1000u, 0x1000u, 0x1800u) == 0,
          "BAR past a non-aligned limit rejected");
    CHECK(pci_bar_addr_ok(0xfffff000u, 0x1000u, 0x100000000ull) == 1,
          "BAR ending exactly at 4 GiB accepted");
    CHECK(pci_bar_addr_ok(0xc000u, 0x40u, 0x10000u) == 1,
          "I/O BAR inside 64 KiB accepted");
    CHECK(pci_bar_addr_ok(0xffc0u, 0x40u, 0x10000u) == 1,
          "I/O BAR ending at 0x10000 accepted");
    CHECK(pci_bar_addr_ok(0xffc0u, 0x80u, 0x10000u) == 0,
          "I/O BAR past 64 KiB rejected");
    CHECK(pci_bar_addr_ok(0x800000000ull, 0x1000u, 0x100000000ull) == 0,
          "64-bit BAR above 4 GiB rejected by a 32-bit limit");

    /* 64-bit firmware BAR width gating (MUPIX 0.8-A). */
    const uint64_t limit48 = 0x0001000000000000ull;
    CHECK(pci_bar_addr_ok_for_width(0x3800000000ull, 0x4000u, limit48, 1) == 1,
          "64-bit firmware BAR above 4 GiB accepted on 64-bit target");
    CHECK(pci_bar_addr_ok_for_width(0x3800000000ull, 0x4000u, limit48, 0) == 0,
          "64-bit firmware BAR above 4 GiB rejected on 32-bit target");
    CHECK(pci_bar_addr_ok_for_width(0x0001000000000000ull, 0x4000u, limit48, 1) == 0,
          "64-bit firmware BAR at 48-bit limit rejected");
}

static void test_msi_format(void)
{
    uint64_t addr = 0;
    uint32_t data = 0;

    printf("x86/amd64 MSI formatting\n");

    CHECK(pci_msi_format_x86(0, 0x40u, &addr, &data) == 0 &&
          addr == 0xFEE00000ULL && data == 0x40u,
          "BSP APIC 0 vector 0x40 encodes correctly");
    CHECK(pci_msi_format_x86(7, 0x5Fu, &addr, &data) == 0 &&
          addr == 0xFEE07000ULL && data == 0x5Fu,
          "APIC 7 vector 0x5F encodes destination ID in bits 19:12");
    CHECK(pci_msi_format_x86(256, 0x40u, &addr, &data) == -1,
          "APIC ID > 255 rejected for physical xAPIC MSI");
    CHECK(pci_msi_format_x86(0, 0x1Fu, &addr, &data) == -1,
          "exception vector < 0x20 rejected");
    CHECK(pci_msi_format_x86(0, 0xFFu, &addr, &data) == -1,
          "spurious vector 0xFF rejected");
    CHECK(pci_msi_format_x86(0, 0x40u, NULL, &data) == -1,
          "NULL output rejected");
}

static void test_range_overlaps(void)
{
    pci_range_t taken[3];

    printf("range overlap\n");

    taken[0] = (pci_range_t){ .base = 0x1000u, .size = 0x1000u };
    taken[1] = (pci_range_t){ .base = 0x4000u, .size = 0x2000u };

    CHECK(pci_range_overlaps(taken, 2, 0x1000u, 0x1000u) == 1,
          "identical range overlaps");
    CHECK(pci_range_overlaps(taken, 2, 0x1800u, 0x1000u) == 1,
          "partial overlap at the end");
    CHECK(pci_range_overlaps(taken, 2, 0x0f00u, 0x200u) == 1,
          "partial overlap at the start");
    CHECK(pci_range_overlaps(taken, 2, 0x3000u, 0x1000u) == 0,
          "range in the gap between taken entries is free");
    CHECK(pci_range_overlaps(taken, 2, 0x2000u, 0x2000u) == 0,
          "adjacent range is not an overlap");
    CHECK(pci_range_overlaps(taken, 2, 0x5000u, 0x1000u) == 1,
          "inside a taken range");
    CHECK(pci_range_overlaps(taken, 2, 0x6000u, 0x1000u) == 0,
          "after every taken range");
    CHECK(pci_range_overlaps(taken, 2, 0u, 0u) == 0,
          "zero size never overlaps");
    CHECK(pci_range_overlaps(NULL, 0, 0x1000u, 0x1000u) == 0,
          "empty table never overlaps");
    taken[1].size = 0;
    CHECK(pci_range_overlaps(taken, 2, 0x4000u, 0x1000u) == 0,
          "empty taken entry is skipped");
}

static void test_window_match(void)
{
    pci_window_spec_t full[3];
    pci_window_spec_t one[1];

    printf("window selection\n");

    memset(full, 0, sizeof(full));
    full[0].is_io = 1;
    full[1].is_64bit = 0;
    full[2].is_64bit = 1;

    CHECK(pci_window_for_bar(full, 3, 1, 0) == 0, "I/O BAR takes the I/O window");
    CHECK(pci_window_for_bar(full, 3, 0, 0) == 1,
          "32-bit memory BAR takes the 32-bit window");
    CHECK(pci_window_for_bar(full, 3, 0, 1) == 2,
          "64-bit memory BAR takes the 64-bit window");

    memset(one, 0, sizeof(one));
    CHECK(pci_window_for_bar(one, 1, 0, 1) == 0,
          "64-bit BAR falls back to a lone 32-bit window");
    CHECK(pci_window_for_bar(one, 1, 1, 0) == -1,
          "I/O BAR finds no memory window");
    CHECK(pci_window_for_bar(one, 0, 0, 0) == -1, "no windows at all");

    one[0].is_64bit = 1;
    CHECK(pci_window_for_bar(one, 1, 0, 0) == 0,
          "32-bit BAR falls back to a lone 64-bit window");
}

static void test_bar_size_valid(void)
{
    printf("BAR size validation\n");

    CHECK(pci_bar_size_valid(0x1000u) == 0x1000u, "4 KiB is valid");
    CHECK(pci_bar_size_valid(0x10u) == 0x10u, "16 bytes is the minimum");
    CHECK(pci_bar_size_valid(0x8u) == 0, "below the minimum is rejected");
    CHECK(pci_bar_size_valid(0x1800u) == 0, "non-power-of-two is rejected");
    CHECK(pci_bar_size_valid(0) == 0, "zero is rejected");
}

int main(void)
{
    test_ecam_offset();
    test_bar_sizes();
    test_window_alloc();
    test_config_address();
    test_bar_addr_ok();
    test_range_overlaps();
    test_window_match();
    test_bar_size_valid();
    test_msi_format();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed != 0;
}
