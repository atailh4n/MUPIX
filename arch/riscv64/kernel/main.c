#include <stdint.h>
#include <arch/console.h>
#include <arch/fdt.h>
#include <arch/paging.h>
#include <arch/sbi.h>
#include <arch/timer.h>
#include <arch/trap.h>

/* Hart that reached riscv64_main; secondary harts are parked in head.S. */
uint64_t boot_hartid;

/* Physical load address of the kernel image (see paging.h). */
uint64_t kernel_phys_base;

extern void ebreak_point(void);

/* Default QEMU virt timebase, used if /cpus lacks the property. */
#define DEFAULT_TIMEBASE 10000000ULL

static void print_memory(uint32_t addr_cells, uint32_t size_cells)
{
    uint32_t node, len;
    const void *reg;
    uint64_t base, size;

    console_puts("  memory : ");
    if (fdt_find_device_type("memory", &node) != 0)
    {
        console_puts("[--] not found\n");
        return;
    }
    reg = fdt_get_prop(node, "reg", &len);
    if (!reg || len < (addr_cells + size_cells) * 4)
    {
        console_puts("[--] no usable reg\n");
        return;
    }

    base = fdt_read_cells(reg, 0, addr_cells);
    size = fdt_read_cells(reg, addr_cells, size_cells);
    console_puts("[ok] base ");
    console_puthex(base);
    console_puts(" size ");
    console_puthex(size);
    if (size && (size & ((1u << 20) - 1)) == 0)
    {
        console_puts(" (");
        console_putdec(size >> 20);
        console_puts(" MiB)");
    }
    console_putc('\n');
}

static void print_device(const char *name, const char *compat,
                         uint32_t addr_cells, uint32_t size_cells)
{
    uint32_t node, len;
    const void *reg;

    console_puts("  ");
    console_puts(name);
    console_puts(" : ");
    if (fdt_find_compatible(compat, &node) != 0)
    {
        console_puts("[--] not found\n");
        return;
    }
    reg = fdt_get_prop(node, "reg", &len);
    if (!reg || len < (addr_cells + size_cells) * 4)
    {
        console_puts("[--] no usable reg\n");
        return;
    }

    console_puts("[ok] base ");
    console_puthex(fdt_read_cells(reg, 0, addr_cells));
    console_puts(" size ");
    console_puthex(fdt_read_cells(reg, addr_cells, size_cells));
    console_putc('\n');
}

static void print_timer(uint32_t addr_cells, uint32_t size_cells)
{
    if (fdt_find_compatible("riscv,clint0", 0) == 0)
    {
        print_device("clint", "riscv,clint0", addr_cells, size_cells);
        return;
    }
    if (fdt_find_compatible("riscv,aclint-mswi", 0) == 0)
    {
        print_device("mswi", "riscv,aclint-mswi", addr_cells, size_cells);
        return;
    }
    if (fdt_find_compatible("riscv,aclint-mtimer", 0) == 0)
    {
        print_device("mtimer", "riscv,aclint-mtimer", addr_cells, size_cells);
        return;
    }
    print_device("clint", "riscv,clint0", addr_cells, size_cells);
}

/* Timebase from /cpus/timebase-frequency. */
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

/* Substring search, enough for /chosen/bootargs. */
static int str_contains(const char *haystack, const char *needle)
{
    const char *h;
    const char *n;

    for (; *haystack; haystack++)
    {
        h = haystack;
        n = needle;
        while (*h && *n && *h == *n)
        {
            h++;
            n++;
        }
        if (!*n)
            return 1;
    }
    return 0;
}

/* /chosen/bootargs, or NULL.  QEMU puts -append there. */
static const char *bootargs(void)
{
    uint32_t node, len;
    const void *prop;

    if (fdt_find_path("/chosen", &node) != 0)
        return 0;
    prop = fdt_get_prop(node, "bootargs", &len);
    return prop;
}

/* Deliberate fault for the "fault" bootarg: a lower-half address has
 * no mapping in the final tables, so the load raises a page fault. */
static void fault_demo(void)
{
    volatile uint64_t value;

    console_puts("[fault] loading from unmapped address 0x10000000\n");
    value = *(volatile uint64_t *)0x10000000ULL;
    (void)value;

    /* Not reached: the trap handler shuts down on a load page fault. */
    console_puts("[fault] unexpected: load succeeded\n");
}

/* Runs at the higher half.  Entered from enter_higher_half() below. */
static void higher_half_main(void)
{
    const char *args;

    /* The direct map was executable during the hand-off only. */
    paging_lock_down();

    console_puts("[main] higher half, global at ");
    console_puthex((uint64_t)&boot_hartid);
    console_putc('\n');

    trap_init();

    console_puts("\nTriggering ebreak at ");
    console_puthex((uint64_t)ebreak_point);
    console_puts("...\n");
    ebreak_point();
    console_puts("[main] ebreak returned, execution continues\n");

    args = bootargs();
    if (args && str_contains(args, "fault"))
        fault_demo();

    timer_init(read_timebase());
    timer_enable();

    /* Wait for the tick-driven shutdown. */
    for (;;)
        asm volatile("wfi");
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
    uint32_t addr_cells, size_cells;

    boot_hartid = hartid;
    kernel_phys_base = phys_base;

    console_init();
    console_puts("MUPIX riscv64 (OpenSBI) hart ");
    console_putdec(hartid);
    console_puts(", DTB at ");
    console_puthex(dtb);
    console_putc('\n');

    /* The device tree is a physical address; reach it through the
     * direct map (it is inside the mapped RAM). */
    dtb = (uint64_t)DIRECT_MAP(dtb);

    if (fdt_init((const void *)dtb) != 0)
    {
        console_puts("  dtb    : [--] invalid device tree\n");
        sbi_shutdown();
    }

    fdt_cells(&addr_cells, &size_cells);

    print_memory(addr_cells, size_cells);
    print_device("uart", "ns16550a", addr_cells, size_cells);
    print_device("plic", "riscv,plic0", addr_cells, size_cells);
    print_timer(addr_cells, size_cells);

    /* Build the final Sv39 tables and switch to them. */
    paging_init(dtb);

    /* The final root is active: continue in the higher half. */
    enter_higher_half();
}
