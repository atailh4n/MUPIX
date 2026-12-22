// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_AHCI_CORE_H
#define MUPIX_DRV_AHCI_CORE_H

/*
 * drivers/ahci/ahci_core.h - Portable, per-instance AHCI 1.3.1 / SATA driver
 * built strictly on the public MUPIX Driver SDK (<mupix_driver.h>).
 *
 * Zero kernel headers, zero global mutable state, zero 64-bit divisions.
 */

#include <mupix_driver.h>
#include <stddef.h>
#include <stdint.h>

/* HBA Generic Host Control Register Offsets (ABAR / BAR5). */
#define AHCI_REG_CAP       0x00u
#define AHCI_REG_GHC       0x04u
#define AHCI_REG_IS        0x08u
#define AHCI_REG_PI        0x0Cu
#define AHCI_REG_VS        0x10u
#define AHCI_REG_CAP2      0x24u
#define AHCI_REG_BOHC      0x28u

#define AHCI_GHC_HR        (1u << 0)
#define AHCI_GHC_IE        (1u << 1)
#define AHCI_GHC_AE        (1u << 31)

#define AHCI_CAP2_BOH      (1u << 0)
#define AHCI_BOHC_BOS      (1u << 0)
#define AHCI_BOHC_OOS      (1u << 1)
#define AHCI_BOHC_BB       (1u << 4)

/* Per-Port Register Offsets: base = 0x100 + port * 0x80. */
#define AHCI_PORT_BASE(p)  (0x100u + (uint32_t)(p) * 0x80u)
#define AHCI_PX_CLB        0x00u
#define AHCI_PX_CLBU       0x04u
#define AHCI_PX_FB         0x08u
#define AHCI_PX_FBU        0x0Cu
#define AHCI_PX_IS         0x10u
#define AHCI_PX_IE         0x14u
#define AHCI_PX_CMD        0x18u
#define AHCI_PX_TFD        0x20u
#define AHCI_PX_SIG        0x24u
#define AHCI_PX_SSTS       0x28u
#define AHCI_PX_SCTL       0x2Cu
#define AHCI_PX_SERR       0x30u
#define AHCI_PX_SACT       0x34u
#define AHCI_PX_CI         0x38u

#define AHCI_PXCMD_ST      (1u << 0)
#define AHCI_PXCMD_FRE     (1u << 4)
#define AHCI_PXCMD_FR      (1u << 14)
#define AHCI_PXCMD_CR      (1u << 15)

#define AHCI_PXIS_DHRS     (1u << 0)
#define AHCI_PXIS_PSS      (1u << 1)
#define AHCI_PXIS_DSS      (1u << 2)
#define AHCI_PXIS_SDBS     (1u << 3)
#define AHCI_PXIS_UFS      (1u << 4)
#define AHCI_PXIS_DPS      (1u << 5)
#define AHCI_PXIS_PCS      (1u << 6)
#define AHCI_PXIS_DMPS     (1u << 7)
#define AHCI_PXIS_IFS      (1u << 27)
#define AHCI_PXIS_HBDS     (1u << 28)
#define AHCI_PXIS_HBFS     (1u << 29)
#define AHCI_PXIS_TFES     (1u << 30)
#define AHCI_PXIS_CPDS     (1u << 31)

/* Port interrupt enables: completion, DMA/FIS setup errors and task-file
 * errors.  Errors are enabled so a failed command wakes the waiter instead of
 * burning the whole timeout. */
#define AHCI_PXIE_MASK     (AHCI_PXIS_DHRS | AHCI_PXIS_PSS | AHCI_PXIS_DSS | \
                            AHCI_PXIS_SDBS | AHCI_PXIS_UFS | AHCI_PXIS_DPS | \
                            AHCI_PXIS_PCS | AHCI_PXIS_DMPS | AHCI_PXIS_IFS | \
                            AHCI_PXIS_HBDS | AHCI_PXIS_HBFS | AHCI_PXIS_TFES | \
                            AHCI_PXIS_CPDS)

#define AHCI_PXTFD_ERR     (1u << 0)
#define AHCI_PXTFD_DRQ     (1u << 3)
#define AHCI_PXTFD_BSY     (1u << 7)

#define SATA_SIG_ATA       0x00000101u
#define SATA_SIG_ATAPI     0xEB140101u

/* ATA Commands & FIS Type. */
#define AHCI_FIS_REG_H2D       0x27u
#define ATA_CMD_IDENTIFY       0xECu
#define ATA_CMD_READ_DMA       0xC8u
#define ATA_CMD_WRITE_DMA      0xCAu
#define ATA_CMD_READ_DMA_EXT   0x25u
#define ATA_CMD_WRITE_DMA_EXT  0x35u
#define ATA_CMD_FLUSH_CACHE    0xE7u
#define ATA_CMD_FLUSH_CACHE_EX 0xEAu

#define AHCI_SECTOR_SIZE       512u
#define AHCI_SECTOR_SHIFT      9u
#define AHCI_PAGE_SIZE         4096u
#define AHCI_BOUNCE_BYTES      (64u * 1024u)
#define AHCI_MAX_PRDS          16u /* 16 * 4 KiB = 64 KiB max single command */

/* 32-byte AHCI Command Header (slot 0..31 in Command List). */
typedef struct ahci_cmd_hdr
{
    uint16_t flags;   /* bits 4:0 = CFL (in dwords), bit 6 = Write, bit 7 = Prefetch */
    uint16_t prdtl;   /* PRD table entry count */
    uint32_t prdbc;   /* bytes transferred (updated by HBA) */
    uint32_t ctba;    /* Command Table base low (128B aligned) */
    uint32_t ctbau;   /* Command Table base high */
    uint32_t rsvd[4];
} __attribute__((packed)) ahci_cmd_hdr_t;

_Static_assert(sizeof(ahci_cmd_hdr_t) == 32, "ahci_cmd_hdr_t must be 32 bytes");

/* 16-byte Physical Region Descriptor Table entry. */
typedef struct ahci_prdt_entry
{
    uint32_t dba;     /* Data Base Address low (2B aligned) */
    uint32_t dbau;    /* Data Base Address high */
    uint32_t rsvd;
    uint32_t dbc;     /* bits 21:0 = byte count - 1, bit 31 = Interrupt on Completion */
} __attribute__((packed)) ahci_prdt_entry_t;

_Static_assert(sizeof(ahci_prdt_entry_t) == 16, "ahci_prdt_entry_t must be 16 bytes");

/* 20-byte Register Host-to-Device FIS (Type 0x27). */
typedef struct ahci_fis_h2d
{
    uint8_t  fis_type;
    uint8_t  pmport_c; /* bit 7 = C (1 = command, 0 = control) */
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsvd[4];
} __attribute__((packed)) ahci_fis_h2d_t;

_Static_assert(sizeof(ahci_fis_h2d_t) == 20, "ahci_fis_h2d_t must be 20 bytes");

typedef struct ahci_dev
{
    mupix_drv_ctx_t    *sdk;
    uint32_t            cap;
    uint32_t            vs;
    uint32_t            port;
    uint32_t            port_base;
    uint8_t             s64a;
    uint8_t             bohc_done;

    /* DMA buffers: page 0 = CL (1K) + Received FIS (256B), page 1 = Cmd Table (4K), bounce (64K). */
    mupix_drv_dma_buf_t meta_dma;   /* 2 pages: +0x000 CL, +0x400 RFIS, +0x1000 CmdTable */
    mupix_drv_dma_buf_t bounce_dma; /* 64 KiB contiguous bounce buffer */

    uint64_t            sector_count;
    uint32_t            sector_size;
    uint8_t             lba48;
    uint8_t             has_flush;
    uint8_t             read_only;

    char                model[41];
    char                serial[21];

    uint8_t             initialized;
    uint8_t             dma_programmed;
    uint8_t             dma_quiesced_ok;
    uint8_t             faulted;
    uint8_t             use_irq;      /* 1 while IRQ-assisted waits work */
    uint8_t             irq_misses;   /* consecutive empty IRQ slices */
    uint32_t            irq_events;   /* consumed interrupts (stats) */

    uint64_t            reads_ok;
    uint64_t            writes_ok;
    uint64_t            flushes_ok;
    uint64_t            io_errors;
} ahci_dev_t;

int ahci_init(ahci_dev_t *dev, mupix_drv_ctx_t *sdk);
int ahci_read_phys(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, uint64_t data_pa);
int ahci_write_phys(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, uint64_t data_pa);
int ahci_read(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst);
int ahci_write(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, const void *src);
int ahci_flush(ahci_dev_t *dev);
void ahci_shutdown(ahci_dev_t *dev);

#endif /* MUPIX_DRV_AHCI_CORE_H */
