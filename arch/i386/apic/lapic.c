#include <arch/lapic.h>
#include <arch/mmio.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * Local APIC (see arch/lapic.h).
 *
 * Register offsets are byte offsets from the LAPIC page; the page is
 * accessed as an array of volatile uint32_t.
 */

#define IA32_APIC_BASE_MSR 0x1Bu
#define APIC_BASE_ENABLE   (1u << 11)
#define APIC_BASE_BSP      (1u << 8)
#define APIC_BASE_MASK     0xFFFFF000u

/* Register offsets. */
#define LAPIC_ID       0x020u
#define LAPIC_TPR      0x080u
#define LAPIC_EOI      0x0B0u
#define LAPIC_SVR      0x0F0u
#define LAPIC_ESR      0x280u
#define LAPIC_ICR_LOW  0x300u
#define LAPIC_ICR_HIGH 0x310u
#define LAPIC_LVT_TIMER   0x320u
#define LAPIC_LVT_THERMAL 0x330u
#define LAPIC_LVT_PERF    0x340u
#define LAPIC_LVT_LINT0   0x350u
#define LAPIC_LVT_LINT1   0x360u
#define LAPIC_LVT_ERROR   0x370u

#define LAPIC_SVR_ENABLE  (1u << 8)
#define LAPIC_LVT_MASK    (1u << 16)

/* ICR low bits. */
#define LAPIC_ICR_DELIVERY_STATUS (1u << 12)
#define LAPIC_ICR_LEVEL_ASSERT    (1u << 14)
#define LAPIC_ICR_DM_INIT        (5u << 8)
#define LAPIC_ICR_DM_SIPI        (6u << 8)
#define LAPIC_ICR_DEST_SHIFT     24

/* Bounded spin for the delivery-status bit. */
#define LAPIC_ICR_SPIN 1000000u

static volatile uint32_t *lapic;
static uint32_t lapic_phys;
static bool lapic_ready;

static inline uint32_t lapic_read(uint32_t off)
{
    return lapic[off / 4];
}

static inline void lapic_write(uint32_t off, uint32_t value)
{
    lapic[off / 4] = value;
}

static uint32_t rdmsr(uint32_t msr)
{
    uint32_t lo;
    uint32_t hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return lo;
}

static void wrmsr(uint32_t msr, uint32_t lo, uint32_t hi)
{
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static void lapic_configure(void)
{
    /*
     * Configure before enabling: mask every LVT source and set TPR 0
     * first, then set the SVR enable bit last.  Enabling the LAPIC with
     * an unmasked LINT0 can deliver a stale ExtINT/spurious interrupt
     * as soon as interrupts are re-enabled.
     */
    lapic_write(LAPIC_TPR, 0);

    lapic_write(LAPIC_LVT_TIMER, lapic_read(LAPIC_LVT_TIMER) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_THERMAL, lapic_read(LAPIC_LVT_THERMAL) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_PERF, lapic_read(LAPIC_LVT_PERF) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT0, lapic_read(LAPIC_LVT_LINT0) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_LINT1, lapic_read(LAPIC_LVT_LINT1) | LAPIC_LVT_MASK);
    lapic_write(LAPIC_LVT_ERROR, lapic_read(LAPIC_LVT_ERROR) | LAPIC_LVT_MASK);

    /* Clear the error status: write then read back (ESR). */
    lapic_write(LAPIC_ESR, 0);
    (void)lapic_read(LAPIC_ESR);

    /* Software-enable with the spurious vector. */
    lapic_write(LAPIC_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
}

int lapic_init(uint32_t madt_base)
{
    uint32_t base = rdmsr(IA32_APIC_BASE_MSR);
    uint32_t msr_base = base & APIC_BASE_MASK;

    /*
     * Enable the APIC if the firmware left it off.  The BSP bit is
     * authoritative: an AP must not take this path (it uses
     * lapic_init_ap()).
     */
    if (!(base & APIC_BASE_ENABLE))
    {
        wrmsr(IA32_APIC_BASE_MSR, base | APIC_BASE_ENABLE, 0);
        base |= APIC_BASE_ENABLE;
    }

    if (!(base & APIC_BASE_BSP))
        return -1;

    lapic_phys = (madt_base != 0) ? (madt_base & APIC_BASE_MASK) : msr_base;
    if (lapic_phys == 0)
        return -1;

    lapic = (volatile uint32_t *)mmio_map(lapic_phys, 4096, "LAPIC");
    if (lapic == NULL)
        return -1;

    lapic_configure();

    lapic_ready = true;
    return 0;
}

int lapic_init_ap(void)
{
    if (lapic == NULL)
        return -1;

    /*
     * Same physical LAPIC page, but each CPU sees its own registers
     * through it.  Do not touch lapic_ready: that is the BSP's state.
     */
    lapic_configure();
    return 0;
}

static int lapic_icr_idle(void)
{
    for (uint32_t i = 0; i < LAPIC_ICR_SPIN; i++)
    {
        if (!(lapic_read(LAPIC_ICR_LOW) & LAPIC_ICR_DELIVERY_STATUS))
            return 0;
    }
    return -1;
}

static int lapic_send_ipi(uint32_t apic_id, uint32_t low)
{
    if (lapic == NULL)
        return -1;

    if (lapic_icr_idle() != 0)
        return -1;

    lapic_write(LAPIC_ICR_HIGH, (apic_id & 0xFFu) << LAPIC_ICR_DEST_SHIFT);
    lapic_write(LAPIC_ICR_LOW, low);

    return lapic_icr_idle();
}

int lapic_send_init(uint32_t apic_id)
{
    /* INIT: delivery mode 5, level assert, edge trigger. */
    return lapic_send_ipi(apic_id, LAPIC_ICR_DM_INIT | LAPIC_ICR_LEVEL_ASSERT);
}

int lapic_send_sipi(uint32_t apic_id, uint8_t vector)
{
    /* STARTUP: delivery mode 6, level assert, edge trigger, vector. */
    return lapic_send_ipi(apic_id,
                          LAPIC_ICR_DM_SIPI | LAPIC_ICR_LEVEL_ASSERT | vector);
}

void lapic_disable(void)
{
    if (lapic == NULL)
        return;

    lapic_write(LAPIC_SVR, lapic_read(LAPIC_SVR) & ~LAPIC_SVR_ENABLE);
    lapic_ready = false;
}

bool lapic_enabled(void)
{
    return lapic_ready;
}

uint32_t lapic_id(void)
{
    return lapic ? ((lapic_read(LAPIC_ID) >> 24) & 0xFFu) : 0;
}

uint32_t lapic_phys_base(void)
{
    return lapic_phys;
}

void lapic_eoi(void)
{
    if (lapic)
        lapic_write(LAPIC_EOI, 0);
}
