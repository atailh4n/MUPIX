// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/virtio.h>

#include <arch/console.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/fdt.h>

#include <stdint.h>

/*
 * VirtIO-MMIO block and network device discovery (riscv64).
 *
 * Scans /soc/virtio,mmio nodes in the DTB, performs a read-only probe of
 * the MMIO magic/device_id registers, and registers every VIRTIO_ID_BLOCK
 * slot as an UNBOUND /devices/vda..vdh and every VIRTIO_ID_NET slot as an
 * UNBOUND /devices/virtio-net[1..3] without touching device status or queues.
 * Userspace drvmgr binds standalone drv_virtio_blk / drv_virtio_net instances.
 */

#define VIRTIO_BLK_MAX 8
#define VIRTIO_NET_MAX 4

static int vblk_count;
static int vnet_count;
static const char *const vblk_names[VIRTIO_BLK_MAX] = {
    "vda", "vdb", "vdc", "vdd", "vde", "vdf", "vdg", "vdh",
};
static const char *const vnet_names[VIRTIO_NET_MAX] = {
    "virtio-net", "virtio-net1", "virtio-net2", "virtio-net3",
};

static int virtio_mmio_discover_slot(uint64_t phys, uint64_t size, uint32_t irq)
{
    virtio_mmio_t vdev;
    int rc = virtio_mmio_probe(&vdev, phys);

    if (rc != VIRTIO_MMIO_OK)
        return 0;

    if (vdev.device_id == VIRTIO_ID_BLOCK)
    {
        if (vblk_count >= VIRTIO_BLK_MAX)
            return 0;

        device_desc_t desc = {
            .name = vblk_names[vblk_count],
            .kind = DEVICE_KIND_BLOCK,
            .bus_type = DEVICE_BUS_VIRTIO_MMIO,
            .vendor_id = 0x1AF4u,
            .device_id = VIRTIO_ID_BLOCK,
            .class_code = 0x018000u,
            .bus_addr = phys,
            .mmio_base = (phys_addr_t)phys,
            .mmio_size = (size_t)size,
            .irq = irq,
        };

        if (device_register(&desc) < 0)
            return 0;

        console_puts("[OK] virtio-blk: discovered ");
        console_puts(vblk_names[vblk_count]);
        console_puts(" at ");
        console_puthex(phys);
        console_puts(" (unbound)\n");
        vblk_count++;
        return 1;
    }

    if (vdev.device_id == VIRTIO_ID_NET)
    {
        if (vnet_count >= VIRTIO_NET_MAX)
            return 0;

        device_desc_t desc = {
            .name = vnet_names[vnet_count],
            .kind = DEVICE_KIND_NET,
            .bus_type = DEVICE_BUS_VIRTIO_MMIO,
            .vendor_id = 0x1AF4u,
            .device_id = VIRTIO_ID_NET,
            .class_code = 0x020000u,
            .bus_addr = phys,
            .mmio_base = (phys_addr_t)phys,
            .mmio_size = (size_t)size,
            .irq = irq,
        };

        if (device_register(&desc) < 0)
            return 0;

        console_puts("[OK] virtio-net: discovered ");
        console_puts(vnet_names[vnet_count]);
        console_puts(" at ");
        console_puthex(phys);
        console_puts(" (unbound)\n");
        vnet_count++;
        return 0;
    }

    console_puts("[--] virtio: device id ");
    console_putdec64(vdev.device_id);
    console_puts(" at ");
    console_puthex(phys);
    console_puts(" (not block/net)\n");
    return 0;
}

int virtio_blk_init(void)
{
    uint32_t soc, node, addr_cells, size_cells;
    int found = 0;

    fdt_cells(&addr_cells, &size_cells);
    if (fdt_find_path("/soc", &soc) != 0)
    {
        console_puts("[--] virtio: no /soc node\n");
        return 0;
    }

    for (int rc = fdt_first_child(soc, &node); rc == 0;
         rc = fdt_next_sibling(node, &node))
    {
        const void *reg;
        uint32_t reg_len, intr_len;
        uint32_t irq = 0;
        const void *intr;

        if (!fdt_node_compatible(node, "virtio,mmio"))
            continue;
        reg = fdt_get_prop(node, "reg", &reg_len);
        if (!reg || reg_len < (addr_cells + size_cells) * 4)
            continue;

        intr = fdt_get_prop(node, "interrupts", &intr_len);
        if (intr && intr_len >= 4)
            irq = fdt_read_bits32(intr, 0);

        for (uint32_t i = 0; i + addr_cells + size_cells <= reg_len / 4;
             i += addr_cells + size_cells)
        {
            uint64_t base = fdt_read_cells(reg, i, addr_cells);
            uint64_t size = fdt_read_cells(reg, i + addr_cells, size_cells);

            if (virtio_mmio_discover_slot(base, size, irq) == 1)
                found++;
        }
    }

    if (found == 0)
        console_puts("[--] virtio: no block device\n");

    return found;
}
