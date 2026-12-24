/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AudioReach APM graph & PRM commands for Xiaomi 14 (houji, SM8650) speakers (MI2S) and mic (CODEC_DMA_TX3). */
#ifndef HOUJI_AUDIOREACH_H
#define HOUJI_AUDIOREACH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define AR_APM_IID            1u
#define AR_PRM_IID            2u
#define AR_OP_GRAPH_OPEN      0x01001000u
#define AR_OP_GRAPH_PREPARE   0x01001001u
#define AR_OP_GRAPH_START     0x01001002u
#define AR_OP_GRAPH_STOP      0x01001003u
#define AR_OP_GRAPH_CLOSE     0x01001004u
#define AR_OP_SET_CFG         0x01001006u
#define AR_OP_MEM_MAP         0x0100100Cu
#define AR_OP_MEM_UNMAP       0x0100100Du
#define AR_OP_PRM_REQUEST     0x0100100Fu
#define AR_OP_PRM_RELEASE     0x01001010u
#define AR_OP_MEM_MAP_DONE    0x02001001u
#define AR_OP_PRM_REQ_DONE    0x02001002u
#define AR_OP_PRM_REL_DONE    0x02001003u
#define AR_OP_WRITE           0x0400100Au
#define AR_OP_WRITE_DONE      0x05001004u
#define AR_OP_READ            0x0400100Bu
#define AR_OP_READ_DONE       0x05001005u

#define AR_MOD_WR_SHMEM       0x07001000u
#define AR_MOD_RD_SHMEM       0x07001001u
#define AR_MOD_PCM_CNV        0x07001003u
#define AR_MOD_PCM_ENC        0x07001004u
#define AR_MOD_PCM_DEC        0x07001005u
#define AR_MOD_I2S_SINK       0x0700100Au
#define AR_MOD_CODEC_DMA_SRC  0x07001024u

#define AR_SG_PLAY            0x4001u
#define AR_SG_CAPTURE         0x4003u
#define AR_SG_SPEAKER         0x4005u
#define AR_SG_MIC             0x4007u
#define AR_IID_PLAY_SHMEM     0x6001u
#define AR_IID_PLAY_DEC       0x6002u
#define AR_IID_PLAY_CNV       0x6003u
#define AR_IID_SPEAKER_I2S    0x6051u
#define AR_IID_MIC_DMA        0x6070u
#define AR_IID_CAP_CNV        0x6022u
#define AR_IID_CAP_ENC        0x6023u
#define AR_IID_CAP_SHMEM      0x6024u

#define AR_CLK_TX_CORE_MCLK   0x30cu
#define AR_CLK_VA_CORE_MCLK   0x307u
#define AR_HW_MACRO           1u
#define AR_HW_DCODEC          2u

typedef struct {
    uint32_t rate;
    uint16_t bits;
    uint16_t channels;
} ArFormat;

enum {
    ArBad = -1,
    ArUnknown = 0,
    ArBasicResult = 1,
    ArFrameworkState = 2,
    ArMapped = 3,
    ArWriteDone = 4,
    ArReadDone = 5,
    ArPrmDone = 6,
};

typedef struct {
    uint32_t opcode, token, src_port;
    uint32_t result_opcode, status, handle, data_bytes, offset;
    uint64_t address;
} ArAnswer;

uint32_t ar_open_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_config_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const ArFormat *f);
uint32_t ar_open_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_config_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const ArFormat *f);
uint32_t ar_config_playback_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const ArFormat *f);
uint32_t ar_open_mic_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_config_mic_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const ArFormat *f, uint32_t channel_mask);
uint32_t ar_open_capture_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_config_capture_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const ArFormat *f);
uint32_t ar_graph_command(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t opcode, uint32_t sg);
uint32_t ar_map(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t bytes);
uint32_t ar_unmap(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t handle);
uint32_t ar_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t ar_read(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t ar_prm_clock_attr(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t clock_id, uint32_t hz, uint32_t attribute);
uint32_t ar_prm_vote(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t block, int enable);
int      ar_parse(const uint8_t *in, uint32_t length, ArAnswer *a);

#ifdef __cplusplus
}
#endif
#endif
