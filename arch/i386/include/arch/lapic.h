#ifndef ARCH_LAPIC_H
#define ARCH_LAPIC_H

#include <stdbool.h>
#include <stdint.h>

/**
 * Local APIC (i386)
 *
 * The LAPIC page is mapped through the device MMIO window (arch/mmio.h)
 * and accessed with volatile 32-bit loads/stores.  This module only brings
 * up the BSP: AP bring-up is later work.
 *
 * The spurious-interrupt vector is 0xFF; its IDT handler must NOT send an
 * EOI (Intel SDM Vol. 3, "Spurious Interrupt").
 */

#define LAPIC_SPURIOUS_VECTOR 0xFFu

/**
 * lapic_init - Enable and mask the BSP local APIC
 * @madt_base: local APIC address from the MADT (0 to use the MSR)
 *
 * Reads IA32_APIC_BASE; the MADT address wins when non-zero, otherwise the
 * MSR base is used.  Sets the global enable bit if clear, verifies the BSP
 * bit, maps the page, software-enables the LAPIC (SVR), sets TPR 0, masks
 * every LVT entry and clears the error status.
 *
 * Returns 0 on success, -1 when this is not the BSP or the page cannot be
 * mapped.
 */
int lapic_init(uint32_t madt_base);

/** lapic_disable - Clear the LAPIC software-enable bit (fall back to PIC). */
void lapic_disable(void);

/** lapic_enabled - true once lapic_init() succeeded and not disabled. */
bool lapic_enabled(void);

/** lapic_id - the BSP's local APIC id. */
uint32_t lapic_id(void);

/** lapic_phys_base - physical LAPIC base actually used. */
uint32_t lapic_phys_base(void);

/** lapic_eoi - acknowledge the in-service interrupt. */
void lapic_eoi(void);

#endif // ARCH_LAPIC_H
