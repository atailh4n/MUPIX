#include <arch/acpi.h>
#include <arch/acpi_aml.h>
#include <arch/io.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/vm.h>
#include <stddef.h>
#include <string.h>

/**
 * ACPI 6.x foundation (i386)
 *
 * Table pages may live in reserved/ACPI-reclaim memory that the direct map
 * does not cover (paging_init maps usable RAM plus the first MiB only).
 * Every read therefore goes through acpi_map(), which either fills in the
 * direct-map PTE or, for tables above the direct-map limit, maps the
 * pages into a temporary kernel-only window below KERNEL_VIRT_BASE.
 */

#define ACPI_MAX_TABLE_LEN  0x100000u /* 1 MiB sanity bound */
#define ACPI_MAX_TABLE_PAGES (ACPI_MAX_TABLE_LEN / PMM_FRAME_SIZE)
#define ACPI_MAX_TABLES     32

/*
 * Temporary kernel-only window for tables above the direct map.
 * 0xBF000000 is in the user half but far above user programs (0x400000)
 * and below the user stack (0xBFFFC000), and it is only used from kernel
 * code.  One 4 MiB PDE covers the whole 1 MiB table bound.
 */
#define ACPI_TEMP_WINDOW    0xBF000000u

struct acpi_rsdp
{
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint32_t extended_checksum;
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

static struct acpi_info acpi_info;

struct acpi_table_entry
{
    char signature[4];
    uint32_t phys;
    uint32_t length;
};

static struct acpi_table_entry acpi_tables[ACPI_MAX_TABLES];
static uint32_t acpi_table_count;

/* ------------------------------------------------------------------ */
/* Small output helpers (console has hex only)                         */
/* ------------------------------------------------------------------ */

static void acpi_put_dec(uint32_t value)
{
    char buf[10];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }

    while (value > 0 && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (i > 0)
        console_putc(buf[--i]);
}

/* ------------------------------------------------------------------ */
/* Page mapping for table reads                                       */
/* ------------------------------------------------------------------ */

struct acpi_mapping
{
    const uint8_t *ptr; /* virtual address of the first requested byte */
    uint32_t base;      /* page-aligned physical base */
    uint32_t pages;
    bool window;
    uint32_t mapped[(ACPI_MAX_TABLE_PAGES + 31) / 32];
};

static bool page_present(uint32_t vaddr)
{
    uint32_t paddr = 0;
    uint32_t flags = 0;

    return vm_get_page_info(vaddr, &paddr, &flags) != 0;
}

/*
 * Map [phys, phys+len) and point m->ptr at phys.  Pages already present
 * are left alone; only pages this call created are recorded for unmap.
 */
static bool acpi_map(struct acpi_mapping *m, uint32_t phys, uint32_t len)
{
    if (len == 0 || len > ACPI_MAX_TABLE_LEN)
        return false;
    if (len > 0xFFFFFFFFu - phys)
        return false;

    const uint32_t start = phys & ~0xFFFu;
    const uint32_t end = (phys + len + 0xFFFu) & ~0xFFFu;
    if (end < start)
        return false;

    const uint32_t pages = (end - start) / PMM_FRAME_SIZE;
    if (pages == 0 || pages > ACPI_MAX_TABLE_PAGES)
        return false;

    m->base = start;
    m->pages = pages;
    m->window = (start + pages * PMM_FRAME_SIZE) > DIRECT_MAP_LIMIT;
    memset(m->mapped, 0, sizeof(m->mapped));

    for (uint32_t i = 0; i < pages; i++)
    {
        const uint32_t page_phys = start + i * PMM_FRAME_SIZE;
        const uint32_t vaddr = m->window ? (ACPI_TEMP_WINDOW + i * PMM_FRAME_SIZE)
                                        : (KERNEL_VIRT_BASE + page_phys);

        if (page_present(vaddr))
            continue;

        /* Kernel-only mapping: never PAGING_PAGE_USER. */
        map_page(vaddr, page_phys, PAGING_PAGE_PRESENT | PAGING_PAGE_RW);
        m->mapped[i / 32] |= 1u << (i % 32);
    }

    if (m->window)
        m->ptr = (const uint8_t *)(ACPI_TEMP_WINDOW + (phys - start));
    else
        m->ptr = (const uint8_t *)(KERNEL_VIRT_BASE + phys);
    return true;
}

static void acpi_unmap(struct acpi_mapping *m)
{
    for (uint32_t i = 0; i < m->pages; i++)
    {
        if (!(m->mapped[i / 32] & (1u << (i % 32))))
            continue;

        const uint32_t vaddr = m->window ? (ACPI_TEMP_WINDOW + i * PMM_FRAME_SIZE)
                                        : (KERNEL_VIRT_BASE + m->base +
                                           i * PMM_FRAME_SIZE);
        vm_unmap_page(vaddr);
    }

    /*
     * If the window's page table was created here and is now empty,
     * release it so repeated reads do not leak frames.
     */
    if (m->window)
    {
        const uint32_t pd_idx = ACPI_TEMP_WINDOW >> 22;
        uint32_t *dir = paging_current_dir();
        if (dir && (dir[pd_idx] & PAGING_PAGE_PRESENT))
        {
            uint32_t *pt = (uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFFu);
            bool empty = true;

            for (uint32_t j = 0; j < 1024; j++)
            {
                if (pt[j] & PAGING_PAGE_PRESENT)
                {
                    empty = false;
                    break;
                }
            }

            if (empty)
            {
                pmm_free(dir[pd_idx] & ~0xFFFu);
                dir[pd_idx] = 0;
            }
        }
    }

    m->pages = 0;
}

/* ------------------------------------------------------------------ */
/* SDT validation                                                     */
/* ------------------------------------------------------------------ */

static bool acpi_read_header(uint32_t phys, struct acpi_sdt_header *out)
{
    struct acpi_mapping m;

    if (!acpi_map(&m, phys, sizeof(*out)))
        return false;

    memcpy(out, m.ptr, sizeof(*out));
    acpi_unmap(&m);

    return out->length >= sizeof(*out) && out->length <= ACPI_MAX_TABLE_LEN;
}

/*
 * Fully validate a table: header bounds, optional signature, and the
 * checksum over exactly header->length bytes (never more).
 */
static bool acpi_validate_table(uint32_t phys, const char sig[4],
                                struct acpi_sdt_header *out)
{
    struct acpi_sdt_header hdr;

    if (!acpi_read_header(phys, &hdr))
        return false;
    if (sig != NULL && memcmp(hdr.signature, sig, 4) != 0)
        return false;

    struct acpi_mapping m;
    if (!acpi_map(&m, phys, hdr.length))
        return false;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < hdr.length; i++)
        sum = (uint8_t)(sum + m.ptr[i]);

    const bool ok = (sum == 0);
    acpi_unmap(&m);

    if (ok && out != NULL)
        *out = hdr;
    return ok;
}

/* ------------------------------------------------------------------ */
/* RSDP discovery                                                     */
/* ------------------------------------------------------------------ */

static uint32_t acpi_scan_rsdp(uint32_t start, uint32_t len)
{
    for (uint32_t addr = start; addr + 16 <= start + len; addr += 16)
    {
        const uint8_t *p = (const uint8_t *)phys_to_virt(addr);
        if (memcmp(p, "RSD PTR ", 8) != 0)
            continue;

        uint8_t sum = 0;
        for (int i = 0; i < 20; i++)
            sum = (uint8_t)(sum + p[i]);

        if (sum == 0)
            return addr;
    }

    return 0;
}

static uint32_t acpi_find_rsdp(void)
{
    /* EBDA first: its real-mode segment lives at physical 0x40E. */
    const uint16_t ebda_seg = *(const volatile uint16_t *)phys_to_virt(0x40E);
    const uint32_t ebda = (uint32_t)ebda_seg << 4;

    if (ebda >= 0x400 && ebda < 0xA0000)
    {
        const uint32_t found = acpi_scan_rsdp(ebda, 1024);
        if (found != 0)
            return found;
    }

    /* Then the top of the first MiB (BIOS ROM area). */
    return acpi_scan_rsdp(0xE0000, 0x20000);
}

/* ------------------------------------------------------------------ */
/* FADT helpers: never read a field the table does not cover           */
/* ------------------------------------------------------------------ */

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

static void acpi_parse_fadt(uint32_t phys, uint32_t *dsdt_out)
{
    struct acpi_sdt_header hdr;

    if (!acpi_validate_table(phys, "FACP", &hdr))
        return;

    struct acpi_mapping m;
    if (!acpi_map(&m, phys, hdr.length))
        return;

    const uint8_t *f = m.ptr;
    const uint32_t len = hdr.length;

    const uint32_t pm1a = fadt_u32(f, len, 64);
    const uint32_t pm1b = fadt_u32(f, len, 68);
    if (pm1a <= 0xFFFF)
        acpi_info.pm1a_cnt = (uint16_t)pm1a;
    if (pm1b <= 0xFFFF)
        acpi_info.pm1b_cnt = (uint16_t)pm1b;
    acpi_info.pm1_cnt_len = fadt_u8(f, len, 89);

    const uint32_t smi = fadt_u32(f, len, 48);
    if (smi <= 0xFFFF)
        acpi_info.smi_cmd = (uint16_t)smi;
    acpi_info.acpi_enable = fadt_u8(f, len, 52);

    /*
     * PM timer: legacy PM_TMR_BLK is a 32-bit I/O port at offset 76
     * (the GAS version is X_PM_TMR_BLK at 172, only in newer tables).
     * FLAGS bit 8 (TMR_VAL_EXT) says the counter is 32-bit wide.
     */
    const uint32_t pmt = fadt_u32(f, len, 76);
    if (pmt != 0 && pmt <= 0xFFFF)
    {
        acpi_info.pm_timer_port = (uint16_t)pmt;
        acpi_info.pm_timer_supported = true;
        acpi_info.pm_timer_32bit =
            (fadt_u32(f, len, 112) & (1u << 8)) != 0;
    }

    /* Reset register: a 12-byte GAS at 116, value at 128. */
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

    /* Prefer X_DSDT only when the 32-bit field is empty. */
    uint32_t dsdt = fadt_u32(f, len, 40);
    if (dsdt == 0)
    {
        const uint64_t x_dsdt = fadt_u64(f, len, 140);
        if (x_dsdt != 0 && x_dsdt <= 0xFFFFFFFFu)
            dsdt = (uint32_t)x_dsdt;
    }

    *dsdt_out = dsdt;

    acpi_unmap(&m);
}

/* ------------------------------------------------------------------ */
/* \_S5 parsing                                                       */
/* ------------------------------------------------------------------ */

static void acpi_parse_s5(uint32_t dsdt_phys)
{
    struct acpi_sdt_header hdr;

    if (dsdt_phys == 0 || !acpi_read_header(dsdt_phys, &hdr))
        return;
    if (memcmp(hdr.signature, "DSDT", 4) != 0)
        return;

    struct acpi_mapping m;
    if (!acpi_map(&m, dsdt_phys, hdr.length))
        return;

    uint8_t a = 0;
    uint8_t b = 0;
    if (acpi_aml_parse_s5(m.ptr, hdr.length, &a, &b))
    {
        acpi_info.s5_supported = true;
        acpi_info.s5_slp_typa = a;
        acpi_info.s5_slp_typb = b;
    }

    acpi_unmap(&m);
}

/* ------------------------------------------------------------------ */
/* Initialization                                                     */
/* ------------------------------------------------------------------ */

int acpi_init(void)
{
    memset(&acpi_info, 0, sizeof(acpi_info));

    const uint32_t rsdp_phys = acpi_find_rsdp();
    if (rsdp_phys == 0)
    {
        console_puts("[--] acpi: no RSDP found\n");
        return -1;
    }

    const struct acpi_rsdp *rsdp = (const struct acpi_rsdp *)phys_to_virt(rsdp_phys);
    acpi_info.present = true;
    acpi_info.revision = rsdp->revision;
    memcpy(acpi_info.oem_id, rsdp->oem_id, 6);
    acpi_info.oem_id[6] = '\0';

    /* Root table: XSDT when the RSDP is rev 2+ and its extended sum is OK. */
    uint64_t root = rsdp->rsdt_address;
    uint32_t entry_size = 4;
    const char *root_name = "RSDT";

    if (rsdp->revision >= 2 && rsdp->length >= sizeof(struct acpi_rsdp))
    {
        const uint8_t *rp = (const uint8_t *)rsdp;
        uint8_t sum = 0;
        for (uint32_t i = 0; i < rsdp->length; i++)
            sum = (uint8_t)(sum + rp[i]);

        if (sum == 0 && rsdp->xsdt_address != 0)
        {
            root = rsdp->xsdt_address;
            entry_size = 8;
            root_name = "XSDT";
        }
    }

    if (root != 0 && root <= 0xFFFFFFFFu)
    {
        struct acpi_sdt_header hdr;
        if (acpi_validate_table((uint32_t)root, root_name, &hdr))
        {
            struct acpi_mapping m;
            if (acpi_map(&m, (uint32_t)root, hdr.length))
            {
                uint32_t count = (hdr.length - sizeof(hdr)) / entry_size;
                if (count > ACPI_MAX_TABLES)
                    count = ACPI_MAX_TABLES;

                for (uint32_t i = 0; i < count; i++)
                {
                    const uint8_t *entry = m.ptr + sizeof(hdr) + i * entry_size;
                    uint64_t phys = 0;

                    if (entry_size == 8)
                    {
                        uint64_t v = 0;
                        memcpy(&v, entry, sizeof(v));
                        phys = v;
                    }
                    else
                    {
                        uint32_t v = 0;
                        memcpy(&v, entry, sizeof(v));
                        phys = v;
                    }

                    if (phys == 0 || phys > 0xFFFFFFFFu)
                        continue;

                    struct acpi_sdt_header th;
                    if (!acpi_validate_table((uint32_t)phys, NULL, &th))
                        continue;

                    struct acpi_table_entry *slot = &acpi_tables[acpi_table_count];
                    memcpy(slot->signature, th.signature, 4);
                    slot->phys = (uint32_t)phys;
                    slot->length = th.length;
                    acpi_table_count++;
                }

                acpi_unmap(&m);
            }
        }
    }

    acpi_info.table_count = acpi_table_count;

    /* FADT then DSDT (\_S5).  MADT/HPET are only enumerated for now. */
    uint32_t dsdt_phys = 0;
    for (uint32_t i = 0; i < acpi_table_count; i++)
    {
        if (memcmp(acpi_tables[i].signature, "FACP", 4) == 0)
        {
            acpi_parse_fadt(acpi_tables[i].phys, &dsdt_phys);
            break;
        }
    }
    acpi_parse_s5(dsdt_phys);

    /* One concise summary line. */
    console_puts("[OK] acpi: rev ");
    acpi_put_dec(acpi_info.revision);
    console_puts(", ");
    console_puts(root_name);
    console_puts(", ");
    acpi_put_dec(acpi_info.table_count);
    console_puts(" tables, S5 ");
    console_puts(acpi_info.s5_supported ? "supported" : "not supported");
    console_puts(", OEM ");
    console_puts(acpi_info.oem_id);
    console_puts("\n");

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

    const uint32_t v = inl(acpi_info.pm_timer_port);
    return acpi_info.pm_timer_32bit ? v : (v & 0xFFFFFFu);
}

void *acpi_find_table(const char signature[4])
{
    static struct acpi_mapping last;
    static bool last_active;

    if (last_active)
    {
        acpi_unmap(&last);
        last_active = false;
    }

    for (uint32_t i = 0; i < acpi_table_count; i++)
    {
        if (memcmp(acpi_tables[i].signature, signature, 4) != 0)
            continue;

        struct acpi_sdt_header hdr;
        if (!acpi_validate_table(acpi_tables[i].phys, signature, &hdr))
            return NULL;

        if (!acpi_map(&last, acpi_tables[i].phys, hdr.length))
            return NULL;

        /* Only the temporary window needs to be torn down later. */
        last_active = last.window;
        return (void *)last.ptr;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Shutdown / reboot                                                  */
/* ------------------------------------------------------------------ */

/* Wait for SCI_EN after asking the firmware to enable ACPI. */
static void acpi_enable_if_needed(void)
{
    if (acpi_info.pm1a_cnt == 0)
        return;

    if (inw(acpi_info.pm1a_cnt) & 0x0001)
        return;

    if (acpi_info.smi_cmd == 0 || acpi_info.acpi_enable == 0)
        return;

    outb(acpi_info.smi_cmd, acpi_info.acpi_enable);

    for (uint32_t i = 0; i < 1000000; i++)
    {
        if (inw(acpi_info.pm1a_cnt) & 0x0001)
            break;
    }
}

void acpi_shutdown(void)
{
    const struct acpi_info *info = &acpi_info;

    if (!info->present || !info->s5_supported || info->pm1a_cnt == 0)
    {
        console_puts("[--] acpi: shutdown not supported\n");
        return;
    }

    acpi_enable_if_needed();

    const uint16_t slp_en = 1u << 13;
    const uint16_t val_a = (uint16_t)(((uint16_t)info->s5_slp_typa << 10) | slp_en);

    outw(info->pm1a_cnt, val_a);
    if (info->pm1b_cnt != 0)
        outw(info->pm1b_cnt,
             (uint16_t)(((uint16_t)info->s5_slp_typb << 10) | slp_en));

    /* Give the platform a moment, then park. */
    for (volatile uint32_t i = 0; i < 1000000; i++)
        ;

    asm volatile("cli");
    while (1)
        asm volatile("hlt");
}

static void acpi_triple_fault(void)
{
    struct
    {
        uint16_t limit;
        uint32_t base;
    } __attribute__((packed)) null_idt = {0, 0};

    asm volatile("lidt %0" : : "m"(null_idt));
    asm volatile("int $3");

    while (1)
        asm volatile("hlt");
}

void acpi_reboot(void)
{
    const struct acpi_info *info = &acpi_info;

    if (info->reset_supported)
    {
        if (info->reset_space == ACPI_GAS_IO && info->reset_address <= 0xFFFF)
        {
            const uint16_t port = (uint16_t)info->reset_address;
            if (info->reset_bit_width <= 8)
                outb(port, info->reset_value);
            else if (info->reset_bit_width <= 16)
                outw(port, info->reset_value);
            else
                outb(port, info->reset_value);
        }
        else if (info->reset_space == ACPI_GAS_MEMORY &&
                 info->reset_address <= 0xFFFFFFFFu)
        {
            const uint32_t addr = (uint32_t)info->reset_address;
            struct acpi_mapping m;

            if (acpi_map(&m, addr & ~0xFFFu, PMM_FRAME_SIZE))
            {
                volatile uint8_t *p =
                    (volatile uint8_t *)(m.ptr + (addr & 0xFFFu));
                if (info->reset_bit_width <= 8)
                    *p = info->reset_value;
                else if (info->reset_bit_width <= 16)
                    *(volatile uint16_t *)p = info->reset_value;
                else
                    *(volatile uint32_t *)p = info->reset_value;
            }
        }
    }

    /* Fallback 1: the keyboard controller reset line. */
    outb(0x64, 0xFE);

    for (volatile uint32_t i = 0; i < 1000000; i++)
        ;

    /* Fallback 2: triple fault (null IDT + exception). */
    acpi_triple_fault();
}
