
// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/lspci/lspci.c - List PCI devices through the Dynamic Device Manager.
 *
 * Uses device_list(), device_open() and device_pci_read().  PCI
 * configuration reads are side-effect-free inspection, so the kernel serves
 * them to a namespace handle with READ access; MMIO/IRQ would need a claim.
 *
 * Usage:
 *   lspci       List all registered PCI devices
 *   lspci -v    Show PCI configuration and BAR information
 *   lspci -k    Show device ownership information
 *   lspci -vv   Show all available information
 */
#include <device.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PCI_VENDOR_ID       0x00u
#define PCI_DEVICE_ID       0x02u
#define PCI_CLASS_REVISION  0x08u
#define PCI_HEADER_TYPE     0x0cu
#define PCI_BAR0            0x10u

#define PCI_BAR_IO          0x01u
#define PCI_BAR_TYPE_MASK   0x06u
#define PCI_BAR_TYPE_64     0x04u
#define PCI_BAR_PREFETCH    0x08u

#define PCI_HEADER_NORMAL   0x00u
#define PCI_HEADER_BRIDGE   0x01u

static const char *pci_class_name(uint8_t cls, uint8_t sub)
{
    switch (cls)
    {
    case 0x00:
        return "Unclassified";
    case 0x01:
        switch (sub)
        {
        case 0x00: return "SCSI storage controller";
        case 0x01: return "IDE interface";
        case 0x02: return "Floppy disk controller";
        case 0x04: return "RAID bus controller";
        case 0x05: return "ATA controller";
        case 0x06: return "SATA controller";
        case 0x07: return "SAS controller";
        case 0x08: return "NVM controller";
        default:   return "Mass storage controller";
        }
    case 0x02:
        switch (sub)
        {
        case 0x00: return "Ethernet controller";
        case 0x01: return "Token ring controller";
        case 0x02: return "FDDI controller";
        case 0x03: return "ATM controller";
        case 0x80: return "Other network controller";
        default:   return "Network controller";
        }
    case 0x03:
        switch (sub)
        {
        case 0x00: return "VGA compatible controller";
        case 0x01: return "XGA controller";
        case 0x02: return "3D controller";
        default:   return "Display controller";
        }
    case 0x04:
        return "Multimedia controller";
    case 0x05:
        return "Memory controller";
    case 0x06:
        switch (sub)
        {
        case 0x00: return "Host bridge";
        case 0x01: return "ISA bridge";
        case 0x02: return "EISA bridge";
        case 0x03: return "MCA bridge";
        case 0x04: return "PCI bridge";
        case 0x05: return "PCMCIA bridge";
        case 0x07: return "CardBus bridge";
        case 0x09: return "Semi-transparent bridge";
        case 0x80: return "Other bridge";
        default:   return "Bridge";
        }
    case 0x07:
        return "Communication controller";
    case 0x08:
        return "System peripheral";
    case 0x09:
        return "Input device controller";
    case 0x0a:
        return "Docking station";
    case 0x0b:
        return "Processor";
    case 0x0c:
        switch (sub)
        {
        case 0x00: return "FireWire controller";
        case 0x03: return "USB controller";
        case 0x04: return "Fibre Channel controller";
        case 0x05: return "SMBus controller";
        case 0x06: return "InfiniBand controller";
        case 0x07: return "IPMI interface";
        case 0x08: return "SERCOS controller";
        case 0x09: return "CANbus controller";
        default:   return "Serial bus controller";
        }
    case 0x0d:
        return "Wireless controller";
    case 0x0e:
        return "Intelligent controller";
    case 0x0f:
        return "Satellite controller";
    case 0x10:
        return "Encryption controller";
    case 0x11:
        return "Signal processing controller";
    case 0x12:
        return "Processing accelerator";
    case 0x13:
        return "Non-essential instrumentation";
    default:
        return "Unknown device";
    }
}

static const char *owner_name(uint32_t owner)
{
    switch (owner)
    {
    case DEVICE_OWNER_NONE:   return "unbound";
    case DEVICE_OWNER_KERNEL: return "kernel";
    case DEVICE_OWNER_USER:   return "userspace";
    default:                  return "unknown";
    }
}

static const char *state_name(uint32_t state)
{
    switch (state)
    {
    case DEVICE_STATE_UNBOUND:     return "unbound";
    case DEVICE_STATE_CLAIMED:     return "claimed";
    case DEVICE_STATE_REMOVED:     return "removed";
    case DEVICE_STATE_QUARANTINED: return "quarantined";
    default:                       return "unknown";
    }
}

static int pci_read(int fd, uint32_t offset, uint32_t *value)
{
    return device_pci_read(fd, offset, 4, value);
}

static void print_bars(int fd, uint32_t header_type)
{
    uint32_t count;

    switch (header_type & 0x7fu)
    {
    case PCI_HEADER_NORMAL:
        count = 6;
        break;
    case PCI_HEADER_BRIDGE:
        count = 2;
        break;
    default:
        printf("        BARs: unsupported header layout\n");
        return;
    }

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t bar;

        if (pci_read(fd, PCI_BAR0 + i * 4u, &bar) < 0)
        {
            printf("        BAR%u: unavailable\n", (unsigned)i);
            continue;
        }

        if (bar == 0)
            continue;

        if (bar & PCI_BAR_IO)
        {
            printf("        BAR%u: I/O 0x%04x\n",
                   (unsigned)i, (unsigned)(bar & ~0x3u));
            continue;
        }

        const uint32_t type = bar & PCI_BAR_TYPE_MASK;
        const int prefetch = (bar & PCI_BAR_PREFETCH) != 0;

        if (type == PCI_BAR_TYPE_64)
        {
            uint32_t high;

            if (i + 1u >= count)
            {
                printf("        BAR%u: malformed 64-bit BAR\n",
                       (unsigned)i);
                continue;
            }

            if (pci_read(fd, PCI_BAR0 + (i + 1u) * 4u, &high) < 0)
            {
                printf("        BAR%u: 64-bit address unavailable\n",
                       (unsigned)i);
                i++;
                continue;
            }

            /*
             * The in-tree printf has no %llx: print the 64-bit address as
             * two 32-bit halves (%x is always eight hex digits here).
             */
            printf("        BAR%u: MMIO 64-bit 0x%x%08x%s\n",
                   (unsigned)i, (unsigned)high,
                   (unsigned)(bar & ~0x0fu),
                   prefetch ? " (prefetchable)" : "");

            i++;
        }
        else
        {
            printf("        BAR%u: MMIO 32-bit 0x%08x%s\n",
                   (unsigned)i, (unsigned)(bar & ~0x0fu),
                   prefetch ? " (prefetchable)" : "");
        }
    }
}

static void print_verbose(int fd)
{
    uint32_t class_rev;
    uint32_t header;

    if (pci_read(fd, PCI_CLASS_REVISION, &class_rev) < 0)
    {
        printf("        PCI configuration space unavailable\n");
        return;
    }

    if (pci_read(fd, PCI_HEADER_TYPE, &header) < 0)
    {
        printf("        Header type unavailable\n");
        return;
    }

    const uint8_t rev = (uint8_t)(class_rev & 0xffu);
    const uint8_t prog = (uint8_t)((class_rev >> 8) & 0xffu);
    const uint8_t sub = (uint8_t)((class_rev >> 16) & 0xffu);
    const uint8_t cls = (uint8_t)((class_rev >> 24) & 0xffu);
    const uint8_t hdr = (uint8_t)((header >> 16) & 0xffu);

    printf("        Class:    %02x:%02x:%02x (%s)\n",
           (unsigned)cls, (unsigned)sub, (unsigned)prog,
           pci_class_name(cls, sub));

    printf("        Revision: 0x%02x\n", (unsigned)rev);
    printf("        Header:   0x%02x%s\n",
           (unsigned)(hdr & 0x7fu),
           (hdr & 0x80u) ? " (multifunction)" : "");

    print_bars(fd, hdr);
}

int main(int argc, char **argv)
{
    int verbose = 0;
    int show_owner = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-v") == 0)
            verbose = 1;
        else if (strcmp(argv[i], "-vv") == 0)
        {
            verbose = 1;
            show_owner = 1;
        }
        else if (strcmp(argv[i], "-k") == 0)
            show_owner = 1;
        else
        {
            printf("usage: lspci [-v|-vv|-k]\n");
            return 1;
        }
    }

    static mupix_device_info_t devs[DEVICE_MAX];

    const int n = device_list(devs, DEVICE_MAX, NULL);
    if (n < 0)
    {
        printf("lspci: device_list failed (errno %d)\n", errno);
        return 1;
    }

    int found = 0;

    for (int i = 0; i < n; i++)
    {
        const mupix_device_info_t *d = &devs[i];

        if (d->bus_type != DEVICE_BUS_PCI)
            continue;

        found++;

        printf("%04x:%04x %s [%02x]\n",
               (unsigned)(d->vendor_id & 0xffffu),
               (unsigned)(d->device_id & 0xffffu),
               d->name[0] ? d->name : "PCI device",
               (unsigned)(d->class_code & 0xffu));

        if (show_owner)
        {
            printf("        Owner: %s",
                   owner_name(d->owner_kind));

            if (d->owner_kind == DEVICE_OWNER_USER)
                printf(" (PID %u)", (unsigned)d->owner_pid);

            printf(", state: %s\n", state_name(d->state));
        }

        if (!verbose)
            continue;

        /*
         * Read-only config-space inspection: no exclusive claim, so it
         * also works on a device that a driver already owns.
         */
        int fd = device_open(d->name, DEVICE_ACCESS_READ);
        if (fd < 0)
        {
            printf("        Cannot inspect configuration space"
                   " (errno %d)\n", errno);
            continue;
        }

        print_verbose(fd);
        close(fd);
    }

    if (!found)
        printf("lspci: no PCI devices found\n");

    return 0;
}
