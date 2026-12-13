#include <arch/smp.h>
#include <arch/percpu.h>
#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/lapic.h>
#include <arch/apic.h>
#include <arch/acpi.h>
#include <arch/acpi_madt.h>
#include <arch/paging.h>
#include <arch/memlayout.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * SMP bring-up (see arch/smp.h).
 *
 * The BSP copies arch/i386/boot/ap_trampoline.asm to the reserved page at
 * 0x8000, patches its parameter block and starts each AP with the
 * INIT/SIPI protocol.  The AP comes up in 16-bit real mode, enters
 * protected mode with a temporary flat GDT, enables paging with a
 * temporary low identity map, and retf-jumps to ap_entry() in the higher
 * half where it loads its per-CPU GDT/TSS, initializes its LAPIC and
 * parks in an idle loop.
 *
 * Once the AP's LAPIC timer is running it enters its idle task
 * (sched_ap_start) and takes work from the per-CPU run queue.
 */

/*
 * One page per AP is enough: an AP runs only this bring-up code and then
 * halts.  The stack is allocated with pmm_alloc() (not kmalloc) because
 * smp_init() runs before kmalloc_init() in arch_init().
 */
#define AP_STACK_SIZE        4096u
#define AP_INIT_DELAY_MS     10u
#define AP_SIPI_GAP_US       200u
#define AP_ONLINE_TIMEOUT_US 100000u

extern uint8_t ap_trampoline_start[];
extern uint8_t ap_trampoline_end[];
extern uint8_t ap_trampoline_cr3[];
extern uint8_t ap_trampoline_esp[];
extern uint8_t ap_trampoline_entry[];
extern uint8_t ap_trampoline_index[];

static uint32_t bsp_cr0;
static uint32_t bsp_cr4;

static uint32_t off_cr3;
static uint32_t off_esp;
static uint32_t off_entry;
static uint32_t off_index;

static void put_dec(uint32_t value)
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

static inline uint32_t read_cr0(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint32_t read_cr4(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr4(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

/*
 * Short delays for MP bring-up.
 *
 * The ACPI PM timer is a free-running counter at exactly 3.579545 MHz,
 * which makes it an interrupt-independent time source; the FADT gives
 * its I/O port (acpi_pm_timer_read).  PIT channel 2 was tried first but
 * its OUT bit is not observable through port 0x61 under QEMU, so polling
 * it never terminates.  When no PM timer exists, a bounded busy loop is
 * used: approximate, but it never hangs the BSP.
 */
#define PM_TIMER_HZ 3579545u

static void delay_us(uint32_t us)
{
    const struct acpi_info *info = acpi_get_info();

    if (info->pm_timer_supported)
    {
        const uint32_t mask = info->pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
        const uint32_t ticks = (us * (PM_TIMER_HZ / 1000u) + 999u) / 1000u;
        const uint32_t start = acpi_pm_timer_read();

        for (uint32_t guard = 0; guard < 100000000u; guard++)
        {
            if (((acpi_pm_timer_read() - start) & mask) >= ticks)
                return;
        }
        return;
    }

    for (volatile uint32_t i = 0; i < us * 10u; i++)
        ;
}

static void delay_ms(uint32_t ms)
{
    while (ms > 0)
    {
        delay_us(1000);
        ms--;
    }
}

/*
 * Temporary page directory for the trampoline: identity-map only the
 * 0x8000 page (so the stub survives the CR3 switch) and share the
 * kernel's upper half (so the AP stack, entry point and kernel image are
 * reachable).  The kernel directory itself is never modified, so a
 * misbehaving AP cannot corrupt the BSP's address space.
 */
static phys_addr_t build_temp_dir(void)
{
    const phys_addr_t dir_phys = pmm_alloc();
    if (dir_phys == 0)
        return 0;

    uint32_t *dir = (uint32_t *)phys_to_virt(dir_phys);
    memset(dir, 0, PMM_FRAME_SIZE);

    const uint32_t *kdir = (const uint32_t *)phys_to_virt(paging_kernel_dir_phys());
    for (uint32_t i = 768; i < 1024; i++)
        dir[i] = kdir[i];

    const phys_addr_t pt_phys = pmm_alloc();
    if (pt_phys == 0)
        return 0;

    uint32_t *pt = (uint32_t *)phys_to_virt(pt_phys);
    memset(pt, 0, PMM_FRAME_SIZE);
    pt[AP_TRAMPOLINE_ADDR >> 12] =
        AP_TRAMPOLINE_ADDR | PAGING_PAGE_PRESENT | PAGING_PAGE_RW;

    dir[0] = (uint32_t)pt_phys | PAGING_PAGE_PRESENT | PAGING_PAGE_RW;
    return dir_phys;
}

static bool wait_online(struct cpu *c, uint32_t timeout_us)
{
    uint32_t waited = 0;

    while (!c->online && waited < timeout_us)
    {
        delay_us(100);
        waited += 100;
    }

    return c->online != 0;
}

/*
 * AP entry point.  Reached in 32-bit protected mode with paging on and a
 * flat temporary GDT; @index is the descriptor assigned by the BSP.
 */
void ap_entry(uint32_t index)
{
    struct cpu *c = cpu_for_index(index);
    if (c == 0)
    {
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    /* Per-CPU GDT (with the %fs data segment), TSS and the shared IDT. */
    gdt_load_cpu(c);
    __asm__ volatile("lidt %0" : : "m"(idtp));

    /*
     * Leave the trampoline's temporary low identity map behind: from now
     * on this AP runs on the real kernel directory (the trampoline only
     * needed the identity page until the jump to the higher half).
     */
    __asm__ volatile("mov %0, %%cr3"
                     :
                     : "r"((uint32_t)paging_kernel_dir_phys())
                     : "memory");

    /* This CPU now runs on the shared kernel directory. */
    c->page_dir = (uint32_t *)phys_to_virt(paging_kernel_dir_phys());
    c->page_dir_phys = paging_kernel_dir_phys();

    /* Match the BSP's control-register state (CR0 keeps paging on). */
    write_cr0(bsp_cr0);
    write_cr4(bsp_cr4);

    if (lapic_init_ap() != 0)
    {
        /* Park with interrupts off; the BSP reports the timeout. */
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    /*
     * Same bus clock as the BSP (one machine, one LAPIC clock), so the
     * BSP's calibrated count gives this CPU the same 100 Hz tick.
     */
    lapic_timer_start_ap();

    c->online = 1;

    /* Enter this CPU's idle task, then run tasks from its queue. */
    sched_ap_start();

    /* sched_ap_start() never returns. */
    for (;;)
        __asm__ volatile("cli; hlt");
}

static int bring_up_ap(struct cpu *c, phys_addr_t temp_dir)
{
    uint8_t *tramp = (uint8_t *)phys_to_virt(AP_TRAMPOLINE_ADDR);

    *(uint32_t *)(tramp + off_cr3) = (uint32_t)temp_dir;
    *(uint32_t *)(tramp + off_esp) = c->kernel_stack_top;
    *(uint32_t *)(tramp + off_entry) = (uint32_t)ap_entry;
    *(uint32_t *)(tramp + off_index) = c->index;

    /* Parameters must be visible before the AP starts executing. */
    __asm__ volatile("" ::: "memory");

    if (lapic_send_init(c->apic_id) != 0)
        return -1;

    delay_ms(AP_INIT_DELAY_MS);

    if (lapic_send_sipi(c->apic_id, AP_TRAMPOLINE_VECTOR) != 0)
        return -1;

    delay_us(AP_SIPI_GAP_US);

    if (lapic_send_sipi(c->apic_id, AP_TRAMPOLINE_VECTOR) != 0)
        return -1;

    delay_us(AP_SIPI_GAP_US);

    return wait_online(c, AP_ONLINE_TIMEOUT_US) ? 0 : -1;
}

void smp_init(void)
{
    if (!apic_enabled())
    {
        console_puts("[--] smp: APIC not enabled, staying uniprocessor\n");
        return;
    }

    cpus[0].apic_id = lapic_id();
    cpus[0].online = 1;

    const struct madt_info *madt = apic_madt_info();
    uint32_t discovered = (madt != 0) ? madt->cpu_stored : 1;
    if (discovered == 0)
        discovered = 1;

    uint32_t online = 1;

    if (discovered > 1)
    {
        /*
         * The page is also reserved before pmm_init() (arch_init) so it
         * can never have been handed out; mark it again for clarity.
         */
        pmm_mark_used(AP_TRAMPOLINE_ADDR, PMM_FRAME_SIZE);

        memcpy(phys_to_virt(AP_TRAMPOLINE_ADDR), ap_trampoline_start,
               (size_t)(ap_trampoline_end - ap_trampoline_start));

        off_cr3 = (uint32_t)(ap_trampoline_cr3 - ap_trampoline_start);
        off_esp = (uint32_t)(ap_trampoline_esp - ap_trampoline_start);
        off_entry = (uint32_t)(ap_trampoline_entry - ap_trampoline_start);
        off_index = (uint32_t)(ap_trampoline_index - ap_trampoline_start);

        const phys_addr_t temp_dir = build_temp_dir();
        if (temp_dir == 0)
        {
            console_puts("[--] smp: no memory for the AP trampoline\n");
            return;
        }

        bsp_cr0 = read_cr0();
        bsp_cr4 = read_cr4();

        uint32_t next = 1;

        for (uint32_t i = 0; i < discovered && i < madt->cpu_stored; i++)
        {
            const uint32_t id = madt->cpu_apic_ids[i];
            if (id == cpus[0].apic_id)
                continue;
            if (next >= MAX_CPUS)
                break;

            struct cpu *c = &cpus[next];
            c->index = next;
            c->apic_id = id;
            c->online = 0;

            const phys_addr_t stack = pmm_alloc();
            if (stack == 0)
                break;
            c->kernel_stack_top =
                ((uint32_t)phys_to_virt(stack) + AP_STACK_SIZE) & ~0xFu;

            gdt_build_cpu(c);

            /*
             * The scheduler must be ready before the AP enters it: create
             * this CPU's idle task now, while only the BSP is touching
             * the descriptor.
             */
            sched_cpu_prepare(c);

            if (bring_up_ap(c, temp_dir) == 0)
            {
                online++;
                next++;
            }
            else
            {
                console_puts("[--] smp: AP ");
                put_dec(id);
                console_puts(" did not come online\n");
            }
        }

        /*
         * Every started AP has switched to the kernel directory before
         * setting online, so the temporary directory can be released
         * once all of them are up.  On a failure keep it: a late AP
         * must never run against freed page tables.
         */
        if (online == discovered)
        {
            uint32_t *dir = (uint32_t *)phys_to_virt(temp_dir);
            if (dir[0] & PAGING_PAGE_PRESENT)
                pmm_free(dir[0] & ~0xFFFu);
            pmm_free(temp_dir);
        }

        percpu_set_count(next);
    }

    console_puts("[OK] smp: ");
    put_dec(online);
    console_puts(online == 1 ? " CPU online (BSP id " : " CPUs online (BSP id ");
    put_dec(cpus[0].apic_id);
    console_puts(")\n");
}
