// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the pure device helpers (kernel/device.h): the
 * user/device MMIO area check and the I/O port range check.
 *
 * The helpers are header-only inline functions with no arch or kernel
 * dependencies, so this suite compiles the real code against the host
 * headers.  The object/mapping half of kernel/device/device.c needs the
 * scheduler, fd layer and page tables and is covered by the in-system
 * devtest program instead.
 */

#include <stdint.h>
#include <stdio.h>

#include <kernel/device.h>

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

#define AREA_BASE 0xA0000000u
#define AREA_SIZE 0x10000000u

static void test_mmio_area(void)
{
    printf("MMIO area\n");

    CHECK(device_mmio_area_ok(AREA_BASE, 4096, AREA_BASE, AREA_SIZE) == 1,
          "first page is accepted");
    CHECK(device_mmio_area_ok(AREA_BASE + AREA_SIZE - 4096, 4096, AREA_BASE,
                              AREA_SIZE) == 1, "last page is accepted");
    CHECK(device_mmio_area_ok(AREA_BASE + 0x1000, 0x2000, AREA_BASE,
                              AREA_SIZE) == 1, "multi-page range is accepted");

    CHECK(device_mmio_area_ok(AREA_BASE - 4096, 4096, AREA_BASE, AREA_SIZE) == 0,
          "page below the area is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE + AREA_SIZE, 4096, AREA_BASE,
                              AREA_SIZE) == 0, "page past the area is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE + AREA_SIZE - 4096, 8192, AREA_BASE,
                              AREA_SIZE) == 0, "range straddling the end is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE + 1, 4096, AREA_BASE, AREA_SIZE) == 0,
          "unaligned address is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE, 0, AREA_BASE, AREA_SIZE) == 0,
          "empty range is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE, 0x10000000, AREA_BASE, AREA_SIZE) == 1,
          "whole area fits exactly");
    CHECK(device_mmio_area_ok(AREA_BASE, (size_t)-1, AREA_BASE, AREA_SIZE) == 0,
          "wrapped length is rejected");
    CHECK(device_mmio_area_ok((uintptr_t)-4096, 4096, AREA_BASE,
                              AREA_SIZE) == 0, "wrapped address is rejected");
    CHECK(device_mmio_area_ok(AREA_BASE, 4096, AREA_BASE, 0) == 0,
          "empty area is rejected");
}

static void test_port_range(void)
{
    printf("I/O port range\n");

    /* ATA primary command block: 0x1F0..0x1F7. */
    CHECK(device_port_range_ok(0x1F0, 1, 0x1F0, 8) == 1,
          "byte at the base is accepted");
    CHECK(device_port_range_ok(0x1F7, 1, 0x1F0, 8) == 1,
          "status byte is accepted");
    CHECK(device_port_range_ok(0x1F6, 2, 0x1F0, 8) == 1,
          "16-bit access ending at the last port is accepted");
    CHECK(device_port_range_ok(0x1F4, 4, 0x1F0, 8) == 1,
          "32-bit access ending at the last port is accepted");

    CHECK(device_port_range_ok(0x1EF, 1, 0x1F0, 8) == 0,
          "port below the range is rejected");
    CHECK(device_port_range_ok(0x1F8, 1, 0x1F0, 8) == 0,
          "port past the range is rejected");
    CHECK(device_port_range_ok(0x1F7, 2, 0x1F0, 8) == 0,
          "access straddling the end is rejected");
    CHECK(device_port_range_ok(0x1F0, 3, 0x1F0, 8) == 0,
          "width 3 is rejected");
    CHECK(device_port_range_ok(0x1F0, 0, 0x1F0, 8) == 0,
          "width 0 is rejected");
    CHECK(device_port_range_ok(0x1F0, 1, 0x1F0, 0) == 0,
          "empty range is rejected");
    /* port+width would wrap in 16 bits: the subtraction form must not. */
    CHECK(device_port_range_ok(0xFFFE, 4, 0xFFF0, 0x10) == 0,
          "access past 0xFFFF is rejected");
    CHECK(device_port_range_ok(0xFFFF, 1, 0xFFF0, 0x10) == 1,
          "last byte of a high range is accepted");
}

int main(void)
{
    test_mmio_area();
    test_port_range();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
