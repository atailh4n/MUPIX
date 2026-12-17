// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/acpi_aml.h>
#include <stddef.h>

/**
 * \_S5 package parser (see kernel/acpi_aml.h).
 *
 * AML integer encodings handled here:
 *   0x00 ZeroOp, 0x01 OneOp, 0x0A BytePrefix, 0x0B WordPrefix,
 *   0x0C DWordPrefix.  Anything else aborts the candidate.
 */

/* Decode one integer element at aml[*pos], never crossing end. */
static int parse_integer(const uint8_t *aml, uint32_t end, uint32_t *pos,
                         uint32_t *value)
{
    uint32_t p = *pos;

    if (p >= end)
        return 0;

    switch (aml[p])
    {
    case 0x00: /* ZeroOp */
        *value = 0;
        *pos = p + 1;
        return 1;

    case 0x01: /* OneOp */
        *value = 1;
        *pos = p + 1;
        return 1;

    case 0x0A: /* BytePrefix */
        if (end - p < 2)
            return 0;
        *value = aml[p + 1];
        *pos = p + 2;
        return 1;

    case 0x0B: /* WordPrefix */
        if (end - p < 3)
            return 0;
        *value = (uint32_t)aml[p + 1] | ((uint32_t)aml[p + 2] << 8);
        *pos = p + 3;
        return 1;

    case 0x0C: /* DWordPrefix */
        if (end - p < 5)
            return 0;
        *value = (uint32_t)aml[p + 1] | ((uint32_t)aml[p + 2] << 8) |
                 ((uint32_t)aml[p + 3] << 16) | ((uint32_t)aml[p + 4] << 24);
        *pos = p + 5;
        return 1;

    default:
        return 0;
    }
}

/*
 * Try to parse a PackageOp at aml[pos] (pos points at 0x12).  On success
 * fills slp_typa/slp_typb and returns 1.
 */
static int parse_package(const uint8_t *aml, uint32_t len, uint32_t pos,
                         uint8_t *slp_typa, uint8_t *slp_typb)
{
    if (pos >= len || aml[pos] != 0x12)
        return 0;

    const uint32_t pkg_start = pos + 1;
    if (pkg_start >= len)
        return 0;

    /* PkgLength: the top two bits give how many more bytes follow. */
    uint8_t lead = aml[pkg_start];
    uint32_t extra = (uint32_t)(lead >> 6) & 3u;
    uint32_t pkg_len = (uint32_t)(lead & 0x0Fu);
    uint32_t p = pkg_start + 1;

    if (extra == 0)
    {
        pkg_len = (uint32_t)(lead & 0x3Fu);
    }
    else
    {
        for (uint32_t i = 0; i < extra; i++)
        {
            if (p >= len)
                return 0;
            pkg_len |= (uint32_t)aml[p] << (4 + 8 * i);
            p++;
        }
    }

    /* PkgLength counts its own bytes: end = first length byte + length. */
    if (pkg_len < (p - pkg_start) || pkg_len > len - pkg_start)
        return 0;

    const uint32_t pkg_end = pkg_start + pkg_len;

    if (p >= pkg_end)
        return 0;

    const uint32_t elements = aml[p++];
    if (elements < 2)
        return 0;

    uint32_t a = 0;
    uint32_t b = 0;

    if (!parse_integer(aml, pkg_end, &p, &a))
        return 0;
    if (!parse_integer(aml, pkg_end, &p, &b))
        return 0;

    /* SLP_TYP is a 3-bit field (0..7) in PM1_CNT. */
    if (a > 7 || b > 7)
        return 0;

    *slp_typa = (uint8_t)a;
    *slp_typb = (uint8_t)b;
    return 1;
}

int acpi_aml_parse_s5(const uint8_t *aml, uint32_t len,
                     uint8_t *slp_typa, uint8_t *slp_typb)
{
    if (aml == NULL || slp_typa == NULL || slp_typb == NULL || len < 6)
        return 0;

    /* Match NameOp "_S5_" or NameOp RootChar(0x5C) "_S5_". */
    for (uint32_t i = 0; i < len - 5; i++)
    {
        if (aml[i] != 0x08)
            continue;

        uint32_t name_off = i + 1;
        if (aml[name_off] == 0x5C)
            name_off++;

        if (len - name_off < 5)
            continue;
        if (aml[name_off] != '_' || aml[name_off + 1] != 'S' ||
            aml[name_off + 2] != '5' || aml[name_off + 3] != '_')
            continue;

        if (parse_package(aml, len, name_off + 4, slp_typa, slp_typb))
            return 1;
        /* False positive (or malformed package): keep scanning. */
    }

    return 0;
}
