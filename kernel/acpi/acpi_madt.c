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
                    out->cpu_count++;
                    if (out->cpu_stored < MADT_MAX_CPUS)
                        out->cpu_apic_ids[out->cpu_stored++] = e[3];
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

                /* 32-bit kernel: only a low-32-bit address is usable. */
                if ((addr >> 32) == 0 && (uint32_t)addr != 0)
                    out->local_apic_address = (uint32_t)addr;
            }
            break;

        default:
            break; /* unknown type: skip */
        }

        off += elen;
    }

    return (off == len) ? 0 : -1;
}
