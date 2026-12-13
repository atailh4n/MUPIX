#include <stdint.h>
#include <arch/console.h>
#include <arch/fdt.h>
#include <arch/sbi.h>

/* Hart that reached riscv64_main; secondary harts are parked in head.S. */
uint64_t boot_hartid;

void trap_init(void);
extern void ebreak_point(void);

static uint64_t read_cells(const void *prop, uint32_t index, uint32_t cells)
{
    uint64_t value = 0;
    uint32_t i;

    for (i = 0; i < cells; i++)
        value = (value << 32) | fdt_read_bits32(prop, index + i);
    return value;
}

static void read_root_cells(uint32_t *addr_cells, uint32_t *size_cells)
{
    const void *prop;
    uint32_t len;

    *addr_cells = 2; /* DT spec defaults */
    *size_cells = 1;

    prop = fdt_get_prop(fdt_root_offset(), "#address-cells", &len);
    if (prop && len >= 4)
        *addr_cells = fdt_read_bits32(prop, 0);
    prop = fdt_get_prop(fdt_root_offset(), "#size-cells", &len);
    if (prop && len >= 4)
        *size_cells = fdt_read_bits32(prop, 0);

    if (*addr_cells == 0 || *addr_cells > 4)
        *addr_cells = 2;
    if (*size_cells == 0 || *size_cells > 4)
        *size_cells = 2;
}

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

    base = read_cells(reg, 0, addr_cells);
    size = read_cells(reg, addr_cells, size_cells);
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
    console_puthex(read_cells(reg, 0, addr_cells));
    console_puts(" size ");
    console_puthex(read_cells(reg, addr_cells, size_cells));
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

void riscv64_main(uint64_t hartid, uint64_t dtb)
{
    uint32_t addr_cells, size_cells;

    boot_hartid = hartid;

    console_init();
    console_puts("MUPIX riscv64 (OpenSBI) hart ");
    console_putdec(hartid);
    console_puts(", DTB at ");
    console_puthex(dtb);
    console_putc('\n');

    if (fdt_init((const void *)dtb) != 0)
    {
        console_puts("  dtb    : [--] invalid device tree\n");
        sbi_shutdown();
    }

    read_root_cells(&addr_cells, &size_cells);

    print_memory(addr_cells, size_cells);
    print_device("uart", "ns16550a", addr_cells, size_cells);
    print_device("plic", "riscv,plic0", addr_cells, size_cells);
    print_timer(addr_cells, size_cells);

    trap_init();

    console_puts("\nTriggering ebreak at ");
    console_puthex((unsigned long)ebreak_point);
    console_puts(" to demonstrate the trap handler...\n");
    ebreak_point();

    /* Not reached: the handler shuts the machine down. */
    console_puts("[main] trap returned, shutting down\n");
    sbi_shutdown();
}
