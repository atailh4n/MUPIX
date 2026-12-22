// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/acpi_madt.h>
#include <string.h>

/**
 * MADT parser (see kernel/acpi_madt.h).
 *
 * Layout: the generic SDT header is 36 bytes, then
 *   uint32 local_apic_address;   (offset 36)
 *   uint32 flags;               (offset 40)
 *   entries...                  (offset 44)
 *
 * Every entry is [type:1][length:1][payload...]; length counts the two
 * header bytes.  The walk never reads past @len.
 */

#define MADT_HEADER_LEN 44

static uint32_t madt_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t madt_u64(const uint8_t *p)
{
    return (uint64_t)madt_u32(p) | ((uint64_t)madt_u32(p + 4) << 32);
}

int madt_parse(const uint8_t *table, size_t len, struct madt_info *out)
{
    if (table == NULL || out == NULL)
        return -1;

    memset(out, 0, sizeof(*out));

    if (len < MADT_HEADER_LEN)
        return -1;

    out->local_apic_address = madt_u32(table + 36);
    out->flags = madt_u32(table + 40);
    out->pcat_compat = (out->flags & MADT_FLAG_PCAT_COMPAT) != 0;

    size_t off = MADT_HEADER_LEN;
    uint32_t uids[MADT_MAX_CPUS];

    while (off < len)
    {
        if (off + 2 > len)
            return -1; /* truncated entry header */

        const uint8_t type = table[off];
        const uint8_t elen = table[off + 1];

        if (elen < 2)
            return -1; /* an entry must at least hold its own header */

        if (off + elen > len)
            return -1; /* entry crosses the table end */

        const uint8_t *e = table + off;

        switch (type)
        {
        case MADT_TYPE_LAPIC:
            if (elen >= 8)
            {
                const uint32_t cpu_flags = madt_u32(e + 4);
                if (cpu_flags & 0x1u) /* enabled */
                {
                    const uint32_t apic_id = e[3];
                    bool dup = false;
                    for (uint32_t k = 0; k < out->cpu_stored; k++)
                    {
                        if (out->cpu_apic_ids[k] == apic_id)
                        {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup)
                    {
                        out->cpu_count++;
                        if (out->cpu_stored < MADT_MAX_CPUS)
                        {
                            uids[out->cpu_stored] = e[2];
                            out->cpu_apic_ids[out->cpu_stored++] = apic_id;
                        }
                    }
                }
            }
            break;

        case MADT_TYPE_X2APIC:
            if (elen >= 16)
            {
                /* ACPI Table 5-57: [4..7] x2APIC ID, [8..11] flags, [12..15] UID. */
                const uint32_t cpu_flags = madt_u32(e + 8);
                if (cpu_flags & 0x1u) /* enabled */
                {
                    const uint32_t apic_id = madt_u32(e + 4);
                    bool dup = false;
                    for (uint32_t k = 0; k < out->cpu_stored; k++)
                    {
                        if (out->cpu_apic_ids[k] == apic_id)
                        {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup)
                    {
                        out->cpu_count++;
                        if (out->cpu_stored < MADT_MAX_CPUS)
                        {
                            uids[out->cpu_stored] = madt_u32(e + 12);
                            out->cpu_apic_ids[out->cpu_stored++] = apic_id;
                        }
                    }
                }
            }
            break;

        case MADT_TYPE_IOAPIC:
            if (elen >= 12)
            {
                out->ioapic_count++;
                if (out->ioapic_stored < MADT_MAX_IOAPICS)
                {
                    struct madt_ioapic *io = &out->ioapics[out->ioapic_stored++];
                    io->id = e[2];
                    io->address = madt_u32(e + 4);
                    io->gsi_base = madt_u32(e + 8);
                }
            }
            break;

        case MADT_TYPE_ISO:
            if (elen >= 10)
            {
                const uint8_t bus = e[2];
                const uint8_t source = e[3];

                /* Only the ISA bus feeds the IRQ0..15 routing below. */
                if (bus == 0 && source < MADT_MAX_ISA_IRQS)
                {
                    struct madt_iso *iso = &out->isos[source];
                    iso->present = true;
                    iso->bus = bus;
                    iso->source = source;
                    iso->gsi = madt_u32(e + 4);
                    iso->flags = (uint16_t)(e[8] | (e[9] << 8));
                }
            }
            break;

        case MADT_TYPE_LAPIC_OVR:
            if (elen >= 12)
            {
                /* ACPI Table 5.25: bytes 2..3 reserved, bytes 4..11 64-bit address. */
                const uint64_t addr = madt_u64(e + 4);

                if (addr != 0)
                    out->local_apic_address = addr;
            }
            break;

        default:
            break; /* unknown type: skip */
        }

        off += elen;
    }

    /* Local NMI entries (Type 4 LAPIC NMI and Type 10 x2APIC NMI) name
     * ACPI UIDs, not APIC IDs, and may precede the processor records. */
    for (off = MADT_HEADER_LEN; off < len; off += table[off + 1])
    {
        const uint8_t *e = table + off;
        uint32_t target_uid = 0;
        bool wildcard = false;
        uint16_t flags = 0;
        uint8_t lint_pin = 0;

        if (e[0] == MADT_TYPE_LAPIC_NMI)
        {
            if (e[1] < 6 || e[5] > 1)
                continue;
            target_uid = e[2];
            wildcard = (e[2] == 0xFFu);
            flags = (uint16_t)(e[3] | (e[4] << 8));
            lint_pin = e[5];
        }
        else if (e[0] == MADT_TYPE_X2APIC_NMI)
        {
            /* ACPI Table 5-58: [2..3] flags, [4..7] UID, [8] LINT#. */
            if (e[1] < 12 || e[8] > 1)
                continue;
            flags = (uint16_t)(e[2] | (e[3] << 8));
            target_uid = madt_u32(e + 4);
            wildcard = (target_uid == 0xFFFFFFFFu);
            lint_pin = e[8];
        }
        else
        {
            continue;
        }

        const unsigned polarity = flags & MADT_ISO_POLARITY_MASK;
        const unsigned trigger = flags & MADT_ISO_TRIGGER_MASK;
        if ((flags & ~0xFu) || polarity == 2 || trigger == 8)
            continue;
        for (uint32_t i = 0; i < out->cpu_stored; i++)
        {
            if (!wildcard && target_uid != uids[i])
                continue;
            struct madt_lint *lint = &out->cpu_lint[i][lint_pin];
            if (wildcard && lint->nmi)
                continue; /* A processor-specific entry takes precedence. */
            lint->nmi = true;
            lint->active_low = polarity == MADT_ISO_POLARITY_ACTIVE_LOW;
            lint->level = trigger == MADT_ISO_TRIGGER_LEVEL;
        }
    }
    return 0;
}
