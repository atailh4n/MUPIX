/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ACPI_AML_H
#define KERNEL_ACPI_AML_H

#include <stdint.h>

/**
 * Minimal AML reader for the \_S5 sleep-state package.
 *
 * This is a pure function: it has no architecture or kernel dependencies so
 * it can be exercised by the host-side test suite (tests/test_acpi_aml.c).
 *
 * The DSDT is scanned for a NameOp (0x08) followed by the NameString
 * "_S5_" and a PackageOp (0x12).  The package length (one byte or the
 * 0xC0-prefixed multi-byte form), the element count and the first two
 * integer elements are decoded.  Supported integer encodings are
 * ZeroOp (0x00), OneOp (0x01), BytePrefix (0x0A), WordPrefix (0x0B) and
 * DWordPrefix (0x0C).
 *
 * The parser never reads past @len.  A candidate is rejected (and the
 * scan continues) when the package is malformed, has fewer than two
 * elements, or either SLP_TYP value is greater than 15.
 *
 * @aml:  start of the AML blob (the DSDT)
 * @len:  number of valid bytes at @aml
 * @slp_typa: out, SLP_TYP for PM1a_CNT (valid only on success)
 * @slp_typb: out, SLP_TYP for PM1b_CNT (valid only on success)
 *
 * Returns 1 when a valid \_S5 package was found, 0 otherwise.
 */
int acpi_aml_parse_s5(const uint8_t *aml, uint32_t len,
                     uint8_t *slp_typa, uint8_t *slp_typb);

#endif // KERNEL_ACPI_AML_H
