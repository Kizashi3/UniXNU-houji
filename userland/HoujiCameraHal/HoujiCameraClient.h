/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room userland IOKit client for Xiaomi 14 (houji / SM8650) Dual-IFE HoujiCamera & HoujiTorch IOServices. */
#ifndef HOUJI_CAMERA_CLIENT_H
#define HOUJI_CAMERA_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "HoujiCameraUapi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOUJI_LSC_W 17u
#define HOUJI_LSC_H 13u

typedef struct HoujiCamCalib {
    bool     valid;
    uint8_t  vendorId;
    float    awbRg;      /* Unit EEPROM R/G ratio (e.g. 0.543) */
    float    awbBg;      /* Unit EEPROM B/G ratio (e.g. 0.628) */
    float    awbGbGr;    /* Unit EEPROM Gb/Gr ratio (~1.000) */
    uint16_t afMacro;
    uint16_t afMid;
    uint16_t afInf;
    /* Normalized bilinear LSC gain grids [ch: 0=R, 1=Gr, 2=Gb, 3=B][y:0..12][x:0..16], center = 1.0 */
    float    lscGain[4][HOUJI_LSC_H][HOUJI_LSC_W];
} HoujiCamCalib;

typedef struct HoujiCamClient HoujiCamClient;

HoujiCamClient *houji_cam_open(void);
void            houji_cam_close(HoujiCamClient *cli);
bool            houji_cam_get_caps(HoujiCamClient *cli, HoujiCamCaps *outCaps);
const uint8_t  *houji_cam_slot_ptr(const HoujiCamClient *cli, uint32_t slotIdx, size_t *outBytes);
bool            houji_cam_read_calib(HoujiCamClient *cli, uint32_t camId, HoujiCamCalib *outCalib);
bool            houji_cam_get_tone_lut(HoujiCamClient *cli, uint32_t camId, HoujiCamToneLut *outLut);

/* Dual-IFE pipe-addressed APIs (pipeIdx: 0=IFE-Lite0 slots 0..2, 1=IFE-Lite1 slots 3..5) */
bool            houji_cam_start_pipe(HoujiCamClient *cli, uint32_t camId, uint32_t modeSlot, uint32_t pipeIdx,
                                     uint32_t *outW, uint32_t *outH, uint32_t *outLineB, uint32_t *outFrameB);
void            houji_cam_park_pipe(HoujiCamClient *cli, uint32_t pipeIdx);
void            houji_cam_stop_pipe(HoujiCamClient *cli, uint32_t pipeIdx); /* 0xff = stop all pipes + idle=0mW */
void            houji_cam_abort_wait_pipe(HoujiCamClient *cli, uint32_t pipeIdx);
bool            houji_cam_acquire_pipe(HoujiCamClient *cli, uint32_t timeoutMs, uint32_t pipeIdx, HoujiCamFrameMeta *outMeta);
bool            houji_cam_set_exposure_pipe(HoujiCamClient *cli, uint32_t expLines, uint32_t againReg,
                                            uint32_t dgainReg, uint32_t fll, uint32_t pipeIdx);
bool            houji_cam_set_focus_pipe(HoujiCamClient *cli, uint32_t dac, uint32_t pipeIdx);

/* Single-pipe compatibility wrappers (Pipe 0 / all pipes on stop/abort) */
bool            houji_cam_start(HoujiCamClient *cli, uint32_t camId, uint32_t modeSlot,
                                uint32_t *outW, uint32_t *outH, uint32_t *outLineB, uint32_t *outFrameB);
void            houji_cam_stop(HoujiCamClient *cli);
void            houji_cam_abort_wait(HoujiCamClient *cli);
bool            houji_cam_acquire(HoujiCamClient *cli, uint32_t timeoutMs, HoujiCamFrameMeta *outMeta);
bool            houji_cam_set_exposure(HoujiCamClient *cli, uint32_t expLines, uint32_t againReg,
                                       uint32_t dgainReg, uint32_t fll);
bool            houji_cam_set_focus(HoujiCamClient *cli, uint32_t dac);

/* PM8550 rear dual-LED torch/flash via HoujiTorch IOService (0..1000 permille, hard-clamped <= 100mA/ch in kernel) */
bool            houji_torch_set_permille(uint32_t permille);
uint32_t        houji_torch_get_permille(void);

#ifdef __cplusplus
}
#endif

#endif /* HOUJI_CAMERA_CLIENT_H */
