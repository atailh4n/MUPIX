// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/hda/hda_core.h - Standalone Intel High Definition Audio (HDA 1.0a)
 * userspace driver core (MUPIX 0.8-D).
 *
 * Uses strictly public Driver SDK headers (<mupix_driver.h>, <audio_ipc.h>).
 */
#ifndef _MUPIX_HDA_CORE_H
#define _MUPIX_HDA_CORE_H

#include <audio_ipc.h>
#include <mupix_driver.h>
#include <stddef.h>
#include <stdint.h>

/* Intel HDA 1.0a controller MMIO register offsets */
#define HDA_REG_GCAP        0x00u /* 16-bit Global Capabilities */
#define HDA_REG_VMIN        0x02u /* 8-bit Minor Version */
#define HDA_REG_VMAJ        0x03u /* 8-bit Major Version */
#define HDA_REG_GCTL        0x08u /* 32-bit Global Control */
#define HDA_REG_WAKEEN      0x0Cu /* 16-bit Wake Enable */
#define HDA_REG_STATESTS    0x0Eu /* 16-bit State Change Status (codecs 0..14) */
#define HDA_REG_INTCTL      0x20u /* 32-bit Interrupt Control */
#define HDA_REG_INTSTS      0x24u /* 32-bit Interrupt Status */

/* CORB registers */
#define HDA_REG_CORBLBASE   0x40u /* 32-bit */
#define HDA_REG_CORBUBASE   0x44u /* 32-bit */
#define HDA_REG_CORBWP      0x48u /* 16-bit */
#define HDA_REG_CORBRP      0x4Au /* 16-bit */
#define HDA_REG_CORBCTL     0x4Cu /* 8-bit */
#define HDA_REG_CORBSTS     0x4Du /* 8-bit */
#define HDA_REG_CORBSIZE    0x4Eu /* 8-bit */

/* RIRB registers */
#define HDA_REG_RIRBLBASE   0x50u /* 32-bit */
#define HDA_REG_RIRBUBASE   0x54u /* 32-bit */
#define HDA_REG_RIRBWP      0x58u /* 16-bit */
#define HDA_REG_RINTCNT     0x5Au /* 16-bit */
#define HDA_REG_RIRBCTL     0x5Cu /* 8-bit */
#define HDA_REG_RIRBSTS     0x5Du /* 8-bit */
#define HDA_REG_RIRBSIZE    0x5Eu /* 8-bit */

/* Stream descriptor offsets relative to stream base (0x80 + idx * 0x20) */
#define HDA_SD_CTL_LO       0x00u /* 16-bit: SRST, RUN, IE bits */
#define HDA_SD_CTL_HI       0x02u /* 8-bit:  bits [7:4] = stream tag */
#define HDA_SD_STS          0x03u /* 8-bit:  BCIS, FIFOE, DESE, FIFORDY */
#define HDA_SD_LPIB         0x04u /* 32-bit: Link Position in Buffer */
#define HDA_SD_CBL          0x08u /* 32-bit: Cyclic Buffer Length */
#define HDA_SD_LVI          0x0Cu /* 16-bit: Last Valid Index */
#define HDA_SD_FMT          0x12u /* 16-bit: Stream Format */
#define HDA_SD_BDLPL        0x18u /* 32-bit: BDL Pointer Low */
#define HDA_SD_BDLPU        0x1Cu /* 32-bit: BDL Pointer High */

/* Control bits */
#define HDA_GCTL_CRST       (1u << 0)
#define HDA_INTCTL_GIE      (1u << 31) /* Global interrupt enable */
#define HDA_INTCTL_CIE      (1u << 30) /* Controller (CORB/RIRB) IRQ enable */
#define HDA_INTSTS_GIS      (1u << 31) /* Global interrupt status */
#define HDA_INTSTS_CIS      (1u << 30) /* Controller interrupt status */
#define HDA_CORBRP_RST      (1u << 15)
#define HDA_CORBCTL_RUN     (1u << 1)
#define HDA_RIRBWP_RST      (1u << 15)
#define HDA_RIRBCTL_RINTCTL (1u << 0)
#define HDA_RIRBCTL_DMAEN   (1u << 1)
#define HDA_RIRBSTS_RINTFL  (1u << 0)
#define HDA_SD_CTL_SRST     (1u << 0)
#define HDA_SD_CTL_RUN      (1u << 1)
#define HDA_SD_STS_CLEAR    0x1Cu

/* Stream format: 48 kHz (base=0, mult=0, div=0), 16-bit (bits=001b), 2 ch (chan=1) */
#define HDA_FMT_48K_16B_2CH 0x0011u
#define HDA_STREAM_TAG      1u

/* HDA codec verbs */
#define HDA_VERB_GET_PARAM           0xF0000u
#define HDA_VERB_SET_STREAM_FMT      0x20000u
#define HDA_VERB_SET_AMP_GAIN        0x30000u
#define HDA_VERB_GET_CONN_LIST_ENTRY 0xF0200u
#define HDA_VERB_SET_CONN_SELECT     0x70100u
#define HDA_VERB_SET_POWER_STATE     0x70500u
#define HDA_VERB_SET_CONV_CHAN_STRM  0x70600u
#define HDA_VERB_SET_PIN_WIDGET_CTL  0x70700u
#define HDA_VERB_SET_EAPD_BTL        0x70C00u
#define HDA_VERB_GET_CONFIG_DEFAULT  0xF1C00u

/* GET_PARAM parameter IDs */
#define HDA_PARAM_NODE_COUNT         0x04u
#define HDA_PARAM_FN_GROUP_TYPE      0x05u
#define HDA_PARAM_AUDIO_WIDGET_CAP   0x09u
#define HDA_PARAM_PIN_CAP            0x0Cu
#define HDA_PARAM_CONN_LIST_LEN      0x0Eu
#define HDA_PARAM_OUT_AMP_CAP        0x12u

/* Audio widget types (AUDIO_WIDGET_CAP bits [23:20]) */
#define HDA_WIDGET_AUD_OUT           0x0u /* DAC */
#define HDA_WIDGET_PIN_COMPLEX       0x4u /* Pin */

/* Pin capabilities */
#define HDA_PIN_CAP_OUT              (1u << 4)
#define HDA_PIN_CAP_HP               (1u << 3)
#define HDA_PIN_CAP_EAPD             (1u << 16)

/* Cyclic PCM buffer geometry (4 x 4 KiB = 16 KiB) */
#define HDA_BDL_ENTRIES              4u
#define HDA_BDL_CHUNK_BYTES          4096u
#define HDA_PCM_BUF_BYTES            (HDA_BDL_ENTRIES * HDA_BDL_CHUNK_BYTES)

#ifndef HDA_POLL_ITERS
#define HDA_POLL_ITERS               5000000u
#endif

typedef struct __attribute__((packed)) hda_rirb_entry
{
    uint32_t resp;
    uint32_t resp_ex;
} hda_rirb_entry_t;

typedef struct __attribute__((packed)) hda_bdl_entry
{
    uint64_t addr;
    uint32_t length;
    uint32_t ioc;
} hda_bdl_entry_t;

_Static_assert(sizeof(hda_rirb_entry_t) == 8, "hda_rirb_entry_t must be 8 bytes");
_Static_assert(sizeof(hda_bdl_entry_t) == 16, "hda_bdl_entry_t must be 16 bytes");

typedef struct hda_dev
{
    mupix_drv_ctx_t    *sdk;
    mupix_drv_dma_buf_t corb_rirb_dma; /* CORB @ +0, RIRB @ +2048 */
    mupix_drv_dma_buf_t bdl_dma;       /* BDL entries @ +0 */
    mupix_drv_dma_buf_t pcm_dma;       /* Cyclic PCM ring (16 KiB) */

    uint32_t            osd_base;      /* Output Stream 0 MMIO base */
    uint16_t            corb_entries;
    uint16_t            rirb_entries;
    uint16_t            corb_wp;
    uint16_t            rirb_rp;
    uint32_t            pcm_write_pos;
    uint64_t            pcm_bytes_total;

    uint8_t             codec_addr;
    uint8_t             afg_nid;
    uint8_t             dac_nid;
    uint8_t             pin_nid;
    uint8_t             dac_amp_steps;
    uint8_t             pin_amp_steps;
    uint8_t             volume;        /* 0..100 */
    uint8_t             running;
    uint8_t             ok64;
    uint8_t             dma_programmed;
    uint8_t             dma_quiesced_ok;
    uint8_t             faulted;
    uint8_t             initialized;
    uint8_t             use_irq;      /* 1 while IRQ-assisted waits work */
    uint8_t             irq_misses;   /* consecutive empty IRQ slices */
    uint32_t            irq_events;   /* consumed interrupts (stats) */
} hda_dev_t;

int  hda_init(hda_dev_t *dev, mupix_drv_ctx_t *sdk);
int  hda_send_verb(hda_dev_t *dev, uint8_t codec, uint8_t nid,
                   uint32_t verb_payload, uint32_t *resp_out);
int  hda_write_pcm(hda_dev_t *dev, const void *pcm, size_t len);
int  hda_set_volume(hda_dev_t *dev, uint8_t vol_0_to_100);
int  hda_stop_stream(hda_dev_t *dev);
void hda_shutdown(hda_dev_t *dev);

#endif /* _MUPIX_HDA_CORE_H */
