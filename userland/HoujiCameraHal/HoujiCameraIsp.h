/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) Adreno 750 Metal Compute ISP + CPU fallback + 3A controller. */
#ifndef HOUJI_CAMERA_ISP_H
#define HOUJI_CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "HoujiCameraClient.h"
#include "HoujiCameraTuning.h"

namespace HoujiIsp {

struct RenderOpts {
    uint32_t dstW = 1920u;
    uint32_t dstH = 1440u;
    int      rotateDeg = -1; /* -1 = use sensor default (90 rear, 270 front) */
    int      mirrorX = -1;   /* -1 = use sensor default (0 rear, 1 front) */
    bool     videoRange = false; /* false = 420f full range, true = 420v */
    bool     highQuality = false; /* true = 5x5 Malvar-He-Cutler demosaic + USM */
    bool     bt601 = false;  /* true = ITU_R_601_4, false = ITU_R_709_2 */
    bool     p3ColorSpace = false; /* true = convert sRGB CCM output to Display P3_D65 */
    float    zoom = 1.0f;
    float    shiftX = 0.0f; /* normalized sensor X offset, clamped inside crop margin */
    float    shiftY = 0.0f; /* normalized sensor Y offset, clamped inside crop margin */
};

/* Clean-room Contrast-Detection Autofocus (CDAF) hill-climbing controller for Wide AK7316 & Tele GT9764V floating macro. */
class AfController {
public:
    enum State : uint32_t {
        kDisabled = 0u,
        kLocked   = 1u,
        kCoarse   = 2u,
        kFine     = 3u,
        kManual   = 4u,
    };

    void configure(uint32_t camId, const HoujiCamCalib *calib);
    void setRoi(float x0, float y0, float x1, float y1);
    void resetRoi() { setRoi(0.30f, 0.30f, 0.70f, 0.70f); }
    void triggerSweep(bool continuous);
    void setManual(float normPos, uint32_t &outDac);
    void setLocked(bool lock);

    /* Advance AF state machine on metered frame; returns true if new VCM DAC should be written. */
    bool step(const MeterStats &ms, uint32_t &outDac, bool &justLocked);

    bool     isEnabled() const  { return state_ != kDisabled; }
    bool     isScanning() const { return state_ == kCoarse || state_ == kFine; }
    bool     isLocked() const   { return afLocked_ || state_ == kManual; }
    int      afStatus() const   { return isScanning() ? 3 : 4; } /* 3=Scanning, 4=Focused */
    uint32_t currentDac() const { return curDac_; }
    float    lensPosNorm() const;
    float    lockedSharp() const { return lockedSharp_; }
    float    lockedMinSharp() const { return minSharp_; }
    uint32_t dacInf() const { return dacInf_; }
    uint32_t dacMacro() const { return dacMacro_; }
    float    roiX0() const { return roiX0_; }
    float    roiY0() const { return roiY0_; }
    float    roiX1() const { return roiX1_; }
    float    roiY1() const { return roiY1_; }

private:
    State    state_ = kDisabled;
    uint32_t camId_ = 0u;
    uint32_t dacInf_ = 716u;
    uint32_t dacMid_ = 2000u;
    uint32_t dacMacro_ = 3640u;
    uint32_t curDac_ = 2000u;
    uint32_t bestDac_ = 2000u;
    float    bestSharp_ = 0.0f;
    float    minSharp_ = 1e9f;
    float    lockedSharp_ = 0.0f;
    float    lockedLuma_ = 0.18f;
    uint32_t sweepIdx_ = 0u;
    uint32_t sweepCount_ = 0u;
    uint32_t sweepDacs_[12] = {};
    uint32_t settleSkip_ = 0u;
    bool     sweepStarted_ = false;
    uint32_t driftFrames_ = 0u;
    uint32_t cooldownFrames_ = 0u;
    bool     continuous_ = true;
    bool     afLocked_ = false;
    float    roiX0_ = 0.30f, roiY0_ = 0.30f, roiX1_ = 0.70f, roiY1_ = 0.70f;
};

class IspPipeline {
public:
    IspPipeline();
    ~IspPipeline();

    bool init(bool preferMetal = true);
    bool isMetalActive() const { return metalOk_; }

    /* Configure sensor calibration & reset 3A + AF state when switching camera / mode */
    void configure(uint32_t camId, uint32_t baseFll, const HoujiCamCalib *calib);
    void setToneLut(uint32_t camId, const uint16_t *lut257, uint32_t count);
    bool hasToneLut(uint32_t camId) const { return camId < HOUJI_CAM_MAX_CAMS && hasToneLut_[camId]; }

    /* Meter RAW10/RAW14 frame and compute 3A + AF-ROI sharpness stats */
    bool meter(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &outStats);

    /* Run AE + Planckian AWB + CCM update; returns true if new sensor regs should be sent */
    bool step3A(const MeterStats &stats, uint32_t &outExp, uint32_t &outAgain,
                uint32_t &outDgain, uint32_t &outFll);

    /* Render RAW10/RAW14 -> NV12 directly into caller's Y and UV plane memory */
    bool renderNv12(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                    const RenderOpts &opts,
                    uint8_t *yPlane, size_t yStride,
                    uint8_t *uvPlane, size_t uvStride);

    /* Render 2..4 frame low-light Night MFNR burst -> NV12 on Adreno 750 Metal Compute */
    bool renderNv12Mfnr(const HoujiCamFrameMeta &meta, const uint8_t *const *rawFrames,
                        uint32_t frameCount, const RenderOpts &opts,
                        uint8_t *yPlane, size_t yStride,
                        uint8_t *uvPlane, size_t uvStride);

    const State3A      &state3A() const { return s3a_; }
    State3A            &state3AMut()    { return s3a_; }
    const AfController &af() const      { return af_; }
    AfController       &afMut()         { return af_; }

private:
    bool initMetal();
    bool uploadLscToMetal();
    bool uploadToneLutToMetal();
    bool meterMetal(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &outStats);
    bool meterCpu(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &outStats);
    bool renderNv12Metal(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                         const RenderOpts &opts,
                         uint8_t *yPlane, size_t yStride,
                         uint8_t *uvPlane, size_t uvStride);
    bool renderNv12Cpu(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                       const RenderOpts &opts,
                       uint8_t *yPlane, size_t yStride,
                       uint8_t *uvPlane, size_t uvStride);

    struct MetalCtx;
    MetalCtx      *mtl_ = nullptr;
    bool           metalOk_ = false;
    HoujiCamCalib  calib_ = {};
    State3A        s3a_;
    AfController   af_;
    uint8_t        gammaLut_[4096] = {};
    float          toneLuts_[HOUJI_CAM_MAX_CAMS][HOUJI_CAM_TONE_LUT_LEN] = {};
    bool           hasToneLut_[HOUJI_CAM_MAX_CAMS] = {};
    uint32_t       activeCamId_ = 0u;
};

} // namespace HoujiIsp

#endif /* HOUJI_CAMERA_ISP_H */
