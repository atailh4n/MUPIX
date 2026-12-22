// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_ACPI_H
#define ARCH_ACPI_H

#include <stdbool.h>
#include <stdint.h>
#include <arch/multiboot2.h>

#define ACPI_GAS_MEMORY 0
#define ACPI_GAS_IO     1

struct acpi_info
{
    bool present;
    uint8_t revision;
    char oem_id[7];
    uint32_t table_count;

    uint16_t pm1a_cnt;
    uint16_t pm1b_cnt;
    uint8_t pm1_cnt_len;
    uint16_t smi_cmd;
    uint8_t acpi_enable;

    bool pm_timer_supported;
    uint8_t pm_timer_space;
    uint16_t pm_timer_port;
    uint64_t pm_timer_phys;
    bool pm_timer_32bit;

    bool s5_supported;
    uint8_t s5_slp_typa;
    uint8_t s5_slp_typb;

    bool reset_supported;
    uint8_t reset_space;
    uint8_t reset_bit_width;
    uint8_t reset_bit_offset;
    uint8_t reset_access_width;
    uint64_t reset_address;
    uint8_t reset_value;
};

int acpi_init(const mb2_parsed_t *mb2);
const struct acpi_info *acpi_get_info(void);
uint32_t acpi_pm_timer_read(void);
void *acpi_find_table(const char signature[4]);
void acpi_shutdown(void);
void acpi_reboot(void);

#endif /* ARCH_ACPI_H */
