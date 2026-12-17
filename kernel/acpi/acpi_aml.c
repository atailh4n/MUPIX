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
        if (p + 1 >= end)
            return 0;
        *value = aml[p + 1];
        *pos = p + 2;
        return 1;

    case 0x0B: /* WordPrefix */
        if (p + 2 >= end)
            return 0;
        *value = (uint32_t)aml[p + 1] | ((uint32_t)aml[p + 2] << 8);
        *pos = p + 3;
        return 1;

    case 0x0C: /* DWordPrefix */
        if (p + 4 >= end)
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

    /* SLP_TYP is 3 bits in PM1_CNT; vendors stay well below 16. */
    if (a > 15 || b > 15)
        return 0;

    *slp_typa = (uint8_t)a;
    *slp_typb = (uint8_t)b;
    return 1;
}

int acpi_aml_parse_s5(const uint8_t *aml, uint32_t len,
                     uint8_t *slp_typa, uint8_t *slp_typb)
{
    if (aml == NULL || len < 6)
        return 0;

    /* NameOp "_S5_" needs five bytes; leave room for a following 0x12. */
    for (uint32_t i = 0; i + 5 < len; i++)
    {
        if (aml[i] != 0x08 || aml[i + 1] != '_' || aml[i + 2] != 'S' ||
            aml[i + 3] != '5' || aml[i + 4] != '_')
            continue;

        if (parse_package(aml, len, i + 5, slp_typa, slp_typb))
            return 1;
        /* False positive (or malformed package): keep scanning. */
    }

    return 0;
}
