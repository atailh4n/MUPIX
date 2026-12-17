// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/sbi.h>
#include <arch/smp.h>
#include <arch/timer.h>
#include <arch/trap.h>
#include <kernel/console.h>
#include <kernel/fdt.h>
#include <kernel/sched.h>

/*
 * SMP bring-up on riscv64 through the SBI HSM extension, mirroring what
 * i386 does with INIT/SIPI in arch/i386/kernel/smp.c.
 *
 * HART MAPPING
 *  /cpus lists every hart (reg = hart id, status = "okay"/"disabled").
 *  The boot hart becomes CPU index 0 and the enabled harts fill 1..n-1 in
 *  device-tree order.  The boot hart is index 0 by choice: the generic
 *  scheduler scans CPUs 0..cpu_count()-1 and early boot only knows the
 *  BSP (see arch/percpu.h).
 *
 * AP START
 *  The SBI HSM hart_start enters S-mode with paging OFF, satp = 0,
 *  interrupts off, a0 = hartid.  The AP lands in ap_entry_stub
 *  (boot/head.S, .text.boot) at its identity address:
 *    1. read its entry from the .boot.data parameter table,
 *    2. load satp with the kernel root and flush the TLB,
 *    3. switch sp to its static 32 KiB stack,
 *    4. jump to ap_entry() in the higher half.
 *  paging_init() identity-maps the boot region in the kernel root so the
 *  instruction fetch right after the satp write is translated; the stub
 *  jumps to the higher-half entry immediately after it.
 *
 * SYNCHRONIZATION
 *  smp_init() runs after sched_init(), kmalloc_init() and the boot hart's
 *  timer.  Each AP's idle task is created by the BSP (sched_cpu_prepare)
 *  before that hart is started, so the AP never touches global
 *  initialization: it only sets up its own CSRs, timer and stack, then
 *  enters sched_ap_start().  The parameter table is published with a
 *  full fence before hart_start; the AP reports online with a release
 *  store and the BSP waits for it with a bounded rdtime deadline.
 *
 *  SSIP (software IPI) is enabled on the APs but not used: like i386,
 *  cross-CPU wakeups ride on the per-hart timer tick (every hart takes
 *  timer interrupts and rescans its queue), so no IPI sender is needed.
 */

#define AP_STACK_SIZE (32 * 1024)

/* Bounded wait for an AP to reach the scheduler (milliseconds). */
#define AP_ONLINE_TIMEOUT_MS 1000

/* AP kernel stacks, indexed by HART ID: the stub runs before the hartid
 * -> CPU index mapping exists.  The boot hart keeps the boot stack. */
static uint8_t ap_stacks[MAX_HARTS][AP_STACK_SIZE] __attribute__((aligned(16)));

/* Number of CPU slots assigned by smp_hart_map_init(). */
static uint32_t mapped_cpus = 1;

_Static_assert(AP_PARAM_HARTS == MAX_HARTS, "AP_PARAM_HARTS must match MAX_HARTS");
_Static_assert(AP_PARAM_STRIDE == sizeof(struct ap_boot_param),
               "head.S strides the AP parameter table by AP_PARAM_STRIDE");
_Static_assert(__builtin_offsetof(struct ap_boot_param, satp) == AP_PARAM_SATP,
               "AP_PARAM_SATP out of sync");
_Static_assert(__builtin_offsetof(struct ap_boot_param, stack_top) ==
                   AP_PARAM_STACK_TOP,
               "AP_PARAM_STACK_TOP out of sync");
_Static_assert(__builtin_offsetof(struct ap_boot_param, entry) == AP_PARAM_ENTRY,
               "AP_PARAM_ENTRY out of sync");


/* ------------------------------------------------------------------ */
/* Device-tree CPU enumeration                                        */
/* ------------------------------------------------------------------ */

/* "okay" (or the older "ok") means enabled; a missing status is enabled. */
static int hart_enabled(uint32_t node)
{
    uint32_t len;
    const char *s = fdt_get_prop(node, "status", &len);

    if (!s)
        return 1;

    return (len >= 5 && s[0] == 'o' && s[1] == 'k' && s[2] == 'a' &&
            s[3] == 'y' && s[4] == '\0') ||
           (len >= 3 && s[0] == 'o' && s[1] == 'k' && s[2] == '\0');
}

uint32_t smp_hart_map_init(uint64_t boot_hartid)
{
    uint64_t harts[MAX_HARTS];
    uint32_t count = 0;
    uint32_t node;

    percpu_init();

    if (fdt_find_path("/cpus", &node) == 0)
    {
        uint32_t len, addr_cells = 1;
        const void *prop = fdt_get_prop(node, "#address-cells", &len);

        if (prop && len >= 4)
            addr_cells = fdt_read_bits32(prop, 0);
        if (addr_cells == 0 || addr_cells > 4)
            addr_cells = 1;

        uint32_t child;
        for (int rc = fdt_first_child(node, &child); rc == 0;
             rc = fdt_next_sibling(child, &child))
        {
            const void *reg;

            if (!hart_enabled(child))
                continue;
            reg = fdt_get_prop(child, "reg", &len);
            if (!reg || len < addr_cells * 4)
                continue;
            if (count >= MAX_HARTS)
            {
                console_puts("[--] smp: more harts than MAX_HARTS, "
                             "ignoring the rest\n");
                break;
            }
            harts[count++] = fdt_read_cells(reg, 0, addr_cells);
        }
    }

    /* The boot hart is CPU 0 whether or not /cpus described it. */
    percpu_boot_hart(boot_hartid);

    uint32_t next = 1;
    for (uint32_t i = 0; i < count; i++)
    {
        if (harts[i] == boot_hartid)
            continue;
        if (next >= MAX_CPUS)
        {
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)harts[i]);
            console_puts(" ignored (MAX_CPUS reached)\n");
            continue;
        }
        if (harts[i] >= MAX_HARTS)
        {
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)harts[i]);
            console_puts(" beyond MAX_HARTS, not started\n");
            continue;
        }
        if (percpu_map_hart(harts[i], next) == 0)
            next++;
    }

    mapped_cpus = next;

    console_puts("[cpus] ");
    console_putdec(mapped_cpus);
    console_puts(" mapped, boot hart ");
    console_putdec((uint32_t)boot_hartid);
    console_puts(" -> CPU 0\n");

    return mapped_cpus;
}

/* ------------------------------------------------------------------ */
/* AP start                                                           */
/* ------------------------------------------------------------------ */

static uint64_t read_time(void)
{
    uint64_t t;

    asm volatile("rdtime %0" : "=r"(t) : : "memory");
    return t;
}

/* Wait for @c to report online; rdtime bounds it to @ms milliseconds. */
static int wait_online(struct cpu *c, uint32_t ms)
{
    const uint64_t freq = timer_frequency();
    const uint64_t delta = (freq / 1000) * ms;
    const uint64_t deadline = read_time() + delta;

    while (!__atomic_load_n(&c->online, __ATOMIC_ACQUIRE))
    {
        if ((int64_t)(read_time() - deadline) >= 0)
            return -1;
    }
    return 0;
}

void smp_init(void)
{
    uint32_t started = 0;
    uint32_t highest = 0;
    uint64_t satp;

    if (sbi_probe_extension(SBI_EXT_HSM) <= 0)
    {
        console_puts("[--] smp: SBI HSM extension unavailable, "
                     "staying uniprocessor\n");
        return;
    }

    satp = paging_satp();

    for (uint32_t idx = 1; idx < mapped_cpus; idx++)
    {
        struct cpu *c = &cpus[idx];
        const uint64_t hartid = c->hartid;
        const long status = sbi_hart_get_status((unsigned long)hartid);

        if (status == SBI_HSM_STATE_STARTED)
        {
            /* It runs somewhere already (HSM cannot restart it). */
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)hartid);
            console_puts(" already started, skipped\n");
            continue;
        }
        if (status != SBI_HSM_STATE_STOPPED)
        {
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)hartid);
            console_puts(" not available (state ");
            console_putdec((uint32_t)status);
            console_puts(")\n");
            continue;
        }

        c->kernel_stack_top =
            (uintptr_t)&ap_stacks[hartid][AP_STACK_SIZE] & ~(uintptr_t)15;

        /* The idle task is this AP's first context: create it here,
         * while only the BSP touches the descriptor. */
        sched_cpu_prepare(c);

        struct ap_boot_param *p = (struct ap_boot_param *)(uintptr_t)
            (DIRECT_MAP_BASE + ap_boot_params_pa + hartid * AP_PARAM_STRIDE);

        p->satp = satp;
        p->stack_top = c->kernel_stack_top;
        p->entry = (uint64_t)ap_entry;

        /* Publish the parameters before the hart can fetch them. */
        __sync_synchronize();

        if (sbi_hart_start((unsigned long)hartid, (unsigned long)ap_stub_pa,
                           0) != 0)
        {
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)hartid);
            console_puts(" failed to start\n");
            continue;
        }

        if (wait_online(c, AP_ONLINE_TIMEOUT_MS) != 0)
        {
            console_puts("[--] smp: hart ");
            console_putdec((uint32_t)hartid);
            console_puts(" did not come online\n");
            continue;
        }

        started++;
        if (idx > highest)
            highest = idx;
    }

    /*
     * The scheduler scans CPU indices 0..cpu_count()-1 and skips offline
     * ones, so the count must cover the highest online index: a failed
     * hart in the middle leaves a hole that pick_cpu() simply skips.
     */
    percpu_set_count(highest + 1);

    console_puts("[OK] smp: ");
    console_putdec(started + 1);
    console_puts(started == 0 ? " CPU online\n" : " CPUs online\n");
}

/*
 * Higher-half entry of a started hart.  Runs with the kernel root active,
 * on this hart's static stack, with no global state to re-initialize.
 */
void ap_entry(uint64_t hartid)
{
    struct cpu *c = cpu_for_hartid(hartid);

    if (!c)
    {
        for (;;)
            asm volatile("wfi");
    }

    /* tp = this hart's descriptor; sscratch = 0 is the S-mode invariant
     * of trap_entry.S. */
    asm volatile("mv tp, %0" : : "r"(c) : "memory");
    asm volatile("csrw sscratch, zero" : : : "memory");
    trap_init();

    /* The kernel root is active from the satp switch in the stub: track
     * it like the BSP does (paging_switch() keeps it current later). */
    c->page_dir = (uint64_t *)phys_to_virt(paging_root_pa());
    c->page_dir_phys = paging_root_pa();

    /* The kernel is lp64 and never uses FP: FS = Initial, like a fresh
     * user task, so the trap-return path can hand FP to userland.  SUM
     * is cleared: S-mode must not touch user pages outside the copy
     * helpers' explicit windows. */
    asm volatile("csrc sstatus, %0" : : "r"((uint64_t)(SSTATUS_FS_MASK |
                                                       SSTATUS_SUM))
                 : "memory");
    asm volatile("csrs sstatus, %0" : : "r"((uint64_t)SSTATUS_FS_INITIAL)
                 : "memory");

    /* S-mode software (IPI) and timer interrupts. */
    asm volatile("csrs sie, %0" : : "r"((uint64_t)((1 << 1) | (1 << 5)))
                 : "memory");

    /* Per-hart timer: arm mtimecmp for this hart and unmask STIE. */
    timer_hart_start();

    asm volatile("csrs sstatus, %0" : : "r"((uint64_t)SSTATUS_SIE)
                 : "memory");

    /* Everything this hart needs is ready: the BSP may stop waiting. */
    __atomic_store_n(&c->online, 1, __ATOMIC_RELEASE);

    /* Enter the idle task, then take work from the run queues. */
    sched_ap_start();

    for (;;)
        asm volatile("wfi");
}
