// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stddef.h>
#include <arch/console.h>
#include <kernel/fdt.h>
#include <arch/initrd.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/pci.h>
#include <arch/percpu.h>
#include <arch/sbi.h>
#include <arch/smp.h>
#include <arch/timer.h>
#include <arch/trap.h>
#include <arch/user.h>
#include <arch/virtio_blk.h>
#include <arch/virtio_gpu.h>
#include <arch/virtio_input.h>
#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/debug.h>
#include <kernel/display.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/memmap.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/random.h>
#include <kernel/stack_chk.h>
#include <string.h>

/* Hart that reached riscv64_main (the cold boot hart, not necessarily 0). */
uint64_t boot_hartid;

/* Physical load address of the kernel image (see paging.h). */
uint64_t kernel_phys_base;

/*
 * Boot-stub hand-off addresses (see boot/head.S).  The higher half cannot
 * take a PC-relative reference to the identity-linked boot region, so the
 * stub passes these in registers:
 *   ap_boot_params_pa - AP parameter table, written here through the
 *                        direct map and read by the AP stub with paging
 *                        off;
 *   ap_stub_pa         - physical entry point for SBI HSM hart_start.
 */
uint64_t ap_boot_params_pa;
uint64_t ap_stub_pa;

/* Physical address of the device tree, handed over by OpenSBI. */
static uint64_t boot_dtb_pa;
static uint64_t initrd_start_pa, initrd_end_pa;

/* Default QEMU virt timebase, used if /cpus lacks the property. */
#define DEFAULT_TIMEBASE 10000000ULL

/* The generic kernel is LP64-clean on riscv64: prove it at compile time. */
_Static_assert(sizeof(size_t) == 8, "riscv64 must be LP64 (sizeof(size_t) == 8)");
_Static_assert(sizeof(uintptr_t) == 8, "riscv64 pointers must be 64-bit");
_Static_assert(sizeof(phys_addr_t) == 8, "physical addresses must be 64-bit");

/* ------------------------------------------------------------------ */
/* Boot memory map from the device tree                                 */
/* ------------------------------------------------------------------ */

static boot_mem_region_t regions[PMM_MAX_REGIONS];
static pmm_reserved_region_t reserved[PMM_MAX_RESERVED];
static boot_memmap_t memmap;

static void add_region(uint64_t start, uint64_t end, int usable)
{
    if (end <= start)
        return;
    if (memmap.region_count >= PMM_MAX_REGIONS)
        panic("MEMMAP: too many memory regions");
    regions[memmap.region_count].start = (phys_addr_t)start;
    regions[memmap.region_count].end = (phys_addr_t)end;
    regions[memmap.region_count].usable = usable != 0;
    memmap.region_count++;
}

static void add_reserved(uint64_t start, uint64_t end)
{
    if (end <= start)
        return;
    if (memmap.reserved_count >= PMM_MAX_RESERVED)
        panic("MEMMAP: too many reserved regions");
    reserved[memmap.reserved_count].start = (phys_addr_t)start;
    reserved[memmap.reserved_count].end = (phys_addr_t)end;
    memmap.reserved_count++;
}

/* Walk every (address, size) pair of a reg property. */
static void parse_reg(const void *reg, uint32_t len, uint32_t addr_cells,
                      uint32_t size_cells, int add_as_memory)
{
    const uint32_t cells = addr_cells + size_cells;

    if (!reg || cells == 0)
        return;

    for (uint32_t i = 0; i + cells <= len / 4; i += cells)
    {
        const uint64_t base = fdt_read_cells(reg, i, addr_cells);
        const uint64_t size = fdt_read_cells(reg, i + addr_cells, size_cells);

        if (add_as_memory)
            add_region(base, base + size, 1);
        else
            add_reserved(base, base + size);
    }
}

/*
 * Normalize the boot lists before they are logged and handed to the PMM.
 * The same physical range can arrive from several sources (the DTB's
 * /reserved-memory, the conservative firmware span below the kernel, the
 * kernel image, the page-table arena, the DTB itself), and the log used
 * to list the duplicates as separate lines.
 */
static void merge_memmap_lists(void)
{
    static memmap_range_t merged[PMM_MAX_RESERVED];

    /*
     * Usable regions can overlap or touch too.  The /memory entries are
     * all usable today; a mixed list is left untouched rather than merged
     * across a usability boundary (the PMM treats non-usable entries as
     * reserved).
     */
    bool all_usable = true;
    for (size_t i = 0; i < memmap.region_count; i++)
    {
        if (!regions[i].usable)
        {
            all_usable = false;
            break;
        }
    }
    if (all_usable)
    {
        size_t n = memmap.region_count;

        for (size_t i = 0; i < n; i++)
        {
            merged[i].start = (uint64_t)regions[i].start;
            merged[i].end = (uint64_t)regions[i].end;
        }
        n = memmap_range_merge(merged, n);
        for (size_t i = 0; i < n; i++)
        {
            regions[i].start = (phys_addr_t)merged[i].start;
            regions[i].end = (phys_addr_t)merged[i].end;
            regions[i].usable = true;
        }
        memmap.region_count = n;
    }

    /* Reserved regions: firmware entries, our spans and the DTB overlap. */
    size_t n = memmap.reserved_count;
    for (size_t i = 0; i < n; i++)
    {
        merged[i].start = (uint64_t)reserved[i].start;
        merged[i].end = (uint64_t)reserved[i].end;
    }
    n = memmap_range_merge(merged, n);
    for (size_t i = 0; i < n; i++)
    {
        reserved[i].start = (phys_addr_t)merged[i].start;
        reserved[i].end = (phys_addr_t)merged[i].end;
    }
    memmap.reserved_count = n;
}

static void build_memmap(uint64_t dtb_pa, uint64_t dtb_size)
{
    uint32_t node, len, addr_cells, size_cells;
    const void *reg;

    memset(&memmap, 0, sizeof(memmap));
    memmap.regions = regions;
    memmap.reserved = reserved;

    fdt_cells(&addr_cells, &size_cells);

    /* Usable RAM: /memory reg entries. */
    if (fdt_find_device_type("memory", &node) != 0)
        panic("MEMMAP: /memory not found in the device tree");
    reg = fdt_get_prop(node, "reg", &len);
    if (!reg || len < (addr_cells + size_cells) * 4)
        panic("MEMMAP: /memory has no usable reg");
    parse_reg(reg, len, addr_cells, size_cells, 1);

    /* Reserved regions explicitly described by the firmware. */
    if (fdt_find_path("/reserved-memory", &node) == 0)
    {
        uint32_t child;
        for (int rc = fdt_first_child(node, &child); rc == 0;
             rc = fdt_next_sibling(child, &child))
        {
            const void *r = fdt_get_prop(child, "reg", &len);
            if (r)
                parse_reg(r, len, addr_cells, size_cells, 0);
        }
        KDEBUG_MEMMAP("[memmap] /reserved-memory from the DTB: %u region(s)\n",
                      (unsigned)memmap.reserved_count);
    }
    else
    {
        /*
         * QEMU's virt DTB has no /reserved-memory node (verified by
         * dumping it).  Reserve conservatively instead of guessing:
         * everything below the kernel image is firmware/boot stub, and
         * the image, page tables and DTB are reserved explicitly.
         */
        KDEBUG_MEMMAP("[memmap] /reserved-memory absent from the DTB; "
                      "reserving firmware, kernel, page tables and DTB\n");
    }

    /*
     * [RAM base, kernel image) is OpenSBI plus the identity-mapped boot
     * stub.  The DTB does not describe OpenSBI, so reserve the whole span
     * below the kernel rather than hard-coding an address or size.
     */
    if (memmap.region_count == 0)
        panic("MEMMAP: no memory region");
    uint64_t ram_base = (uint64_t)regions[0].start;
    for (size_t i = 1; i < memmap.region_count; i++)
    {
        if ((uint64_t)regions[i].start < ram_base)
            ram_base = (uint64_t)regions[i].start;
    }
    add_reserved(ram_base, arch_kernel_phys_start());

    /* Kernel image itself. */
    add_reserved(arch_kernel_phys_start(), arch_kernel_phys_end());

    /* Page tables and any boot allocations made before pmm_init(). */
    add_reserved(arch_kernel_phys_end(), paging_arena_used_end());

    /* The device tree blob is live memory: paging and FDT reads use it. */
    add_reserved(dtb_pa, dtb_pa + dtb_size);
    add_reserved(initrd_start_pa, initrd_end_pa);

    /* Sort and coalesce: no range is listed (or reserved) twice. */
    merge_memmap_lists();

    KDEBUG_MEMMAP("[memmap] usable regions:\n");
    for (size_t i = 0; i < memmap.region_count; i++)
        KDEBUG_MEMMAP("  %p - %p %s\n",
                      (void *)(uintptr_t)memmap.regions[i].start,
                      (void *)(uintptr_t)memmap.regions[i].end,
                      memmap.regions[i].usable ? "usable" : "reserved");
    KDEBUG_MEMMAP("[memmap] reserved regions:\n");
    for (size_t i = 0; i < memmap.reserved_count; i++)
        KDEBUG_MEMMAP("  %p - %p\n",
                      (void *)(uintptr_t)memmap.reserved[i].start,
                      (void *)(uintptr_t)memmap.reserved[i].end);
}

/* ------------------------------------------------------------------ */
/* Timebase from /cpus/timebase-frequency                               */
/* ------------------------------------------------------------------ */

static uint64_t read_timebase(void)
{
    uint32_t node, len;
    const void *prop;

    if (fdt_find_path("/cpus", &node) == 0)
    {
        prop = fdt_get_prop(node, "timebase-frequency", &len);
        if (prop && len >= 4)
            return fdt_read_bits32(prop, 0);
    }
    return DEFAULT_TIMEBASE;
}

/* Raw /chosen/bootargs, pointing into the reserved device tree. */
static const char *boot_cmdline;
static size_t boot_cmdline_len;

/*
 * Read the boot command line from /chosen/bootargs (plan 0.10-03 B2).
 *
 * FDT properties are length-delimited, but a bootargs value is a string:
 * a property without a NUL terminator, or with data after the first NUL,
 * is malformed.  It is ignored with a log line rather than guessed at
 * (the plan's rule for riscv64).  The pointer stays valid because the DTB
 * is reserved in the memory map for the whole boot.
 */
static void read_boot_cmdline(void)
{
    uint32_t node;
    uint32_t len = 0;
    const void *prop;

    if (fdt_find_path("/chosen", &node) != 0)
        return;
    prop = fdt_get_prop(node, "bootargs", &len);
    if (!prop || len == 0)
        return;

    const char *str = (const char *)prop;
    size_t n = 0;

    while (n < len && str[n])
        n++;
    if (n == len)
    {
        console_puts("[--] bootargs: /chosen/bootargs is not NUL-terminated;"
                     " ignored\n");
        return;
    }
    for (size_t i = n + 1; i < len; i++)
    {
        if (str[i])
        {
            console_puts("[--] bootargs: data after the /chosen/bootargs NUL;"
                         " ignored\n");
            return;
        }
    }

    boot_cmdline = str;
    boot_cmdline_len = n;
}

/* ------------------------------------------------------------------ */
/* Kernel tasks                                                        */
/* ------------------------------------------------------------------ */

/*
 * First user process:
 * exec /init from the mounted VFS.  task_execve builds the address space,
 * loads the ELF64, and enters U-mode through the normal trap-return path.
 * NULL argv means "the kernel caller": task_execve uses the path itself
 * as argv[0].  A non-NULL argv would be interpreted as user pointers.
 */
void arch_enter_init(void)
{
    /* Userspace decides which children inherit the console and optional display. */
    fd_install_console_std();
    display_install_fd_current();

    /*
     * PID 1 argv comes from the boot command line (plan 0.10-03 B3):
     * argv[0] is the init path, then every accepted boot token.  The
     * vector is kernel-resident, so it goes through arch_exec_kernel()
     * rather than task_execve()'s user-pointer copy.  envp is empty.
     */
    int argc = 0;
    char *const *argv = boot_init_argv(&argc);

    if (arch_exec_kernel(BOOT_INIT_PATH, (const char *const *)argv, argc,
                         NULL, 0) < 0)
    {
        panic("cannot execute " BOOT_INIT_PATH);
    }
}

/* ------------------------------------------------------------------ */

/*
 * Runs at the higher half.  Entered from enter_higher_half() below.
 *
 * This function owns architecture bring-up only:
 *   trap -> percpu -> PMM -> kmalloc -> virtio -> scheduler -> timer,
 * then it fills boot_info_t and calls the generic kernel_main() (objects,
 * initrd, mounts, VFS self-test, banner, init task, idle loop).
 *
 * It is compiled without the stack protector because it installs the
 * canary part-way through its own frame: a canary saved at entry (with
 * the guard still zero) would never match at return.  Everything it
 * calls before the rdtime probe runs with the initial zero guard, i.e.
 * unprotected; that is a documented limit of the riscv64 boot path.
 */
__attribute__((no_stack_protector))
static void higher_half_main(void)
{
    /* The direct map was executable during the hand-off only. */
    paging_lock_down();

    console_puts("[main] higher half, global at ");
    console_puthex((uint64_t)&boot_hartid);
    console_puts(", sizeof(size_t) = ");
    console_putdec64(sizeof(size_t));
    console_putc('\n');

    /*
     * tp = &cpus[0].  The boot hart is CPU index 0 by choice; the mapping
     * from hart ids (the boot hart is not necessarily hart 0, nor is it
     * necessarily the first /cpus child) is the explicit table built
     * here, never hartid == index.
     */
    smp_hart_map_init(boot_hartid);

    /* stvec is per-hart and indexes a stub table by CPU index, so tp
     * must be installed first. */
    trap_init();

    /* The final Sv39 root is already active (paging_init ran earlier). */
    this_cpu()->page_dir = (uint64_t *)phys_to_virt(paging_root_pa());
    this_cpu()->page_dir_phys = paging_root_pa();

    /* The boot flow becomes CPU 0's idle task; its stack top is here. */
    uintptr_t sp;
    asm volatile("mv %0, sp" : "=r"(sp));
    this_cpu()->kernel_stack_top = sp;

    /*
     * PCIe enumeration from the ECAM described by the DTB.  It must run
     * before build_memmap(): mapping the ECAM extends the boot page-table
     * arena, and the memmap reserves everything up to the arena end (see
     * paging_map_mmio()).
     */
    pci_init();

    /*
     * Find the virtio-gpu PCI function and map its capability BARs now:
     * paging_map_mmio() may only extend the boot page-table arena before
     * the PMM reserves it (see arch/riscv64/include/arch/paging.h).  The
     * transport and the scanout are brought up after pmm_init().
     */
    virtio_gpu_probe();

    build_memmap(boot_dtb_pa, fdt_totalsize());

    pmm_init(&memmap);

    pmm_stats_t stats = pmm_get_stats();
    console_puts("[PMM] managed base ");
    console_puthex((uint64_t)pmm_managed_base());
    console_puts(", limit ");
    console_puthex((uint64_t)pmm_max_phys());
    console_puts("\n[PMM] total ");
    console_putdec64(stats.total_frames);
    console_puts(" frames, used ");
    console_putdec64(stats.used_frames);
    console_puts(", free ");
    console_putdec64(stats.free_frames);
    if (stats.unmanaged_bytes)
    {
        console_puts(", unmanaged ");
        console_putdec64(stats.unmanaged_bytes);
        console_puts(" bytes");
    }
    console_puts("\n");

    kmalloc_init(KMALLOC_DEFAULT_SIZE);

    /*
     * virtio-gpu: allocate the framebuffer, hand it to the device as a 2D
     * resource, set scanout 0 and switch the text console to the
     * framebuffer when all of that worked.  It needs the PMM (framebuffer
     * and virtqueue rings) and the BARs mapped by virtio_gpu_probe(); a
     * failure leaves the SBI console as the only output.
     */
    virtio_gpu_init();

    /*
     * Edge check: a frame from the PMM lies above managed_base and is
     * writable/readable through the direct map.
     */
    const phys_addr_t probe = pmm_alloc();
    if (!probe || probe < pmm_managed_base())
        panic("riscv64: pmm_alloc returned a frame below managed_base");
    volatile uint64_t *probe_virt = (volatile uint64_t *)phys_to_virt(probe);
    *probe_virt = 0xC0FFEE123456789AULL;
    if (*probe_virt != 0xC0FFEE123456789AULL)
        panic("riscv64: allocated frame not reachable through the direct map");
    pmm_free(probe);
    console_puts("[OK] direct map: frame ");
    console_puthex((uint64_t)probe);
    console_puts(" write/read verified\n");

    /* virtio-mmio block devices (polled, no interrupts). */
    virtio_blk_init();

    /* virtio-mmio keyboard: feeds the console input path.  The console
     * falls back to the SBI legacy console when no device is present. */
    virtio_input_init();

    /*
     * sched_init() stays here rather than in kernel_main(): on i386 the
     * scheduler must exist before smp_init() creates the AP idle tasks,
     * so it cannot be moved after the architecture bring-up on both
     * arches.  It runs on the boot CPU after per-CPU state exists and
     * before any task is created.
     */
    sched_init();

    /*
     * Start the periodic tick before handing over: the generic idle loop
     * waits for interrupts, and the timer was the last piece of arch
     * setup.  The boot task is still the idle task, so early ticks are
     * harmless until kernel_main() creates init.
     */
    timer_init(read_timebase());
    timer_enable();

    /*
     * rdtime is now proven usable (timer_init probed it): install the
     * stack-protector canary.  Functions that ran earlier executed with
     * the initial zero guard and are documented as unprotected; the
     * guard is non-zero from here on.
     */
    uint64_t now;
    __asm__ volatile("rdtime %0" : "=r"(now) : : "memory");
    __stack_chk_guard = stack_chk_mix(now);

    /*
     * Seed the CSPRNG now that rdtime is known to be legal (timer_init
     * probed it), the scheduler tick is running and the PMM is up.  The
     * entropy hook below reads rdtime directly for jitter.
     */
    random_init();

    /*
     * Bring up the secondary harts now: the heap, the PMM, the scheduler
     * (with this hart's idle task) and the per-hart timer are ready, and
     * the stack-protector canary above is installed, so AP code can use
     * it.  Each AP only initializes itself and enters sched_ap_start();
     * global init stays here on the boot hart.
     */
    smp_init();

    boot_info_t info = {
        .memmap = NULL, /* pmm_init() already consumed it above */
        .initrd = initrd_end_pa ? phys_to_virt(initrd_start_pa) : __initrd_start,
        .initrd_size = initrd_end_pa ? initrd_end_pa - initrd_start_pa :
                       (uintptr_t)__initrd_end - (uintptr_t)__initrd_start,
        .cmdline = boot_cmdline,
        .cmdline_len = boot_cmdline_len,
        .timer_running = true,
    };

    kernel_main(&info);
}

/*
 * Runs at the direct-map alias of the kernel, after paging_init() has
 * installed the final tables.  Jump to the higher-half alias of
 * higher_half_main and never come back.
 */
static void enter_higher_half(void)
{
    uint64_t direct = (uint64_t)&higher_half_main;
    uint64_t high = KERNEL_VIRT_BASE +
                    (direct - DIRECT_MAP_BASE - kernel_phys_base);

    ((void (*)(void))high)();

    for (;;)
        asm volatile("wfi");
}

/*
 * The C entry reached from head.S.  It runs before rdtime is known to be
 * usable, so it is compiled without the stack protector: the guard is
 * still zero here (see higher_half_main).
 *
 * a3-a5 are the boot-stub hand-off addresses (see boot/head.S and the
 * globals above); they are consumed before paging_init() drops the
 * bootstrap identity map.
 */
__attribute__((no_stack_protector))
void riscv64_main(uint64_t hartid, uint64_t dtb, uint64_t phys_base,
                  uint64_t boot_base, uint64_t ap_params, uint64_t ap_stub)
{
    boot_hartid = hartid;
    boot_dtb_pa = dtb;
    kernel_phys_base = phys_base;
    ap_boot_params_pa = ap_params;
    ap_stub_pa = ap_stub;

    console_init();
    console_puts("MUPIX riscv64 (OpenSBI) hart ");
    console_putdec64(hartid);
    console_puts(", DTB at ");
    console_puthex(dtb);
    console_putc('\n');

    /* The device tree is a physical address; reach it through the
     * direct map (it is inside the mapped RAM). */
    const uint64_t dtb_va = (uint64_t)DIRECT_MAP(dtb);

    if (fdt_init((const void *)dtb_va) != 0)
    {
        console_puts("  dtb    : [--] invalid device tree\n");
        sbi_shutdown();
    }

    /* Kernel command line for PID 1 (Multiboot-style key=value tokens). */
    read_boot_cmdline();

    /* Build the final Sv39 tables and switch to them.  The boot region
     * stays identity-mapped for the AP trampoline. */
    if (fdt_initrd_range(&initrd_start_pa, &initrd_end_pa) < 0)
    {
        console_puts("[ERR] invalid /chosen initrd properties\n");
        sbi_shutdown();
    }
    paging_init(dtb_va, boot_base, initrd_start_pa, initrd_end_pa);

    /* The final root is active: continue in the higher half. */
    enter_higher_half();
}

/*
 * Entropy hook for the kernel CSPRNG (kernel/random/random.c): rdtime is
 * cheap and jittery.  random_init() runs after timer_init() has probed
 * that the time CSR is actually usable, so this never traps here.
 */
uint64_t arch_entropy_sample(void)
{
    uint64_t t;

    asm volatile("rdtime %0" : "=r"(t) : : "memory");
    return t;
}
