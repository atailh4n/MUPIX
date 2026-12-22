// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/acpi.h>
#include <arch/io.h>
#include <arch/memlayout.h>
#include <arch/mmio.h>
#include <arch/paging.h>
#include <kernel/acpi_aml.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <stddef.h>
#include <string.h>

/*
 * 64-bit ACPI foundation (UEFI + Legacy BIOS).
 *
 * On UEFI PCs there is no BIOS RSDP at 0xE0000..0xFFFFF: GRUB passes the
 * ACPI RSDP directly inside Multiboot2 Tag 15 (v2) or Tag 14 (v1).  We read
 * that first and fall back to EBDA/BIOS scanning only when absent.
 *
 * Tables fully covered by the active page tables are accessed through the
 * direct map; tables above are mapped via mmio_map().  Full 64-bit XSDT and
 * X_DSDT physical addresses are supported.
 */

#define ACPI_MAX_TABLE_LEN 0x200000u /* 2 MiB sanity cap for large DSDTs */
#define ACPI_MAX_TABLES    64

struct acpi_rsdp
{
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} __attribute__((packed));

struct acpi_sdt_header
{
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oemid[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

struct acpi_table_entry
{
    char signature[4];
    uint64_t phys;
    uint32_t length;
    void *mapped;
};

static struct acpi_info acpi_info;
static struct acpi_table_entry acpi_tables[ACPI_MAX_TABLES];
static uint32_t acpi_table_count;
static volatile uint32_t *pm_timer_mmio;
static volatile uint16_t *pm1a_cnt_mmio;
static volatile uint16_t *pm1b_cnt_mmio;

static const uint8_t *acpi_phys_map(uint64_t phys, uint32_t len, bool *is_mmio)
{
    if (is_mmio)
        *is_mmio = false;
    if (phys == 0 || len == 0 || len > ACPI_MAX_TABLE_LEN)
        return NULL;
    if (len > ~0ULL - phys)
        return NULL;
    if (phys + len <= paging_direct_map_end())
        return (const uint8_t *)phys_to_virt(phys);
    const uint8_t *p = (const uint8_t *)mmio_map((phys_addr_t)phys, len, "acpi");
    if (p && is_mmio)
        *is_mmio = true;
    return p;
}

static void acpi_phys_unmap(const uint8_t *ptr, uint32_t len, bool is_mmio)
{
    if (is_mmio && ptr)
        mmio_unmap((void *)(uintptr_t)ptr, len);
}

static bool acpi_validate_table(uint64_t phys, const char sig[4],
                                struct acpi_sdt_header *out)
{
    bool hdr_mmio = false;
    const uint8_t *hp = acpi_phys_map(phys, sizeof(struct acpi_sdt_header),
                                      &hdr_mmio);
    if (!hp)
        return false;

    struct acpi_sdt_header hdr;
    memcpy(&hdr, hp, sizeof(hdr));
    acpi_phys_unmap(hp, sizeof(struct acpi_sdt_header), hdr_mmio);

    if (hdr.length < sizeof(hdr) || hdr.length > ACPI_MAX_TABLE_LEN)
        return false;
    if (sig && memcmp(hdr.signature, sig, 4) != 0)
        return false;

    bool tbl_mmio = false;
    const uint8_t *tp = acpi_phys_map(phys, hdr.length, &tbl_mmio);
    if (!tp)
        return false;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < hdr.length; i++)
        sum = (uint8_t)(sum + tp[i]);
    acpi_phys_unmap(tp, hdr.length, tbl_mmio);
    if (sum != 0)
        return false;

    if (out)
        *out = hdr;
    return true;
}

static bool rsdp_v1_valid(const uint8_t *p)
{
    if (memcmp(p, "RSD PTR ", 8) != 0)
        return false;
    uint8_t sum = 0;
    for (int i = 0; i < 20; i++)
        sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

static const uint8_t *acpi_scan_legacy_rsdp(uint64_t start, uint64_t len)
{
    for (uint64_t addr = start; addr + 20 <= start + len; addr += 16)
    {
        const uint8_t *p = (const uint8_t *)phys_to_virt(addr);
        if (rsdp_v1_valid(p))
            return p;
    }
    return NULL;
}

static const uint8_t *acpi_find_legacy_rsdp(void)
{
    const uint16_t ebda_seg = *(const volatile uint16_t *)phys_to_virt(0x40E);
    const uint64_t ebda = (uint64_t)ebda_seg << 4;

    if (ebda >= 0x400 && ebda < 0xA0000)
    {
        const uint8_t *found = acpi_scan_legacy_rsdp(ebda, 1024);
        if (found)
            return found;
    }
    return acpi_scan_legacy_rsdp(0xE0000, 0x20000);
}

static uint8_t fadt_u8(const uint8_t *f, uint32_t len, uint32_t off)
{
    return (off < len) ? f[off] : 0;
}

static uint32_t fadt_u32(const uint8_t *f, uint32_t len, uint32_t off)
{
    if (off + 4 > len)
        return 0;
    return (uint32_t)f[off] | ((uint32_t)f[off + 1] << 8) |
           ((uint32_t)f[off + 2] << 16) | ((uint32_t)f[off + 3] << 24);
}

static uint64_t fadt_u64(const uint8_t *f, uint32_t len, uint32_t off)
{
    if (off + 8 > len)
        return 0;
    return (uint64_t)fadt_u32(f, len, off) |
           ((uint64_t)fadt_u32(f, len, off + 4) << 32);
}

static void acpi_parse_fadt(uint64_t phys, uint64_t *dsdt_out)
{
    struct acpi_sdt_header hdr;
    if (!acpi_validate_table(phys, "FACP", &hdr))
        return;

    bool f_mmio = false;
    const uint8_t *f = acpi_phys_map(phys, hdr.length, &f_mmio);
    if (!f)
        return;

    const uint32_t len = hdr.length;
    const uint32_t pm1a = fadt_u32(f, len, 64);
    const uint32_t pm1b = fadt_u32(f, len, 68);
    if (pm1a != 0 && pm1a <= 0xFFFF)
        acpi_info.pm1a_cnt = (uint16_t)pm1a;
    if (pm1b != 0 && pm1b <= 0xFFFF)
        acpi_info.pm1b_cnt = (uint16_t)pm1b;
    acpi_info.pm1_cnt_len = fadt_u8(f, len, 89);

    /* ACPI 2.0+ X_PM1a_CNT_BLK (offset 232) / X_PM1b_CNT_BLK (offset 244). */
    if (acpi_info.pm1a_cnt == 0 && !pm1a_cnt_mmio && len >= 244)
    {
        const uint8_t space = fadt_u8(f, len, 232);
        const uint64_t addr = fadt_u64(f, len, 236);
        if (space == ACPI_GAS_IO && addr != 0 && addr <= 0xFFFF)
            acpi_info.pm1a_cnt = (uint16_t)addr;
        else if (space == ACPI_GAS_MEMORY && addr != 0)
            pm1a_cnt_mmio = (volatile uint16_t *)mmio_map((phys_addr_t)addr, 4,
                                                          "acpi-pm1a");
    }
    if (acpi_info.pm1b_cnt == 0 && !pm1b_cnt_mmio && len >= 256)
    {
        const uint8_t space = fadt_u8(f, len, 244);
        const uint64_t addr = fadt_u64(f, len, 248);
        if (space == ACPI_GAS_IO && addr != 0 && addr <= 0xFFFF)
            acpi_info.pm1b_cnt = (uint16_t)addr;
        else if (space == ACPI_GAS_MEMORY && addr != 0)
            pm1b_cnt_mmio = (volatile uint16_t *)mmio_map((phys_addr_t)addr, 4,
                                                          "acpi-pm1b");
    }

    const uint32_t smi = fadt_u32(f, len, 48);
    if (smi <= 0xFFFF)
        acpi_info.smi_cmd = (uint16_t)smi;
    acpi_info.acpi_enable = fadt_u8(f, len, 52);

    const bool pmt_32bit = (fadt_u32(f, len, 112) & (1u << 8)) != 0;
    const uint32_t pmt = fadt_u32(f, len, 76);
    if (pmt != 0 && pmt <= 0xFFFF)
    {
        acpi_info.pm_timer_space = ACPI_GAS_IO;
        acpi_info.pm_timer_port = (uint16_t)pmt;
        acpi_info.pm_timer_phys = pmt;
        acpi_info.pm_timer_supported = true;
        acpi_info.pm_timer_32bit = pmt_32bit;
    }
    else if (len >= 220)
    {
        /* ACPI 2.0+ X_PM_TMR_BLK (12-byte GAS at FADT offset 208). */
        const uint8_t space = fadt_u8(f, len, 208);
        const uint64_t addr = fadt_u64(f, len, 212);
        if (space == ACPI_GAS_IO && addr != 0 && addr <= 0xFFFF)
        {
            acpi_info.pm_timer_space = ACPI_GAS_IO;
            acpi_info.pm_timer_port = (uint16_t)addr;
            acpi_info.pm_timer_phys = addr;
            acpi_info.pm_timer_supported = true;
            acpi_info.pm_timer_32bit = pmt_32bit;
        }
        else if (space == ACPI_GAS_MEMORY && addr != 0)
        {
            pm_timer_mmio = (volatile uint32_t *)mmio_map((phys_addr_t)addr, 4,
                                                          "acpi-pmtmr");
            if (pm_timer_mmio)
            {
                acpi_info.pm_timer_space = ACPI_GAS_MEMORY;
                acpi_info.pm_timer_phys = addr;
                acpi_info.pm_timer_supported = true;
                acpi_info.pm_timer_32bit = pmt_32bit;
            }
        }
    }

    if (len >= 129)
    {
        acpi_info.reset_space = fadt_u8(f, len, 116);
        acpi_info.reset_bit_width = fadt_u8(f, len, 117);
        acpi_info.reset_bit_offset = fadt_u8(f, len, 118);
        acpi_info.reset_access_width = fadt_u8(f, len, 119);
        acpi_info.reset_address = fadt_u64(f, len, 120);
        acpi_info.reset_value = fadt_u8(f, len, 128);
        acpi_info.reset_supported =
            (acpi_info.reset_address != 0) &&
            (acpi_info.reset_space == ACPI_GAS_IO ||
             acpi_info.reset_space == ACPI_GAS_MEMORY);
    }

    /* Prefer 64-bit X_DSDT on amd64 when present, else 32-bit DSDT. */
    uint64_t dsdt = fadt_u64(f, len, 140);
    if (dsdt == 0)
        dsdt = fadt_u32(f, len, 40);
    *dsdt_out = dsdt;

    acpi_phys_unmap(f, hdr.length, f_mmio);
}

static void acpi_parse_s5(uint64_t dsdt_phys)
{
    struct acpi_sdt_header hdr;
    bool hp_mmio = false;
    const uint8_t *hp = acpi_phys_map(dsdt_phys, sizeof(hdr), &hp_mmio);
    if (!hp)
        return;

    memcpy(&hdr, hp, sizeof(hdr));
    acpi_phys_unmap(hp, sizeof(hdr), hp_mmio);

    if (hdr.length < sizeof(hdr) || hdr.length > ACPI_MAX_TABLE_LEN)
        return;
    if (memcmp(hdr.signature, "DSDT", 4) != 0)
        return;

    bool tp_mmio = false;
    const uint8_t *tp = acpi_phys_map(dsdt_phys, hdr.length, &tp_mmio);
    if (!tp)
        return;

    uint8_t a = 0, b = 0;
    if (acpi_aml_parse_s5(tp, hdr.length, &a, &b))
    {
        acpi_info.s5_supported = true;
        acpi_info.s5_slp_typa = a;
        acpi_info.s5_slp_typb = b;
    }
    acpi_phys_unmap(tp, hdr.length, tp_mmio);
}

int acpi_init(const mb2_parsed_t *mb2)
{
    memset(&acpi_info, 0, sizeof(acpi_info));
    acpi_table_count = 0;

    const uint8_t *rp = NULL;
    uint32_t rp_len = 0;

    if (mb2 && mb2->has_acpi_rsdp && mb2->acpi_rsdp_len >= 20 &&
        rsdp_v1_valid(mb2->acpi_rsdp))
    {
        rp = mb2->acpi_rsdp;
        rp_len = mb2->acpi_rsdp_len;
    }
    else
    {
        rp = acpi_find_legacy_rsdp();
        rp_len = rp ? sizeof(struct acpi_rsdp) : 0;
    }

    if (!rp)
    {
        console_puts("[--] acpi: no RSDP found\n");
        return -1;
    }

    struct acpi_rsdp rsdp;
    memset(&rsdp, 0, sizeof(rsdp));
    memcpy(&rsdp, rp, rp_len < sizeof(rsdp) ? rp_len : sizeof(rsdp));

    acpi_info.present = true;
    acpi_info.revision = rsdp.revision;
    memcpy(acpi_info.oem_id, rsdp.oem_id, 6);
    acpi_info.oem_id[6] = '\0';

    uint64_t root = rsdp.rsdt_address;
    uint32_t entry_size = 4;
    const char *root_name = "RSDT";

    if (rsdp.revision >= 2 && rsdp.length >= 36 && rsdp.length <= rp_len)
    {
        uint8_t sum = 0;
        for (uint32_t i = 0; i < rsdp.length; i++)
            sum = (uint8_t)(sum + rp[i]);
        if (sum == 0 && rsdp.xsdt_address != 0)
        {
            root = rsdp.xsdt_address;
            entry_size = 8;
            root_name = "XSDT";
        }
    }

    if (root != 0)
    {
        struct acpi_sdt_header hdr;
        if (acpi_validate_table(root, root_name, &hdr))
        {
            bool root_mmio = false;
            const uint8_t *tp = acpi_phys_map(root, hdr.length, &root_mmio);
            if (tp)
            {
                uint32_t count = (hdr.length - sizeof(hdr)) / entry_size;
                if (count > ACPI_MAX_TABLES)
                    count = ACPI_MAX_TABLES;

                for (uint32_t i = 0; i < count; i++)
                {
                    const uint8_t *entry = tp + sizeof(hdr) + i * entry_size;
                    uint64_t phys = 0;
                    if (entry_size == 8)
                        memcpy(&phys, entry, sizeof(uint64_t));
                    else
                    {
                        uint32_t v = 0;
                        memcpy(&v, entry, sizeof(uint32_t));
                        phys = v;
                    }

                    if (phys == 0)
                        continue;

                    struct acpi_sdt_header th;
                    if (!acpi_validate_table(phys, NULL, &th))
                        continue;

                    struct acpi_table_entry *slot = &acpi_tables[acpi_table_count];
                    memcpy(slot->signature, th.signature, 4);
                    slot->phys = phys;
                    slot->length = th.length;
                    slot->mapped = NULL;
                    acpi_table_count++;
                }
                acpi_phys_unmap(tp, hdr.length, root_mmio);
            }
        }
    }

    acpi_info.table_count = acpi_table_count;

    uint64_t dsdt_phys = 0;
    for (uint32_t i = 0; i < acpi_table_count; i++)
    {
        if (memcmp(acpi_tables[i].signature, "FACP", 4) == 0)
        {
            acpi_parse_fadt(acpi_tables[i].phys, &dsdt_phys);
            break;
        }
    }
    acpi_parse_s5(dsdt_phys);

    console_puts("[OK] acpi: rev ");
    console_putdec(acpi_info.revision);
    console_puts(", ");
    console_puts(root_name);
    console_puts(", ");
    console_putdec(acpi_info.table_count);
    console_puts(" tables, S5 ");
    console_puts(acpi_info.s5_supported ? "supported" : "not supported");
    console_puts(", OEM ");
    console_puts(acpi_info.oem_id);
    console_putc('\n');
    return 0;
}

const struct acpi_info *acpi_get_info(void)
{
    return &acpi_info;
}

uint32_t acpi_pm_timer_read(void)
{
    if (!acpi_info.pm_timer_supported)
        return 0;
    uint32_t v = 0;
    if (acpi_info.pm_timer_space == ACPI_GAS_MEMORY && pm_timer_mmio)
        v = *pm_timer_mmio;
    else
        v = inl(acpi_info.pm_timer_port);
    return acpi_info.pm_timer_32bit ? v : (v & 0xFFFFFFu);
}

void *acpi_find_table(const char signature[4])
{
    for (uint32_t i = 0; i < acpi_table_count; i++)
    {
        if (memcmp(acpi_tables[i].signature, signature, 4) != 0)
            continue;
        if (acpi_tables[i].mapped)
            return acpi_tables[i].mapped;
        struct acpi_sdt_header hdr;
        if (!acpi_validate_table(acpi_tables[i].phys, signature, &hdr))
            return NULL;
        bool is_mmio = false;
        const uint8_t *p = acpi_phys_map(acpi_tables[i].phys, hdr.length,
                                         &is_mmio);
        acpi_tables[i].mapped = (void *)(uintptr_t)p;
        return acpi_tables[i].mapped;
    }
    return NULL;
}

static void acpi_enable_if_needed(void)
{
    if (acpi_info.pm1a_cnt == 0 && !pm1a_cnt_mmio)
        return;
    const uint16_t cur = pm1a_cnt_mmio ? *pm1a_cnt_mmio : inw(acpi_info.pm1a_cnt);
    if (cur & 0x0001u)
        return;
    if (acpi_info.smi_cmd == 0 || acpi_info.acpi_enable == 0)
        return;
    outb(acpi_info.smi_cmd, acpi_info.acpi_enable);
    for (uint32_t i = 0; i < 1000000; i++)
    {
        const uint16_t st = pm1a_cnt_mmio ? *pm1a_cnt_mmio : inw(acpi_info.pm1a_cnt);
        if (st & 0x0001u)
            break;
    }
}

void acpi_shutdown(void)
{
    const struct acpi_info *info = &acpi_info;
    if (!info->present || !info->s5_supported ||
        (info->pm1a_cnt == 0 && !pm1a_cnt_mmio))
    {
        console_puts("[--] acpi: shutdown not supported\n");
        return;
    }

    acpi_enable_if_needed();

    const uint16_t slp_en = 1u << 13;
    const uint16_t val_a = (uint16_t)(((uint16_t)info->s5_slp_typa << 10) | slp_en);
    if (pm1a_cnt_mmio)
        *pm1a_cnt_mmio = val_a;
    else
        outw(info->pm1a_cnt, val_a);

    if (pm1b_cnt_mmio)
        *pm1b_cnt_mmio = (uint16_t)(((uint16_t)info->s5_slp_typb << 10) | slp_en);
    else if (info->pm1b_cnt != 0)
        outw(info->pm1b_cnt,
             (uint16_t)(((uint16_t)info->s5_slp_typb << 10) | slp_en));

    for (volatile uint32_t i = 0; i < 1000000; i++)
        ;

    for (;;)
        __asm__ volatile("cli; hlt");
}

void acpi_reboot(void)
{
    const struct acpi_info *info = &acpi_info;
    if (info->reset_supported)
    {
        if (info->reset_space == ACPI_GAS_IO && info->reset_address <= 0xFFFF)
        {
            outb((uint16_t)info->reset_address, info->reset_value);
        }
        else if (info->reset_space == ACPI_GAS_MEMORY)
        {
            volatile uint8_t *p = (volatile uint8_t *)mmio_map(
                (phys_addr_t)info->reset_address, 8, "acpi-reset");
            if (p)
                *p = info->reset_value;
        }
    }

    outb(0x64, 0xFE);
    for (volatile uint32_t i = 0; i < 1000000; i++)
        ;

    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) null_idt = {0, 0};
    __asm__ volatile("lidt %0; int $3" : : "m"(null_idt));
    for (;;)
        __asm__ volatile("cli; hlt");
}
