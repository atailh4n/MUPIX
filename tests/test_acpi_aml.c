// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the \_S5 AML parser (kernel/acpi/acpi_aml.c).
 *
 * The parser is pure (no arch headers), so synthetic AML blobs cover the
 * encodings and the failure paths that matter in the DSDT scan.
 */

#include <stdint.h>
#include <stdio.h>

#include <kernel/acpi_aml.h>

static int tests_passed = 0;
static int tests_failed = 0;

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

static void expect_ok(const char *name, const uint8_t *aml, uint32_t len,
                      uint8_t want_a, uint8_t want_b)
{
    uint8_t a = 0xFF;
    uint8_t b = 0xFF;
    const int ok = acpi_aml_parse_s5(aml, len, &a, &b);

    printf("%s\n", name);
    CHECK(ok == 1, "parsed");
    CHECK(a == want_a && b == want_b, "SLP_TYP values");
}

static void expect_fail(const char *name, const uint8_t *aml, uint32_t len)
{
    uint8_t a = 0xFF;
    uint8_t b = 0xFF;

    printf("%s\n", name);
    CHECK(acpi_aml_parse_s5(aml, len, &a, &b) == 0, "rejected");
}

int main(void)
{
    /* 08 _S5_ 12 06 04 0A 03 0A 03 */
    static const uint8_t byte_pkg[] = {
        0x08, '_',  'S',  '5',  '_', 0x12, 0x06,
        0x04, 0x0A, 0x03, 0x0A, 0x03,
    };
    expect_ok("BytePrefix package", byte_pkg, sizeof(byte_pkg), 3, 3);

    /* 08 _S5_ 12 08 02 0B 05 00 0B 03 00 */
    static const uint8_t word_pkg[] = {
        0x08, '_',  'S',  '5',  '_',  0x12, 0x08, 0x02,
        0x0B, 0x05, 0x00, 0x0B, 0x03, 0x00,
    };
    expect_ok("WordPrefix package", word_pkg, sizeof(word_pkg), 5, 3);

    /* 08 _S5_ 12 04 02 00 01 */
    static const uint8_t zero_one_pkg[] = {
        0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x02, 0x00, 0x01,
    };
    expect_ok("ZeroOp/OneOp package", zero_one_pkg, sizeof(zero_one_pkg), 0, 1);

    /* Multi-byte PkgLength: 12 47 00 ... (length 7, two bytes of length). */
    static const uint8_t long_len_pkg[] = {
        0x08, '_',  'S',  '5',  '_',  0x12, 0x47,
        0x00, 0x02, 0x0A, 0x02, 0x0A, 0x04,
    };
    expect_ok("multi-byte PkgLength", long_len_pkg, sizeof(long_len_pkg), 2, 4);

    static const uint8_t no_s5[] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
    };
    expect_fail("missing _S5", no_s5, sizeof(no_s5));

    /* Package with a single element. */
    static const uint8_t one_element[] = {
        0x08, '_', 'S', '5', '_', 0x12, 0x03, 0x01, 0x00,
    };
    expect_fail("package with 1 element", one_element, sizeof(one_element));

    /* SLP_TYP 20 is out of range. */
    static const uint8_t too_big[] = {
        0x08, '_',  'S',  '5',  '_',  0x12, 0x06,
        0x02, 0x0A, 0x14, 0x0A, 0x03,
    };
    expect_fail("value > 15", too_big, sizeof(too_big));

    /* A false positive (bad package) before the real \_S5. */
    static const uint8_t false_positive[] = {
        0x08, '_', 'S', '5', '_', 0x12, 0x03, 0x01, 0x00,
        0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0x0A, 0x03, 0x0A, 0x03,
    };
    expect_ok("false positive then real package", false_positive,
              sizeof(false_positive), 3, 3);

    /* PkgLength claims more bytes than the blob holds: must not read past. */
    static const uint8_t truncated[] = {
        0x08, '_', 'S', '5', '_', 0x12, 0x20, 0x04, 0x0A, 0x03,
    };
    expect_fail("truncated package", truncated, sizeof(truncated));

    /* Real-hardware DSDT form: Name(\_S5_, Package() { 5, 5, 0, 0 }). */
    static const uint8_t root_s5_pkg[] = {
        0x08, 0x5C, '_', 'S', '5', '_', 0x12, 0x06,
        0x04, 0x0A, 0x05, 0x0A, 0x05,
    };
    expect_ok("RootChar \\_S5_ package", root_s5_pkg, sizeof(root_s5_pkg), 5, 5);

    printf("NULL output pointers\n");
    CHECK(acpi_aml_parse_s5(byte_pkg, sizeof(byte_pkg), NULL, NULL) == 0,
          "rejected NULL outputs");

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
