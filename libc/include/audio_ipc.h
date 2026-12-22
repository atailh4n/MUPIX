// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libc/include/audio_ipc.h - Modular IPC v2 PCM Audio driver protocol
 * (MUPIX 0.8-D, interface "audio.v2").
 *
 * Published per audio controller as /services/audio.<dev_name> (e.g.
 * /services/audio.pci-00.1f.3).  Default output format is 48 kHz, 16-bit
 * signed little-endian stereo PCM (4 bytes per frame).
 */
#ifndef _AUDIO_IPC_H
#define _AUDIO_IPC_H

#include <stdint.h>

#define AUDIO_V2_IPC_PROTO      0x41554432u /* "AUD2" */
#define AUDIO_V2_SVC_PREFIX     "audio."

#define AUDIO_V2_OP_QUERY       1u
#define AUDIO_V2_OP_WRITE_PCM   2u
#define AUDIO_V2_OP_SET_VOL     3u
#define AUDIO_V2_OP_STOP        4u

#define AUDIO_V2_FLAG_RUNNING   (1u << 0)
#define AUDIO_V2_FLAG_MUTED     (1u << 1)

#define AUDIO_V2_SAMPLE_RATE    48000u
#define AUDIO_V2_CHANNELS       2u
#define AUDIO_V2_BITS           16u
#define AUDIO_V2_MAX_WRITE      (64u * 1024u)

static inline uint64_t audio_v2_pack_req0(uint32_t op, uint32_t arg)
{
    return (uint64_t)op | ((uint64_t)arg << 32);
}

static inline uint32_t audio_v2_req_op(uint64_t word0)
{
    return (uint32_t)(word0 & 0xFFFFFFFFu);
}

static inline uint32_t audio_v2_req_arg(uint64_t word0)
{
    return (uint32_t)(word0 >> 32);
}

static inline uint64_t audio_v2_pack_format(uint32_t rate, uint16_t channels,
                                            uint16_t bits)
{
    return (uint64_t)rate |
           ((uint64_t)channels << 32) |
           ((uint64_t)bits << 48);
}

static inline uint64_t audio_v2_pack_state(uint8_t codec, uint8_t dac_nid,
                                           uint8_t pin_nid, uint8_t volume,
                                           uint32_t flags)
{
    return (uint64_t)codec |
           ((uint64_t)dac_nid << 8) |
           ((uint64_t)pin_nid << 16) |
           ((uint64_t)volume << 24) |
           ((uint64_t)flags << 32);
}

static inline uint64_t audio_v2_pack_identity(uint32_t dev_id,
                                              uint32_t dev_gen,
                                              uint32_t owner_gen)
{
    return (uint64_t)(dev_id & 0xFFFFu) |
           ((uint64_t)(dev_gen & 0xFFFFu) << 16) |
           ((uint64_t)owner_gen << 32);
}

#endif /* _AUDIO_IPC_H */
