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
#include <arch/virtio_net.h>
#include <kernel/block.h>
#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/display.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/memmap.h>
#include <kernel/net.h>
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
        size_t before = memmap.reserved_count;
        for (int rc = fdt_first_child(node, &child); rc == 0;
             rc = fdt_next_sibling(child, &child))
        {
            const void *r = fdt_get_prop(child, "reg", &len);
            if (r)
                parse_reg(r, len, addr_cells, size_cells, 0);
        }
        console_puts("[memmap] /reserved-memory from the DTB: ");
        console_putdec64(memmap.reserved_count - before);
        console_puts(" region(s)\n");
    }
    else
    {
        /*
         * QEMU's virt DTB has no /reserved-memory node (verified by
         * dumping it).  Reserve conservatively instead of guessing:
         * everything below the kernel image is firmware/boot stub, and
         * the image, page tables and DTB are reserved explicitly.
         */
        console_puts("[memmap] /reserved-memory absent from the DTB; "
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

    /* Sort and coalesce: no range is listed (or reserved) twice. */
    merge_memmap_lists();

    console_puts("[memmap] usable regions:\n");
    for (size_t i = 0; i < memmap.region_count; i++)
    {
        console_puts("  ");
        console_puthex((uint64_t)memmap.regions[i].start);
        console_puts(" - ");
        console_puthex((uint64_t)memmap.regions[i].end);
        console_puts(memmap.regions[i].usable ? " usable\n" : " reserved\n");
    }
    console_puts("[memmap] reserved regions:\n");
    for (size_t i = 0; i < memmap.reserved_count; i++)
    {
        console_puts("  ");
        console_puthex((uint64_t)memmap.reserved[i].start);
        console_puts(" - ");
        console_puthex((uint64_t)memmap.reserved[i].end);
        console_putc('\n');
    }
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

/* ------------------------------------------------------------------ */
/* Network configuration                                               */
/* ------------------------------------------------------------------ */

/*
 * QEMU's user-mode network has fixed, documented addresses: the guest is
 * 10.0.2.15/24, the virtual gateway 10.0.2.2 and the DNS server 10.0.2.3.
 * The device tree does not carry them (there is no DHCP client here), so
 * they are the defaults; the bootargs can override them with
 * "ip=a.b.c.d/prefix", "gw=a.b.c.d" and "dns=a.b.c.d"
 * (e.g. -append "ip=10.0.2.16/24").
 */
#define NET_DEFAULT_IP      NET_IP4(10, 0, 2, 15)
#define NET_DEFAULT_MASK    NET_IP4(255, 255, 255, 0)
#define NET_DEFAULT_GATEWAY NET_IP4(10, 0, 2, 2)
#define NET_DEFAULT_DNS     NET_IP4(10, 0, 2, 3)

static void parse_net_config(uint32_t *ip, uint32_t *mask, uint32_t *gw,
                             uint32_t *dns)
{
    uint32_t chosen, len = 0;
    const char *args;
    size_t i = 0;

    *ip = NET_DEFAULT_IP;
    *mask = NET_DEFAULT_MASK;
    *gw = NET_DEFAULT_GATEWAY;
    *dns = NET_DEFAULT_DNS;

    if (fdt_find_path("/chosen", &chosen) != 0)
        return;
    args = fdt_get_prop(chosen, "bootargs", &len);
    if (!args)
        return;

    while (i < len)
    {
        size_t start, tlen;

        while (i < len && args[i] == ' ')
            i++;
        start = i;
        while (i < len && args[i] != ' ')
            i++;
        tlen = i - start;

        if (tlen > 3 && memcmp(args + start, "ip=", 3) == 0)
        {
            uint32_t addr;
            unsigned prefix;

            if (net_parse_cidr(args + start + 3, tlen - 3, &addr, &prefix) == 0)
            {
                *ip = addr;
                *mask = net_prefix_mask(prefix);
            }
        }
        else if (tlen > 3 && memcmp(args + start, "gw=", 3) == 0)
        {
            uint32_t addr;

            if (net_parse_ipv4(args + start + 3, tlen - 3, &addr, NULL) == 0)
                *gw = addr;
        }
        else if (tlen > 4 && memcmp(args + start, "dns=", 4) == 0)
        {
            uint32_t addr;

            if (net_parse_ipv4(args + start + 4, tlen - 4, &addr, NULL) == 0)
                *dns = addr;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Kernel tasks                                                        */
/* ------------------------------------------------------------------ */

/*
 * First user process (the riscv64 counterpart of i386's init_wrapper):
 * exec /init from the mounted VFS.  task_execve builds the address space,
 * loads the ELF64, and enters U-mode through the normal trap-return path.
 * NULL argv means "the kernel caller": task_execve uses the path itself
 * as argv[0].  A non-NULL argv would be interpreted as user pointers.
 */
static void init_task(void)
{
    /*
     * Give init its standard descriptors first, then the display
     * capability (fd 3): the exec below keeps both, and every later exec
     * (init -> shell -> display server) inherits them.
     */
    fd_install_console_std();
    display_install_fd_current();

    if (task_execve("/init", NULL, NULL) < 0)
    {
        console_puts("[ERR] cannot exec /init\n");
        for (;;)
            task_yield();
    }
}

/* Architecture hook: start the first user process and record its assigned PID. */
void arch_start_init(void)
{
    const uint32_t pid = task_create(init_task);
    sched_set_init_pid(pid);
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

    /*
     * Find a virtio-net PCI function and map its BARs now, for the same
     * paging-arena reason as the GPU.  The MMIO transport is found later,
     * once the PMM exists.
     */
    virtio_net_probe();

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

    /* virtio-net (PCI if the early probe found one, else virtio-mmio) and
     * the minimal IPv4 stack.  Addresses: QEMU user-net defaults unless
     * the DTB bootargs override them. */
    {
        uint32_t net_ip, net_mask, net_gw, net_dns;

        parse_net_config(&net_ip, &net_mask, &net_gw, &net_dns);
        dns_set_server(net_dns);
        virtio_net_init(net_ip, net_mask, net_gw);
    }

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
    net_set_tick_source(timer_ticks);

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
        .disk = block_first(),
        .initrd = embedded_initrd,
        .initrd_size = embedded_initrd_len,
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

    /* Build the final Sv39 tables and switch to them.  The boot region
     * stays identity-mapped for the AP trampoline. */
    paging_init(dtb_va, boot_base);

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
