#include <stdint.h>
#include <stddef.h>
#include <arch/console.h>
#include <arch/fdt.h>
#include <arch/initrd.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/sbi.h>
#include <arch/timer.h>
#include <arch/trap.h>
#include <arch/user.h>
#include <arch/virtio_blk.h>
#include <kernel/block.h>
#include <kernel/console.h>
#include <kernel/fat32.h>
#include <kernel/fd.h>
#include <kernel/fs.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vfs.h>
#include <string.h>

/* Hart that reached riscv64_main; secondary harts are parked in head.S. */
uint64_t boot_hartid;

/* Physical load address of the kernel image (see paging.h). */
uint64_t kernel_phys_base;

/* Physical address of the device tree, handed over by OpenSBI. */
static uint64_t boot_dtb_pa;

/*
 * Boot VFS self-test contract.  The three initrd files are produced by the
 * Makefile (R64_INITRD_* rules); the FAT32 file is written by `make disk`
 * for riscv64 (or by hand with mkfs.fat + mcopy).  Keep the names and
 * contents in sync with those recipes.
 */
#define SELFTEST_HELLO_FILE   "hello.txt"
#define SELFTEST_HELLO_TEXT   "Hello from the embedded MUPIXFS on riscv64\n"
#define SELFTEST_LONG_FILE    "a-rather-long-file-name-from-the-initrd.txt"
#define SELFTEST_LONG_TEXT    "The long name survives MUPIXFS entry packing.\n"
#define SELFTEST_PATTERN_FILE "pattern.bin"
#define SELFTEST_PATTERN_SIZE 40960u
#define SELFTEST_DISK_FILE    "disk.txt"
#define SELFTEST_DISK_TEXT    "Hello from FAT32 on virtio-blk\n"

#define SELFTEST_BUF 256

static int disk_mounted;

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
        console_putdec(memmap.reserved_count - before);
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
/* Kernel tasks                                                        */
/* ------------------------------------------------------------------ */

static int idle_printed;

/* ------------------------------------------------------------------ */
/* Boot mounts and VFS self-test                                       */
/* ------------------------------------------------------------------ */

/*
 * Mount the initrd at "/" and, when a block device is registered, the
 * FAT32 volume at "/disk".  Mirrors kernel/main.c's i386 boot_mounts(),
 * except that no /disk line is printed when there is no disk at all.
 */
static void boot_mounts(void)
{
    block_device_t *disk;
    int rc;

    vfs_init();

    rc = vfs_mount("/", &mupixfs_fs_type, NULL);
    if (rc != VFS_OK)
    {
        console_puts("[--] vfs: /: not mounted\n");
        return;
    }
    console_puts("[OK] vfs: / (mupixfs)\n");

    disk = block_first();
    if (!disk)
        return;

    rc = vfs_mount("/disk", &fat32_fs_type, disk);
    if (rc == VFS_OK)
    {
        console_puts("[OK] vfs: /disk (fat32)\n");
        disk_mounted = 1;
    }
    else
    {
        console_puts("[--] vfs: /disk: not FAT32\n");
    }
}

/* Read a whole file through the fd layer into @buf; NUL-terminates it. */
static int selftest_read_file(const char *path, char *buf, size_t cap,
                              size_t *out_len)
{
    size_t total = 0;
    int fd = fd_open(path, VFS_O_RDONLY);

    if (fd < 0)
    {
        console_puts("[--] vfs self-test: cannot open ");
        console_puts(path);
        console_putc('\n');
        return -1;
    }

    while (total + 1 < cap)
    {
        size_t done = 0;

        if (fd_read(fd, buf + total, cap - 1 - total, &done) < 0)
        {
            console_puts("[--] vfs self-test: read failed on ");
            console_puts(path);
            console_putc('\n');
            fd_close(fd);
            return -1;
        }
        if (done == 0)
            break;
        total += done;
    }

    fd_close(fd);
    buf[total] = '\0';
    *out_len = total;
    return 0;
}

static int selftest_compare(const char *path, const char *expect,
                            size_t expect_len)
{
    char buf[SELFTEST_BUF];
    size_t len = 0;

    if (selftest_read_file(path, buf, sizeof(buf), &len) < 0)
        return -1;

    if (len != expect_len || memcmp(buf, expect, expect_len) != 0)
    {
        console_puts("[--] vfs self-test: content mismatch on ");
        console_puts(path);
        console_putc('\n');
        return -1;
    }
    return 0;
}

static int selftest_stat(const char *path, uint32_t size)
{
    struct mupix_stat st;

    if (fd_stat_path(path, &st) < 0 || st.size != size)
    {
        console_puts("[--] vfs self-test: bad stat on ");
        console_puts(path);
        console_putc('\n');
        return -1;
    }
    return 0;
}

static int selftest_readdir_root(void)
{
    char name[VFS_NAME_MAX + 1];
    int hello = 0, long_name = 0, pattern = 0;
    int fd = fd_open("/", VFS_O_RDONLY);

    if (fd < 0)
    {
        console_puts("[--] vfs self-test: cannot open /\n");
        return -1;
    }

    while (fd_readdir(fd, name, sizeof(name)) == 0)
    {
        if (strcmp(name, SELFTEST_HELLO_FILE) == 0)
            hello = 1;
        else if (strcmp(name, SELFTEST_LONG_FILE) == 0)
            long_name = 1;
        else if (strcmp(name, SELFTEST_PATTERN_FILE) == 0)
            pattern = 1;
    }
    fd_close(fd);

    if (!hello || !long_name || !pattern)
    {
        console_puts("[--] vfs self-test: readdir / missing an entry\n");
        return -1;
    }
    return 0;
}

/*
 * Permanent boot self-check until userland exists (R6).  It exercises the
 * object manager, the fd layer and both filesystems.  A failure is
 * reported and the boot continues: it must never wedge the kernel.
 */
static void vfs_self_test(void)
{
    int ok = 1;

    if (selftest_compare("/" SELFTEST_HELLO_FILE, SELFTEST_HELLO_TEXT,
                         sizeof(SELFTEST_HELLO_TEXT) - 1) < 0)
        ok = 0;
    if (selftest_compare("/" SELFTEST_LONG_FILE, SELFTEST_LONG_TEXT,
                         sizeof(SELFTEST_LONG_TEXT) - 1) < 0)
        ok = 0;
    if (selftest_stat("/" SELFTEST_PATTERN_FILE, SELFTEST_PATTERN_SIZE) < 0)
        ok = 0;
    if (selftest_readdir_root() < 0)
        ok = 0;
    if (disk_mounted &&
        selftest_compare("/disk/" SELFTEST_DISK_FILE, SELFTEST_DISK_TEXT,
                         sizeof(SELFTEST_DISK_TEXT) - 1) < 0)
        ok = 0;

    if (ok)
        console_puts("[OK] vfs self-test\n");
    else
        console_puts("[--] vfs self-test failed\n");
}

/* ------------------------------------------------------------------ */

/*
 * Runs at the higher half.  Entered from enter_higher_half() below.
 *
 * Boot order mirrors i386 where it makes sense:
 *   trap -> percpu -> PMM -> kmalloc -> virtio -> scheduler ->
 *   object -> initrd -> mounts -> VFS self-test -> timer -> idle.
 */
static void higher_half_main(void)
{
    /* The direct map was executable during the hand-off only. */
    paging_lock_down();

    console_puts("[main] higher half, global at ");
    console_puthex((uint64_t)&boot_hartid);
    console_puts(", sizeof(size_t) = ");
    console_putdec(sizeof(size_t));
    console_putc('\n');

    trap_init();

    /* tp = &cpus[0] (the boot hart is CPU index 0). */
    percpu_init((uint32_t)boot_hartid);

    /* The final Sv39 root is already active (paging_init ran earlier). */
    this_cpu()->page_dir = (uint64_t *)phys_to_virt(paging_root_pa());
    this_cpu()->page_dir_phys = paging_root_pa();

    /* The boot flow becomes CPU 0's idle task; its stack top is here. */
    uintptr_t sp;
    asm volatile("mv %0, sp" : "=r"(sp));
    this_cpu()->kernel_stack_top = sp;

    build_memmap(boot_dtb_pa, fdt_totalsize());

    pmm_init(&memmap);

    pmm_stats_t stats = pmm_get_stats();
    console_puts("[PMM] managed base ");
    console_puthex((uint64_t)pmm_managed_base());
    console_puts(", limit ");
    console_puthex((uint64_t)pmm_max_phys());
    console_puts("\n[PMM] total ");
    console_putdec(stats.total_frames);
    console_puts(" frames, used ");
    console_putdec(stats.used_frames);
    console_puts(", free ");
    console_putdec(stats.free_frames);
    if (stats.unmanaged_bytes)
    {
        console_puts(", unmanaged ");
        console_putdec(stats.unmanaged_bytes);
        console_puts(" bytes");
    }
    console_puts("\n");

    kmalloc_init(KMALLOC_DEFAULT_SIZE);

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

    sched_init();

    if (object_init() != OBJ_OK)
        console_puts("[ERR] object manager init failed\n");
    else
        console_puts("[OK] object manager init\n");

    /* The embedded initrd lives in .rodata: a kernel virtual address,
     * which is exactly what mupixfs_init() requires. */
    mupixfs_init((void *)embedded_initrd);
    boot_mounts();

    /* The fd layer resolves descriptors through the current task's
     * handle table, so the self-test runs after sched_init(). */
    vfs_self_test();

    /*
     * R6a demos: one task runs the hello user program, one runs a program
     * that faults on an unmapped address.  Both enter U-mode and are torn
     * down by the trap path (exit/fault), leaving the idle task running.
     */
    task_create(user_demo_task);
    task_create(user_fault_task);

    timer_init(read_timebase());
    timer_enable();

    /*
     * Idle loop.  It runs whenever both user demos are preempted, blocked
     * or have been torn down; once both have finished (exit and fault)
     * and a few timer ticks have been observed, shut down.
     */
    for (;;)
    {
        sched_schedule();

        if (!idle_printed)
        {
            console_puts("[idle] idle task running\n");
            idle_printed = 1;
        }

        if (user_demo_done && user_fault_done && sched_get_ticks() >= 20)
        {
            /* Reap both zombies (frees their address spaces and stacks). */
            int status;
            int reaped = 0;
            while (sched_wait_child(&status) >= 0)
                reaped++;

            console_puts("[main] reaped ");
            console_putdec((uint64_t)reaped);
            console_puts(" user task(s), finished at tick ");
            console_putdec(sched_get_ticks());
            console_puts(", shutting down\n");
            sbi_shutdown();
        }

        asm volatile("wfi");
    }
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

void riscv64_main(uint64_t hartid, uint64_t dtb, uint64_t phys_base)
{
    boot_hartid = hartid;
    boot_dtb_pa = dtb;
    kernel_phys_base = phys_base;

    console_init();
    console_puts("MUPIX riscv64 (OpenSBI) hart ");
    console_putdec(hartid);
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

    /* Build the final Sv39 tables and switch to them. */
    paging_init(dtb_va);

    /* The final root is active: continue in the higher half. */
    enter_higher_half();
}
