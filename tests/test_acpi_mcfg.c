// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_acpi_mcfg.c - Host tests for the real kernel ACPI MCFG parser
 * (kernel/acpi/acpi_mcfg.c, MUPIX 0.8-A).
 */

#include <kernel/acpi_mcfg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int passed;
static int failed;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                       \
            passed++;                                                          \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                       \
            failed++;                                                          \
        }                                                                      \
    } while (0)

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static void fix_checksum(uint8_t *tbl, uint32_t len)
{
    tbl[9] = 0;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++)
        sum = (uint8_t)(sum + tbl[i]);
    tbl[9] = (uint8_t)(0u - sum);
}

static void init_mcfg_header(uint8_t *tbl, uint32_t len)
{
    memset(tbl, 0, len);
    memcpy(tbl, "MCFG", 4);
    wr32(tbl + 4, len);
    tbl[8] = 1; /* revision */
}

static void add_entry(uint8_t *tbl, uint32_t idx, uint64_t base,
                      uint16_t seg, uint8_t start_bus, uint8_t end_bus)
{
    uint8_t *e = tbl + 44u + idx * 16u;
    wr64(e + 0, base);
    wr16(e + 8, seg);
    e[10] = start_bus;
    e[11] = end_bus;
    wr32(e + 12, 0);
}

static void test_valid_single_and_multi(void)
{
    uint8_t buf[44 + 3 * 16];
    struct mcfg_info info;
    uint64_t pa = 0;

    printf("Valid MCFG tables\n");

    /* Standard QEMU q35 / UEFI single segment: 0xB0000000, bus 0..255. */
    init_mcfg_header(buf, 44 + 16);
    add_entry(buf, 0, 0xB0000000ULL, 0, 0, 255);
    fix_checksum(buf, 44 + 16);

    CHECK(mcfg_parse(buf, 44 + 16, &info) == 0, "single entry parses");
    CHECK(info.entry_count == 1 && info.entry_stored == 1, "1 entry recorded");
    CHECK(info.entries[0].base_address == 0xB0000000ULL &&
          info.entries[0].segment_group == 0 &&
          info.entries[0].start_bus == 0 &&
          info.entries[0].end_bus == 255, "entry fields decoded");
    CHECK(mcfg_ecam_phys(&info, 0, 0, 0, 0, &pa) == 0 && pa == 0xB0000000ULL,
          "00:00.0 maps to ECAM base");
    CHECK(mcfg_ecam_phys(&info, 0, 1, 2, 3, &pa) == 0 &&
          pa == (0xB0000000ULL | (1ULL << 20) | (2ULL << 15) | (3ULL << 12)),
          "01:02.3 ECAM page computed");
    CHECK(mcfg_ecam_phys(&info, 0, 255, 31, 7, &pa) == 0 &&
          pa == (0xB0000000ULL + (256ULL << 20) - 0x1000ULL),
          "last function on bus 255 fits");
    CHECK(mcfg_ecam_phys(&info, 1, 0, 0, 0, &pa) == -1,
          "absent segment rejected");
    CHECK(mcfg_ecam_phys(&info, 0, 0, 32, 0, &pa) == -1,
          "slot 32 rejected");
    CHECK(mcfg_ecam_phys(&info, 0, 0, 0, 8, &pa) == -1,
          "func 8 rejected");

    /* Multi-segment with 64-bit ECAM base above 4 GiB and non-zero start_bus. */
    init_mcfg_header(buf, 44 + 2 * 16);
    add_entry(buf, 0, 0xE0000000ULL, 0, 0, 63);
    add_entry(buf, 1, 0x4000000000ULL, 1, 16, 31);
    fix_checksum(buf, 44 + 2 * 16);

    CHECK(mcfg_parse(buf, 44 + 2 * 16, &info) == 0 && info.entry_stored == 2,
          "multi-segment 64-bit MCFG parses");
    CHECK(mcfg_find_bus(&info, 0, 64) == NULL, "bus past end_bus rejected");
    CHECK(mcfg_find_bus(&info, 1, 15) == NULL, "bus before start_bus rejected");
    /* PCI Firmware Spec 4.1.2: base_address is bus-0 relative! */
    CHECK(mcfg_ecam_phys(&info, 1, 16, 0, 0, &pa) == 0 &&
          pa == (0x4000000000ULL + (16ULL << 20)),
          "non-zero start_bus uses absolute bus number from base_address");
}

static void test_malformed_and_filtering(void)
{
    uint8_t buf[44 + 4 * 16];
    struct mcfg_info info;

    printf("Malformed tables & entry filtering\n");

    CHECK(mcfg_parse(NULL, 60, &info) == -1, "NULL table rejected");
    CHECK(mcfg_parse(buf, 60, NULL) == -1, "NULL output rejected");

    init_mcfg_header(buf, 44 + 16);
    add_entry(buf, 0, 0xB0000000ULL, 0, 0, 255);
    fix_checksum(buf, 44 + 16);
    CHECK(mcfg_parse(buf, 43, &info) == -1, "buffer shorter than 44 rejected");
    CHECK(mcfg_parse(buf, 44 + 15, &info) == -1, "truncated buffer rejected");

    buf[0] = 'X';
    CHECK(mcfg_parse(buf, 44 + 16, &info) == -1, "wrong signature rejected");

    init_mcfg_header(buf, 44 + 16);
    add_entry(buf, 0, 0xB0000000ULL, 0, 0, 255);
    fix_checksum(buf, 44 + 16);
    buf[10] ^= 0x01u;
    CHECK(mcfg_parse(buf, 44 + 16, &info) == -1, "bad checksum rejected");

    init_mcfg_header(buf, 44 + 12); /* trailing partial entry */
    fix_checksum(buf, 44 + 12);
    CHECK(mcfg_parse(buf, 44 + 12, &info) == -1,
          "non-16-byte-multiple body rejected");

    /* Invalid entries (zero base, misaligned base, inverted bus, wrap) skipped. */
    init_mcfg_header(buf, 44 + 4 * 16);
    add_entry(buf, 0, 0, 0, 0, 10);                        /* base == 0 */
    add_entry(buf, 1, 0xB0001000ULL, 0, 0, 10);            /* not 1 MiB aligned */
    add_entry(buf, 2, 0xB0000000ULL, 0, 20, 10);           /* start > end */
    add_entry(buf, 3, 0xFFFFFFFFFF000000ULL, 0, 0, 255);   /* wraps uint64 */
    fix_checksum(buf, 44 + 4 * 16);
    CHECK(mcfg_parse(buf, 44 + 4 * 16, &info) == 0 && info.entry_count == 0,
          "invalid entries filtered without crashing");
}

int main(void)
{
    test_valid_single_and_multi();
    test_malformed_and_filtering();
    printf("\n%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
