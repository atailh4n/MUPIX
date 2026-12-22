// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/e1000/e1000_core.h - Standalone Intel 8254x (e1000) and
 * 8257x/I217/I219 (e1000e) Gigabit Ethernet userspace driver core (MUPIX 0.8-D).
 *
 * Uses strictly public Driver SDK headers (<mupix_driver.h>, <net_v2_ipc.h>).
 */
#ifndef _MUPIX_E1000_CORE_H
#define _MUPIX_E1000_CORE_H

#include <mupix_driver.h>
#include <net_v2_ipc.h>
#include <stddef.h>
#include <stdint.h>

/* Intel 8254x / e1000e MMIO register offsets */
#define E1000_REG_CTRL       0x0000u
#define E1000_REG_STATUS     0x0008u
#define E1000_REG_EERD       0x0014u
#define E1000_REG_ICR        0x00C0u
#define E1000_REG_IMS        0x00D0u
#define E1000_REG_IMC        0x00D8u
#define E1000_REG_RCTL       0x0100u
#define E1000_REG_TCTL       0x0400u
#define E1000_REG_TIPG       0x0410u
#define E1000_REG_RDBAL      0x2800u
#define E1000_REG_RDBAH      0x2804u
#define E1000_REG_RDLEN      0x2808u
#define E1000_REG_RDH        0x2810u
#define E1000_REG_RDT        0x2818u
#define E1000_REG_TDBAL      0x3800u
#define E1000_REG_TDBAH      0x3804u
#define E1000_REG_TDLEN      0x3808u
#define E1000_REG_TDH        0x3810u
#define E1000_REG_TDT        0x3818u
#define E1000_REG_MTA        0x5200u
#define E1000_REG_RAL0       0x5400u
#define E1000_REG_RAH0       0x5404u

/* CTRL bits */
#define E1000_CTRL_FD        (1u << 0)
#define E1000_CTRL_ASDE      (1u << 5)
#define E1000_CTRL_SLU       (1u << 6)
#define E1000_CTRL_RST       (1u << 26)
#define E1000_CTRL_VME       (1u << 30)

/* STATUS bits */
#define E1000_STATUS_FD         (1u << 0)
#define E1000_STATUS_LU         (1u << 1)
#define E1000_STATUS_SPEED_MASK (3u << 6)
#define E1000_STATUS_SPEED_100  (1u << 6)
#define E1000_STATUS_SPEED_1000 (2u << 6)

/* EERD bits (8254x vs 8257x/e1000e) */
#define E1000_EERD_START        (1u << 0)
#define E1000_EERD_DONE_8254X   (1u << 4)
#define E1000_EERD_ADDR_SHIFT_8254X 8u
#define E1000_EERD_DONE_E1000E  (1u << 1)
#define E1000_EERD_ADDR_SHIFT_E1000E 2u

/* RCTL bits */
#define E1000_RCTL_EN           (1u << 1)
#define E1000_RCTL_SBP          (1u << 2)
#define E1000_RCTL_UPE          (1u << 3)
#define E1000_RCTL_MPE          (1u << 4)
#define E1000_RCTL_BAM          (1u << 15)
#define E1000_RCTL_BSIZE_2048   (0u << 16)
#define E1000_RCTL_SECRC        (1u << 26)

/* TCTL bits */
#define E1000_TCTL_EN           (1u << 1)
#define E1000_TCTL_PSP          (1u << 3)
#define E1000_TCTL_CT_VAL       (0x0Fu << 4)
#define E1000_TCTL_COLD_FD      (0x40u << 12)

/* Default IEEE 802.3 copper TIPG: IPGT=10, IPGR1=8, IPGR2=6 */
#define E1000_TIPG_DEFAULT      (10u | (8u << 10) | (6u << 20))

/* RAH0 address-valid bit */
#define E1000_RAH_AV            (1u << 31)

/* Legacy RX descriptor flags */
#define E1000_RXD_STAT_DD       (1u << 0)
#define E1000_RXD_STAT_EOP      (1u << 1)

/* Legacy TX descriptor flags */
#define E1000_TXD_CMD_EOP       (1u << 0)
#define E1000_TXD_CMD_IFCS      (1u << 1)
#define E1000_TXD_CMD_RS        (1u << 3)
#define E1000_TXD_STAT_DD       (1u << 0)

/* Ring geometry */
#define E1000_NUM_RX_DESC       32u
#define E1000_NUM_TX_DESC       16u
#define E1000_DESC_BUF_SIZE     2048u
#define E1000_MTA_COUNT         128u

/* Interrupt Cause/ Mask bits (ICR / IMS / IMC) */
#define E1000_ICR_TXDW         (1u << 0)
#define E1000_ICR_TXQE         (1u << 1)
#define E1000_ICR_LSC          (1u << 2)
#define E1000_ICR_RXSEQ        (1u << 3)
#define E1000_ICR_RXDMT0       (1u << 4)
#define E1000_ICR_RXO          (1u << 6)
#define E1000_ICR_RXT0         (1u << 7)
#define E1000_ICR_MDAC         (1u << 9)
#define E1000_ICR_RXCFG        (1u << 10)
#define E1000_ICR_PHYINT       (1u << 12)
#define E1000_ICR_TXD_LOW      (1u << 15)
#define E1000_ICR_SRPD         (1u << 16)

/* RX/TX completion, link change and receive errors */
#define E1000_IRQ_MASK (E1000_ICR_TXDW | E1000_ICR_TXQE | E1000_ICR_LSC | \
                       E1000_ICR_RXSEQ | E1000_ICR_RXDMT0 | E1000_ICR_RXO | \
                       E1000_ICR_RXT0 | E1000_ICR_SRPD)

#ifndef E1000_POLL_ITERS
#define E1000_POLL_ITERS        5000000u
#endif
#ifndef E1000_TX_FAST_SPINS
#define E1000_TX_FAST_SPINS     64u
#endif
#ifndef E1000_IRQ_SLICE_MS
#define E1000_IRQ_SLICE_MS      2u
#endif
#ifndef E1000_MAX_IRQ_WAITS
#define E1000_MAX_IRQ_WAITS     2500u
#endif
#ifndef E1000_IRQ_MAX_MISSES
#define E1000_IRQ_MAX_MISSES    8u
#endif

typedef struct __attribute__((packed)) e1000_rx_desc
{
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} e1000_rx_desc_t;

typedef struct __attribute__((packed)) e1000_tx_desc
{
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
} e1000_tx_desc_t;

_Static_assert(sizeof(e1000_rx_desc_t) == 16, "e1000_rx_desc_t must be 16 bytes");
_Static_assert(sizeof(e1000_tx_desc_t) == 16, "e1000_tx_desc_t must be 16 bytes");

typedef struct e1000_dev
{
    mupix_drv_ctx_t    *sdk;
    mupix_drv_dma_buf_t rx_ring_dma;
    mupix_drv_dma_buf_t rx_bufs_dma;
    mupix_drv_dma_buf_t tx_ring_dma;
    mupix_drv_dma_buf_t tx_bufs_dma;

    uint32_t            rx_cur;
    uint32_t            tx_tail;
    uint32_t            rctl_val;
    uint8_t             mac[6];
    uint8_t             promisc;
    uint8_t             dma_programmed;
    uint8_t             dma_quiesced_ok;
    uint8_t             faulted;
    uint8_t             initialized;
    uint8_t             use_irq;      /* 1 while IRQ-assisted waits work */
    uint8_t             irq_misses;   /* consecutive empty IRQ slices */
    uint32_t            irq_events;   /* consumed interrupts (stats) */
} e1000_dev_t;

int  e1000_init(e1000_dev_t *dev, mupix_drv_ctx_t *sdk);
int  e1000_send_frame(e1000_dev_t *dev, const void *frame, size_t len);
int  e1000_recv_frame(e1000_dev_t *dev, void *buf, size_t cap, size_t *len_out);
int  e1000_set_promisc(e1000_dev_t *dev, int enable);
uint32_t e1000_query_flags(const e1000_dev_t *dev);
void e1000_shutdown(e1000_dev_t *dev);

#endif /* _MUPIX_E1000_CORE_H */
