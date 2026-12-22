// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/acpi_mcfg.h>

#define MCFG_HEADER_LEN 44u
#define MCFG_ENTRY_LEN  16u
#define MCFG_BUS_SIZE   (1ULL << 20) /* 1 MiB per bus */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void zero_info(struct mcfg_info *out)
{
    uint8_t *p = (uint8_t *)out;
    for (size_t i = 0; i < sizeof(*out); i++)
        p[i] = 0;
}

int mcfg_parse(const uint8_t *table, size_t len, struct mcfg_info *out)
{
    if (!out)
        return -1;
    zero_info(out);

    if (!table || len < MCFG_HEADER_LEN)
        return -1;

    if (table[0] != 'M' || table[1] != 'C' || table[2] != 'F' || table[3] != 'G')
        return -1;

    const uint32_t sdt_len = rd32(table + 4);
    if (sdt_len < MCFG_HEADER_LEN || (size_t)sdt_len > len)
        return -1;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < sdt_len; i++)
        sum = (uint8_t)(sum + table[i]);
    if (sum != 0)
        return -1;

    const uint32_t body_len = sdt_len - MCFG_HEADER_LEN;
    if ((body_len % MCFG_ENTRY_LEN) != 0)
        return -1;

    for (uint32_t off = MCFG_HEADER_LEN; off + MCFG_ENTRY_LEN <= sdt_len;
         off += MCFG_ENTRY_LEN)
    {
        const uint8_t *e = table + off;
        const uint64_t base = rd64(e + 0);
        const uint16_t seg = rd16(e + 8);
        const uint8_t start_bus = e[10];
        const uint8_t end_bus = e[11];

        if (base == 0 || (base & (MCFG_BUS_SIZE - 1ULL)) != 0)
            continue;
        if (start_bus > end_bus)
            continue;

        const uint64_t top_offset = ((uint64_t)end_bus + 1ULL) << 20;
        if (base > ~0ULL - top_offset)
            continue;

        out->entry_count++;
        if (out->entry_stored < MCFG_MAX_ENTRIES)
        {
            struct mcfg_entry *dst = &out->entries[out->entry_stored++];
            dst->base_address = base;
            dst->segment_group = seg;
            dst->start_bus = start_bus;
            dst->end_bus = end_bus;
        }
    }

    return 0;
}

const struct mcfg_entry *mcfg_find_bus(const struct mcfg_info *info,
                                       uint16_t segment, uint8_t bus)
{
    if (!info)
        return NULL;

    uint32_t n = info->entry_stored;
    if (n > MCFG_MAX_ENTRIES)
        n = MCFG_MAX_ENTRIES;

    for (uint32_t i = 0; i < n; i++)
    {
        const struct mcfg_entry *e = &info->entries[i];
        if (e->segment_group == segment &&
            bus >= e->start_bus && bus <= e->end_bus)
            return e;
    }
    return NULL;
}

int mcfg_ecam_phys(const struct mcfg_info *info, uint16_t segment, uint8_t bus,
                   uint8_t slot, uint8_t func, uint64_t *phys_out)
{
    if (!info || !phys_out || slot > 31u || func > 7u)
        return -1;

    const struct mcfg_entry *e = mcfg_find_bus(info, segment, bus);
    if (!e)
        return -1;

    const uint64_t offset = ((uint64_t)bus << 20) |
                            ((uint64_t)slot << 15) |
                            ((uint64_t)func << 12);
    if (e->base_address > ~0ULL - offset)
        return -1;

    *phys_out = e->base_address + offset;
    return 0;
}
