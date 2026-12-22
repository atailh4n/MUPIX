// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the MADT parser (kernel/acpi/acpi_madt.c).
 *
 * The parser is pure, so synthetic tables cover the entry types and the
 * failure paths the APIC bring-up depends on.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/acpi_madt.h>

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

struct builder
{
    uint8_t buf[1024];
    size_t len;
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Start a table: 36-byte SDT header (unused by the parser) + MADT fields. */
static void begin(struct builder *b, uint32_t lapic, uint32_t flags)
{
    memset(b, 0, sizeof(*b));
    b->len = 44;
    put32(b->buf + 36, lapic);
    put32(b->buf + 40, flags);
}

static void entry(struct builder *b, const uint8_t *e, size_t n)
{
    memcpy(b->buf + b->len, e, n);
    b->len += n;
}

static void lapic_entry(struct builder *b, uint8_t apic_id, uint32_t flags)
{
    const uint8_t e[8] = {0, 8, 0, apic_id, 0, 0, 0, 0};
    uint8_t copy[8];
    memcpy(copy, e, sizeof(copy));
    put32(copy + 4, flags);
    entry(b, copy, sizeof(copy));
}

static void ioapic_entry(struct builder *b, uint8_t id, uint32_t addr,
                         uint32_t gsi_base)
{
    uint8_t e[12] = {1, 12, id, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    put32(e + 4, addr);
    put32(e + 8, gsi_base);
    entry(b, e, sizeof(e));
}

static void iso_entry(struct builder *b, uint8_t bus, uint8_t source,
                      uint32_t gsi, uint16_t flags)
{
    uint8_t e[10] = {2, 10, bus, source, 0, 0, 0, 0, 0, 0};
    put32(e + 4, gsi);
    e[8] = (uint8_t)flags;
    e[9] = (uint8_t)(flags >> 8);
    entry(b, e, sizeof(e));
}

int main(void)
{
    struct madt_info info;
    struct builder b;

    printf("QEMU-like MADT\n");
    begin(&b, 0xFEE00000, MADT_FLAG_PCAT_COMPAT);
    lapic_entry(&b, 0, 1); /* enabled */
    ioapic_entry(&b, 0, 0xFEC00000, 0);
    iso_entry(&b, 0, 0, 2, 0); /* IRQ0 -> GSI2 */
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.local_apic_address == 0xFEE00000, "local APIC address");
    CHECK(info.pcat_compat, "PCAT compat flag");
    CHECK(info.cpu_count == 1 && info.cpu_apic_ids[0] == 0, "one enabled CPU");
    CHECK(info.ioapic_count == 1 && info.ioapics[0].address == 0xFEC00000,
          "one I/O APIC");
    CHECK(info.isos[0].present && info.isos[0].gsi == 2, "IRQ0 override -> GSI2");
    CHECK(!info.cpu_lint[0][0].nmi && !info.cpu_lint[0][1].nmi,
          "no implicit NMI input");

    printf("local NMI routing by processor UID\n");
    begin(&b, 0xFEE00000, 0);
    {
        const uint8_t records[] = {
            4, 6, 7, 15, 0, 1,             /* UID 7, LINT1 low/level */
            4, 6, 0xff, 0, 0, 1,           /* default LINT1 high/edge */
            0, 8, 7, 3, 1, 0, 0, 0,        /* UID 7, APIC 3 */
            0, 8, 3, 7, 1, 0, 0, 0,        /* UID 3, APIC 7 */
            4, 6, 3, 0, 0, 0,              /* only UID 3 has LINT0 */
        };
        entry(&b, records, sizeof(records));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed out-of-order inputs");
    CHECK(!info.cpu_lint[0][0].nmi && info.cpu_lint[1][0].nmi,
          "UID and APIC ID are distinct");
    CHECK(info.cpu_lint[0][1].nmi && info.cpu_lint[0][1].active_low &&
          info.cpu_lint[0][1].level, "specific flags override wildcard");
    CHECK(info.cpu_lint[1][1].nmi && !info.cpu_lint[1][1].active_low &&
          !info.cpu_lint[1][1].level, "wildcard applies to other CPU");

    begin(&b, 0xFEE00000, 0);
    lapic_entry(&b, 1, 1);
    {
        const uint8_t bad[] = {
            4, 5, 0xff, 0, 0,          /* missing pin */
            4, 6, 0xff, 0, 0, 2,       /* invalid pin */
            4, 6, 0xff, 2, 0, 0,       /* reserved polarity */
            4, 6, 0xff, 8, 0, 1,       /* reserved trigger */
            4, 6, 0xff, 0, 1, 1,       /* reserved flag bits */
        };
        entry(&b, bad, sizeof(bad));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == 0 &&
          !info.cpu_lint[0][0].nmi && !info.cpu_lint[0][1].nmi,
          "invalid NMI entries leave inputs masked");

    printf("disabled CPU is not counted\n");
    begin(&b, 0xFEE00000, 0);
    lapic_entry(&b, 0, 1);
    lapic_entry(&b, 1, 0); /* disabled */
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.cpu_count == 1 && info.cpu_stored == 1, "only the enabled CPU");
    CHECK(!info.pcat_compat, "no PCAT flag");

    printf("no CPUs\n");
    begin(&b, 0xFEE00000, 0);
    ioapic_entry(&b, 0, 0xFEC00000, 0);
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.cpu_count == 0 && info.cpu_stored == 0, "zero CPUs");

    printf("multiple I/O APICs\n");
    begin(&b, 0xFEE00000, 0);
    ioapic_entry(&b, 0, 0xFEC00000, 0);
    ioapic_entry(&b, 1, 0xFEC80000, 24);
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.ioapic_count == 2, "two I/O APICs");
    CHECK(info.ioapics[1].id == 1 && info.ioapics[1].address == 0xFEC80000 &&
              info.ioapics[1].gsi_base == 24,
          "second I/O APIC fields");

    printf("LAPIC address override (type 5, 32-bit and 64-bit)\n");
    begin(&b, 0xFEE00000, 0);
    {
        uint8_t e[12] = {5, 12, 0xAA, 0x55, 0, 0, 0, 0, 0, 0, 0, 0};
        put32(e + 4, 0xFEC00000);
        put32(e + 8, 0);
        entry(&b, e, sizeof(e));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.local_apic_address == 0xFEC00000ULL, "address replaced");

    begin(&b, 0xFEE00000, 0);
    {
        uint8_t e[12] = {5, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        put32(e + 4, 0xFEE00000);
        put32(e + 8, 0x00000001);
        entry(&b, e, sizeof(e));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "64-bit override parsed");
    CHECK(info.local_apic_address == 0x00000001FEE00000ULL,
          "64-bit LAPIC address preserved");

    printf("x2APIC (type 9) and x2APIC NMI (type 10)\n");
    begin(&b, 0xFEE00000, 0);
    {
        /* Type 10 NMI before Type 9 CPUs: wildcard LINT1 active-low level,
         * and specific UID 0x200 LINT0 active-high edge. */
        uint8_t nmi_all[12] = {10, 12, 0x0F, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 1, 0, 0, 0};
        uint8_t nmi_one[12] = {10, 12, 0x05, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
        put32(nmi_one + 4, 0x00000200u);
        entry(&b, nmi_all, sizeof(nmi_all));
        entry(&b, nmi_one, sizeof(nmi_one));

        /* Type 0 APIC ID 0, then duplicate Type 9 APIC ID 0 (must deduplicate),
         * then enabled Type 9 APIC ID 0x104 (UID 0x200), then disabled Type 9. */
        lapic_entry(&b, 0, 1);

        uint8_t x2_dup[16] = {9, 16};
        put32(x2_dup + 4, 0u);
        put32(x2_dup + 8, 1u);
        put32(x2_dup + 12, 0u);
        entry(&b, x2_dup, sizeof(x2_dup));

        uint8_t x2_hi[16] = {9, 16};
        put32(x2_hi + 4, 0x104u);
        put32(x2_hi + 8, 1u);
        put32(x2_hi + 12, 0x00000200u);
        entry(&b, x2_hi, sizeof(x2_hi));

        uint8_t x2_off[16] = {9, 16};
        put32(x2_off + 4, 0x108u);
        put32(x2_off + 8, 0u);
        put32(x2_off + 12, 0x00000201u);
        entry(&b, x2_off, sizeof(x2_off));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "x2APIC table parsed");
    CHECK(info.cpu_count == 2 && info.cpu_stored == 2, "2 unique enabled CPUs");
    CHECK(info.cpu_apic_ids[0] == 0 && info.cpu_apic_ids[1] == 0x104u,
          "high 32-bit x2APIC ID preserved");
    CHECK(info.cpu_lint[0][1].nmi && info.cpu_lint[0][1].active_low &&
              info.cpu_lint[0][1].level,
          "wildcard x2APIC NMI applied to CPU 0 LINT1");
    CHECK(info.cpu_lint[1][0].nmi && !info.cpu_lint[1][0].active_low &&
              !info.cpu_lint[1][0].level,
          "UID-specific x2APIC NMI applied to CPU 1 LINT0");
    CHECK(info.cpu_lint[1][1].nmi && info.cpu_lint[1][1].active_low &&
              info.cpu_lint[1][1].level,
          "wildcard x2APIC NMI applied to CPU 1 LINT1");

    printf("ISO flags and high IRQ\n");
    begin(&b, 0xFEE00000, 0);
    iso_entry(&b, 0, 9, 9, 0x000F); /* active low, level */
    iso_entry(&b, 0, 16, 16, 0);    /* out of range: ignored */
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.isos[9].present && info.isos[9].flags == 0x000F, "ISO flags kept");
    {
        /* Source 16 is out of range and must be ignored.  The isos array is
         * indexed 0..MADT_MAX_ISA_IRQS-1, so count the present entries
         * instead of reading isos[16] (out of bounds). */
        int present = 0;
        for (int i = 0; i < MADT_MAX_ISA_IRQS; i++)
            if (info.isos[i].present)
                present++;
        CHECK(present == 1, "out-of-range source ignored");
    }

    printf("unknown entry type is skipped\n");
    begin(&b, 0xFEE00000, 0);
    {
        const uint8_t e[4] = {0x7F, 4, 0xAA, 0x55};
        entry(&b, e, sizeof(e));
    }
    lapic_entry(&b, 3, 1);
    CHECK(madt_parse(b.buf, b.len, &info) == 0, "parsed");
    CHECK(info.cpu_count == 1 && info.cpu_apic_ids[0] == 3, "CPU after unknown");

    printf("truncated table\n");
    begin(&b, 0xFEE00000, 0);
    CHECK(madt_parse(b.buf, 43, &info) == -1, "below the 44-byte minimum");

    printf("truncated entry\n");
    begin(&b, 0xFEE00000, 0);
    {
        const uint8_t e[8] = {0, 12, 0, 0, 1, 0, 0, 0}; /* claims 12, has 8 */
        entry(&b, e, sizeof(e));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == -1, "entry crosses the end");

    printf("bad entry length\n");
    begin(&b, 0xFEE00000, 0);
    {
        const uint8_t e[2] = {0, 0}; /* length 0 */
        entry(&b, e, sizeof(e));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == -1, "length 0 rejected");

    begin(&b, 0xFEE00000, 0);
    {
        const uint8_t e[2] = {0, 1}; /* length 1 */
        entry(&b, e, sizeof(e));
    }
    CHECK(madt_parse(b.buf, b.len, &info) == -1, "length 1 rejected");

    printf("null arguments\n");
    CHECK(madt_parse(NULL, 44, &info) == -1, "NULL table");
    begin(&b, 0xFEE00000, 0);
    CHECK(madt_parse(b.buf, b.len, NULL) == -1, "NULL output");

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
