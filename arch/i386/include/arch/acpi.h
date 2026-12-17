/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_ACPI_H
#define ARCH_ACPI_H

#include <stdbool.h>
#include <stdint.h>

/**
 * ACPI 6.x foundation (i386)
 *
 * Discovers the RSDP, enumerates the RSDT/XSDT, parses the FADT and the
 * \_S5 package from the DSDT, and provides shutdown/reboot.  All values
 * needed after acpi_init() are copied into a small global descriptor, so
 * no ACPI table has to stay mapped.
 */

/* FADT RESET_REG address space ids (ACPI GAS). */
#define ACPI_GAS_MEMORY 0
#define ACPI_GAS_IO     1

struct acpi_info
{
    bool present;       /* RSDP found and root table enumerated */
    uint8_t revision;   /* RSDP revision */
    char oem_id[7];     /* 6 chars + NUL, from the RSDP */
    uint32_t table_count;

    bool s5_supported;
    uint8_t s5_slp_typa;
    uint8_t s5_slp_typb;

    uint16_t pm1a_cnt;
    uint16_t pm1b_cnt;
    uint8_t pm1_cnt_len;
    uint16_t smi_cmd;
    uint8_t acpi_enable;

    /* ACPI power-management timer: a fixed 3.579545 MHz free counter. */
    bool pm_timer_supported;
    uint16_t pm_timer_port;
    bool pm_timer_32bit;

    bool reset_supported;
    uint8_t reset_space;      /* ACPI_GAS_* */
    uint8_t reset_bit_width;
    uint8_t reset_bit_offset;
    uint8_t reset_access_width;
    uint64_t reset_address;
    uint8_t reset_value;
};

/**
 * acpi_init - Discover ACPI, enumerate tables, parse FADT and \_S5.
 *
 * Must run after paging_init() (it maps table pages through the kernel
 * page directory).  Returns 0 when ACPI was found, -1 otherwise.  Always
 * safe to call: on failure the info descriptor simply reports absent.
 */
int acpi_init(void);

/** acpi_get_info - Descriptor filled by acpi_init(); never NULL. */
const struct acpi_info *acpi_get_info(void);

/**
 * acpi_pm_timer_read - Current ACPI PM timer value, or 0 when absent.
 *
 * The counter runs at exactly 3.579545 MHz (ACPI spec), so it is a
 * reliable, interrupt-independent time source for short delays.  It is
 * masked to 24 bits unless the FADT advertises a 32-bit counter.
 */
uint32_t acpi_pm_timer_read(void);

/**
 * acpi_find_table - Locate an enumerated table by 4-byte signature.
 * @signature: exactly 4 bytes, e.g. "FACP"
 *
 * Returns a mapped pointer to a checksum-validated table header, or NULL.
 * Tables inside the direct map stay mapped; tables reached through the
 * temporary high window are only valid until the next call.
 */
void *acpi_find_table(const char signature[4]);

/**
 * acpi_shutdown - Power off via the \_S5 sleep state.
 *
 * Returns only when shutdown is not supported (or the platform ignores
 * the request); on success it never returns.
 */
void acpi_shutdown(void);

/**
 * acpi_reboot - Reset the machine.
 *
 * Prefers the FADT reset register, then the keyboard controller, then a
 * triple fault.  Never returns.
 */
void acpi_reboot(void);

#endif // ARCH_ACPI_H
