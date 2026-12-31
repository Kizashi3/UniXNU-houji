/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) Adreno 750 Metal Compute ISP + fast CPU fallback. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "HoujiCameraIsp.h"

#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Embedded precompiled Metal library (generated offline by xcrun -sdk iphoneos metal/metallib) */
extern "C" {
extern const unsigned char gHoujiCameraIspMetallib[] __attribute__((weak));
extern const unsigned int  gHoujiCameraIspMetallibLen __attribute__((weak));
}

namespace HoujiIsp {

namespace {

struct IspUniforms {
    uint32_t srcW, srcH, srcStride;
    uint32_t dstW, dstH, dstYStride, dstUvStride;
    uint32_t bayerOrder, bpp, rotateDeg, mirrorX, videoRange, highQuality, yuvMatrix, useToneLut;
    float    afRoiX0, afRoiY0, afRoiX1, afRoiY1;
    float    blcNorm, invWhite;
    float    wbR, wbG, wbB, digitalGain, zoom, sharpAmount, nrStrength;
    float    ccm[9];
    float    shiftX, shiftY;
};

struct MeterOutGpu {
    uint32_t sumR, sumG, sumB, sumLogG;
    uint32_t greySumRg, greySumBg, greyCount, totalCount;
    uint32_t sharpSum, sharpCount;
    uint32_t hist[64];
};

static inline float fetchRawCpu(const uint8_t *raw, int x, int y, uint32_t w, uint32_t h,
                                uint32_t stride, uint32_t bpp, float blcNorm, float invWhite)
{
    if (x < 0) x = 0; else if (x >= static_cast<int>(w)) x = static_cast<int>(w) - 1;
    if (y < 0) y = 0; else if (y >= static_cast<int>(h)) y = static_cast<int>(h) - 1;
    const uint8_t *row = raw + static_cast<size_t>(y) * stride;
    const uint32_t grp = static_cast<uint32_t>(x) >> 2;
    const uint32_t lane = static_cast<uint32_t>(x) & 3u;
    float v = 0.0f;
    if (bpp == 14u) {
        const uint8_t *p = row + grp * 7u;
        const uint32_t lsb24 = static_cast<uint32_t>(p[4]) |
                               (static_cast<uint32_t>(p[5]) << 8) |
                               (static_cast<uint32_t>(p[6]) << 16);
        const uint32_t raw14 = (static_cast<uint32_t>(p[lane]) << 6) | ((lsb24 >> (lane * 6u)) & 0x3fu);
        v = static_cast<float>(raw14) * (1.0f / 16383.0f);
    } else {
        const uint8_t *p = row + grp * 5u;
        const uint32_t raw10 = (static_cast<uint32_t>(p[lane]) << 2) | ((p[4] >> (lane * 2u)) & 3u);
        v = static_cast<float>(raw10) * (1.0f / 1023.0f);
    }
    const float lin = (v - blcNorm) * invWhite;
    return (lin > 0.0f) ? lin : 0.0f;
}

static inline void sampleLscCpu(const HoujiCamCalib &c, float fx, float fy,
                                uint32_t w, uint32_t h, float outG[4])
{
    const float gx = fminf(fmaxf(fx / static_cast<float>(w > 1u ? w - 1u : 1u) * 16.0f, 0.0f), 16.0f);
    const float gy = fminf(fmaxf(fy / static_cast<float>(h > 1u ? h - 1u : 1u) * 12.0f, 0.0f), 12.0f);
    const uint32_t x0 = (static_cast<uint32_t>(gx) < 15u) ? static_cast<uint32_t>(gx) : 15u;
    const uint32_t y0 = (static_cast<uint32_t>(gy) < 11u) ? static_cast<uint32_t>(gy) : 11u;
    const float tx = gx - static_cast<float>(x0);
    const float ty = gy - static_cast<float>(y0);
    for (unsigned ch = 0; ch < 4u; ++ch) {
        const float c00 = c.lscGain[ch][y0][x0];
        const float c10 = c.lscGain[ch][y0][x0 + 1u];
        const float c01 = c.lscGain[ch][y0 + 1u][x0];
        const float c11 = c.lscGain[ch][y0 + 1u][x0 + 1u];
        const float top = c00 + (c10 - c00) * tx;
        const float bot = c01 + (c11 - c01) * tx;
        outG[ch] = top + (bot - top) * ty;
    }
}

static inline void demosaicCellCpu(const uint8_t *raw, const HoujiCamCalib &c,
                                   int x, int y, uint32_t w, uint32_t h, uint32_t stride,
                                   uint32_t bpp, uint32_t bayer, float blcNorm, float invWhite,
                                   float &outR, float &outG, float &outB)
{
    int bx = x & ~1;
    int by = y & ~1;
    if (bx < 0) bx = 0; else if (bx > static_cast<int>(w) - 2) bx = static_cast<int>(w) - 2;
    if (by < 0) by = 0; else if (by > static_cast<int>(h) - 2) by = static_cast<int>(h) - 2;
    float lg[4];
    sampleLscCpu(c, static_cast<float>(bx), static_cast<float>(by), w, h, lg);
    const float p00 = fetchRawCpu(raw, bx,     by,     w, h, stride, bpp, blcNorm, invWhite);
    const float p10 = fetchRawCpu(raw, bx + 1, by,     w, h, stride, bpp, blcNorm, invWhite);
    const float p01 = fetchRawCpu(raw, bx,     by + 1, w, h, stride, bpp, blcNorm, invWhite);
    const float p11 = fetchRawCpu(raw, bx + 1, by + 1, w, h, stride, bpp, blcNorm, invWhite);

    float r, gr, gb, b;
    if (bayer == 0u)      { r = p00; gr = p10; gb = p01; b = p11; }
    else if (bayer == 1u) { gr = p00; r = p10; b = p01; gb = p11; }
    else if (bayer == 2u) { gb = p00; b = p10; r = p01; gr = p11; }
    else                  { b = p00; gb = p10; gr = p01; r = p11; }

    outR = r * lg[0];
    outG = 0.5f * (gr * lg[1] + gb * lg[2]);
    outB = b * lg[3];
}

static inline uint8_t clampU8(float v)
{
    if (v <= 0.0f) return 0u;
    if (v >= 255.0f) return 255u;
    return static_cast<uint8_t>(v + 0.5f);
}

} // namespace

struct IspPipeline::MetalCtx {
    id<MTLDevice>               dev = nil;
    id<MTLCommandQueue>         queue = nil;
    id<MTLComputePipelineState> psoMeter = nil;
    id<MTLComputePipelineState> psoNv12 = nil;
    id<MTLComputePipelineState> psoMfnr = nil;
    id<MTLBuffer>               lscBuf = nil;
    id<MTLBuffer>               toneBuf = nil;
    id<MTLBuffer>               meterBuf = nil;
    id<MTLBuffer>               rawScratch = nil;
    id<MTLBuffer>               mfnrBuf[3] = { nil, nil, nil };
    size_t                      mfnrCap[3] = { 0, 0, 0 };
    id<MTLBuffer>               yScratch = nil;
    id<MTLBuffer>               uvScratch = nil;
    size_t                      rawCap = 0;
    size_t                      yCap = 0;
    size_t                      uvCap = 0;
    const uint8_t              *rawCachePtr[8] = {};
    size_t                      rawCacheLen[8] = {};
    id<MTLBuffer>               rawCacheBuf[8] = {};
    uint32_t                    rawCacheCount = 0;

    id<MTLBuffer> wrapOrCopyRaw(const uint8_t *rawPtr, size_t bytes)
    {
        const size_t aligned = (bytes + 4095u) & ~size_t(4095u);
        if ((reinterpret_cast<uintptr_t>(rawPtr) & 4095u) == 0u) {
            /* All HoujiCamera DMA slots are mapped for full HOUJI_CAM_SLOT_BYTES (16 MiB);
             * wrap full slot once so switching Front (10 MiB) -> Rear (15.7 MiB) never churns! */
            const size_t wrapLen = (aligned <= HOUJI_CAM_SLOT_BYTES) ? HOUJI_CAM_SLOT_BYTES : aligned;
            uint32_t matchSlot = 8u;
            for (uint32_t i = 0; i < rawCacheCount; ++i) {
                if (rawCachePtr[i] == rawPtr) {
                    if (rawCacheLen[i] >= aligned && rawCacheBuf[i]) return rawCacheBuf[i];
                    matchSlot = i;
                    break;
                }
            }
            id<MTLBuffer> nc = [dev newBufferWithBytesNoCopy:const_cast<uint8_t *>(rawPtr)
                                                      length:wrapLen
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:nil];
            if (nc) {
                const uint32_t slot = (matchSlot < 8u) ? matchSlot : ((rawCacheCount < 8u) ? rawCacheCount++ : 0u);
                rawCachePtr[slot] = rawPtr;
                rawCacheLen[slot] = wrapLen;
                rawCacheBuf[slot] = nc;
                return nc;
            }
        }
        if (!rawScratch || rawCap < aligned) {
            rawScratch = [dev newBufferWithLength:aligned options:MTLResourceStorageModeShared];
            rawCap = rawScratch ? aligned : 0u;
        }
        if (!rawScratch) return nil;
        memcpy([rawScratch contents], rawPtr, bytes);
        return rawScratch;
    }
};

IspPipeline::IspPipeline()
{
    /* Precompute exact sRGB OETF 12-bit LUT for fast CPU fallback */
    for (unsigned i = 0; i < 4096u; ++i) {
        const float x = static_cast<float>(i) / 4095.0f;
        const float y = (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
        gammaLut_[i] = clampU8(y * 255.0f);
    }
    for (unsigned ch = 0; ch < 4u; ++ch)
        for (unsigned y = 0; y < HOUJI_LSC_H; ++y)
            for (unsigned x = 0; x < HOUJI_LSC_W; ++x)
                calib_.lscGain[ch][y][x] = 1.0f;
}

IspPipeline::~IspPipeline()
{
    if (mtl_) {
        delete mtl_;
        mtl_ = nullptr;
    }
}

bool IspPipeline::initMetal()
{
    if (&gHoujiCameraIspMetallib == nullptr || &gHoujiCameraIspMetallibLen == nullptr || gHoujiCameraIspMetallibLen == 0u) {
        fprintf(stderr, "HOUJI-ISP: embedded metallib missing, using CPU ISP fallback\n");
        return false;
    }

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "HOUJI-ISP: MTLCreateSystemDefaultDevice returned nil, using CPU ISP\n");
            return false;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return false;

        dispatch_data_t data = dispatch_data_create(gHoujiCameraIspMetallib, gHoujiCameraIspMetallibLen,
                                                    dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithData:data error:&err];
        if (!lib) {
            fprintf(stderr, "HOUJI-ISP: newLibraryWithData failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
            return false;
        }

        id<MTLFunction> fMeter = [lib newFunctionWithName:@"houji_isp_meter"];
        id<MTLFunction> fNv12  = [lib newFunctionWithName:@"houji_isp_demosaic_nv12"];
        id<MTLFunction> fMfnr  = [lib newFunctionWithName:@"houji_isp_mfnr_nv12"];
        if (!fMeter || !fNv12) {
            fprintf(stderr, "HOUJI-ISP: missing compute functions in metallib\n");
            return false;
        }

        id<MTLComputePipelineState> pMeter = [dev newComputePipelineStateWithFunction:fMeter error:&err];
        if (!pMeter) {
            fprintf(stderr, "HOUJI-ISP: psoMeter failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
            return false;
        }
        id<MTLComputePipelineState> pNv12 = [dev newComputePipelineStateWithFunction:fNv12 error:&err];
        if (!pNv12) {
            fprintf(stderr, "HOUJI-ISP: psoNv12 failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
            return false;
        }
        id<MTLComputePipelineState> pMfnr = fMfnr ? [dev newComputePipelineStateWithFunction:fMfnr error:&err] : nil;

        mtl_ = new MetalCtx();
        mtl_->dev      = dev;
        mtl_->queue    = q;
        mtl_->psoMeter = pMeter;
        mtl_->psoNv12  = pNv12;
        mtl_->psoMfnr  = pMfnr;
        mtl_->lscBuf   = [dev newBufferWithLength:HOUJI_LSC_W * HOUJI_LSC_H * sizeof(float) * 4u
                                          options:MTLResourceStorageModeShared];
        mtl_->toneBuf  = [dev newBufferWithLength:HOUJI_CAM_TONE_LUT_LEN * sizeof(float)
                                          options:MTLResourceStorageModeShared];
        mtl_->meterBuf = [dev newBufferWithLength:sizeof(MeterOutGpu)
                                          options:MTLResourceStorageModeShared];
        if (!mtl_->lscBuf || !mtl_->toneBuf || !mtl_->meterBuf) {
            delete mtl_;
            mtl_ = nullptr;
            return false;
        }

        fprintf(stderr, "HOUJI-ISP: Adreno 750 Metal Compute ISP ready (%s)\n", dev.name.UTF8String);
        return true;
    }
}

bool IspPipeline::init(bool preferMetal)
{
    metalOk_ = preferMetal ? initMetal() : false;
    return true;
}

bool IspPipeline::uploadLscToMetal()
{
    if (!metalOk_ || !mtl_ || !mtl_->lscBuf) return false;
    float *dst = static_cast<float *>([mtl_->lscBuf contents]);
    auto safeG = [](float g) -> float { return (g >= 0.5f && g <= 6.0f) ? g : 1.0f; };
    for (unsigned y = 0; y < HOUJI_LSC_H; ++y) {
        for (unsigned x = 0; x < HOUJI_LSC_W; ++x) {
            const size_t idx = (y * HOUJI_LSC_W + x) * 4u;
            dst[idx + 0u] = safeG(calib_.lscGain[0][y][x]);
            dst[idx + 1u] = safeG(calib_.lscGain[1][y][x]);
            dst[idx + 2u] = safeG(calib_.lscGain[2][y][x]);
            dst[idx + 3u] = safeG(calib_.lscGain[3][y][x]);
        }
    }
    return true;
}

void IspPipeline::setToneLut(uint32_t camId, const uint16_t *lut257, uint32_t count)
{
    if (camId >= HOUJI_CAM_MAX_CAMS || !lut257 || count != HOUJI_CAM_TONE_LUT_LEN) return;
    for (uint32_t i = 0; i < HOUJI_CAM_TONE_LUT_LEN; ++i) {
        toneLuts_[camId][i] = static_cast<float>(lut257[i]) * (1.0f / 65535.0f);
    }
    hasToneLut_[camId] = true;
    if (camId == activeCamId_ && metalOk_) uploadToneLutToMetal();
}

static inline float evalSmartphoneTone(float x, const float *oemLut, bool hasOem)
{
    /* Balanced smartphone tone curve: natural midtone lift without over-amplifying deep shadow noise */
    const float xc = fminf(fmaxf(x, 0.0f), 1.0f);
    const float lifted = fminf(xc * (1.0f + 0.30f * (1.0f - xc) / (xc + 0.25f)), 1.0f);
    const float srgb = (lifted <= 0.0031308f) ? (lifted * 12.92f) : (1.055f * powf(lifted, 1.0f / 2.4f) - 0.055f);
    if (!hasOem || !oemLut) return srgb;
    /* Blend 80% shadow-lifted sRGB + 20% OEM gamma15 curve evaluated on lifted input */
    const float f = lifted * 256.0f;
    const uint32_t i0 = (static_cast<uint32_t>(f) < 255u) ? static_cast<uint32_t>(f) : 255u;
    const float t = f - static_cast<float>(i0);
    const float oem = oemLut[i0] * (1.0f - t) + oemLut[i0 + 1u] * t;
    return fminf(fmaxf(0.80f * srgb + 0.20f * oem, 0.0f), 1.0f);
}

bool IspPipeline::uploadToneLutToMetal()
{
    if (!metalOk_ || !mtl_ || !mtl_->toneBuf) return false;
    float *dst = static_cast<float *>([mtl_->toneBuf contents]);
    const bool hasOem = (activeCamId_ < HOUJI_CAM_MAX_CAMS && hasToneLut_[activeCamId_]);
    const float *oemPtr = hasOem ? toneLuts_[activeCamId_] : nullptr;
    for (uint32_t i = 0; i < HOUJI_CAM_TONE_LUT_LEN; ++i) {
        dst[i] = evalSmartphoneTone(static_cast<float>(i) / 256.0f, oemPtr, hasOem);
    }
    return true;
}

void AfController::configure(uint32_t camId, const HoujiCamCalib *calib)
{
    camId_ = camId;
    afLocked_ = false;
    continuous_ = true;
    driftFrames_ = 0u;
    cooldownFrames_ = 0u;
    settleSkip_ = 0u;
    bestSharp_ = 0.0f;
    minSharp_ = 1e9f;
    lockedSharp_ = 0.0f;
    lockedLuma_ = 0.18f;
    resetRoi();

    if (camId == 0u) {
        /* Wide OVX9000 + AK7316 (12-bit DAC, unit EEPROM or M0 golden 716..2000..3640) */
        dacInf_   = (calib && calib->afInf >= 200u && calib->afInf <= 1800u) ? calib->afInf : 716u;
        dacMacro_ = (calib && calib->afMacro >= 2200u && calib->afMacro <= 4095u) ? calib->afMacro : 3640u;
        dacMid_   = (calib && calib->afMid > dacInf_ && calib->afMid < dacMacro_) ? calib->afMid : ((dacInf_ + dacMacro_) / 2u);
        curDac_   = dacMid_;
        bestDac_  = dacMid_;
        state_    = kLocked;
    } else if (camId == 3u) {
        /* Telephoto S5KJN1 + GT9764V 10cm..Inf floating macro (unit EEPROM or M0 golden 495..1331) */
        dacInf_   = (calib && calib->afInf >= 100u && calib->afInf <= 800u) ? calib->afInf : 495u;
        dacMacro_ = (calib && calib->afMacro >= 900u && calib->afMacro <= 1535u) ? calib->afMacro : 1331u;
        dacMid_   = (calib && calib->afMid > dacInf_ && calib->afMid < dacMacro_) ? calib->afMid : ((dacInf_ + dacMacro_) / 2u);
        curDac_   = dacInf_ + (dacMacro_ - dacInf_) / 4u; /* Start near far/mid */
        bestDac_  = curDac_;
        state_    = kLocked;
    } else {
        /* Front OV32B40 & UltraWide S5KJN1 are fixed-focus */
        dacInf_ = dacMid_ = dacMacro_ = curDac_ = bestDac_ = 500u;
        state_ = kDisabled;
    }
}

void AfController::setRoi(float x0, float y0, float x1, float y1)
{
    x0 = fminf(fmaxf(x0, 0.05f), 0.85f);
    y0 = fminf(fmaxf(y0, 0.05f), 0.85f);
    x1 = fminf(fmaxf(x1, x0 + 0.12f), 0.95f);
    y1 = fminf(fmaxf(y1, y0 + 0.12f), 0.95f);
    roiX0_ = x0; roiY0_ = y0; roiX1_ = x1; roiY1_ = y1;
}

float AfController::lensPosNorm() const
{
    if (state_ == kDisabled || dacMacro_ <= dacInf_) return 0.5f;
    const float span = static_cast<float>(dacMacro_ - dacInf_);
    return fminf(fmaxf(static_cast<float>(dacMacro_ - curDac_) / span, 0.0f), 1.0f);
}

void AfController::triggerSweep(bool continuous)
{
    if (state_ == kDisabled) return;
    continuous_ = continuous;
    afLocked_ = false;
    /* 9-point coarse sweep covering Infinity .. Floating Macro */
    static constexpr uint32_t kCoarseSteps = 9u;
    const uint32_t span = (dacMacro_ > dacInf_) ? (dacMacro_ - dacInf_) : 1u;
    for (uint32_t i = 0; i < kCoarseSteps; ++i) {
        sweepDacs_[i] = dacInf_ + (span * i) / (kCoarseSteps - 1u);
    }
    sweepCount_ = kCoarseSteps;
    sweepIdx_ = 0u;
    bestSharp_ = -1.0f;
    minSharp_ = 1e9f;
    bestDac_ = curDac_;
    settleSkip_ = 0u;
    sweepStarted_ = false;
    driftFrames_ = 0u;
    state_ = kCoarse;
}

void AfController::setManual(float normPos, uint32_t &outDac)
{
    if (state_ == kDisabled) { outDac = curDac_; return; }
    const float p = fminf(fmaxf(normPos, 0.0f), 1.0f);
    curDac_ = static_cast<uint32_t>(static_cast<float>(dacMacro_) - p * static_cast<float>(dacMacro_ - dacInf_) + 0.5f);
    bestDac_ = curDac_;
    state_ = kManual;
    afLocked_ = true;
    outDac = curDac_;
}

void AfController::setLocked(bool lock)
{
    if (state_ == kDisabled) return;
    afLocked_ = lock;
    if (lock && (state_ == kCoarse || state_ == kFine)) {
        curDac_ = bestDac_;
        state_ = kLocked;
    }
}

bool AfController::step(const MeterStats &ms, uint32_t &outDac, bool &justLocked)
{
    justLocked = false;
    if (state_ == kDisabled || state_ == kManual) return false;

    if (state_ == kCoarse || state_ == kFine) {
        if (!sweepStarted_) {
            /* Command first sweep position immediately; skip 2 frames for large initial jump settle */
            sweepStarted_ = true;
            curDac_ = sweepDacs_[0];
            outDac = curDac_;
            settleSkip_ = 2u;
            return true;
        }
        if (settleSkip_ > 0u) {
            settleSkip_--;
            return false;
        }
        /* Evaluate settled frame sharpness at sweepDacs_[sweepIdx_] */
        if (ms.sharpness < minSharp_) minSharp_ = ms.sharpness;
        if (ms.sharpness > bestSharp_) {
            bestSharp_ = ms.sharpness;
            bestDac_ = sweepDacs_[sweepIdx_];
        }
        sweepIdx_++;
        if (sweepIdx_ < sweepCount_) {
            curDac_ = sweepDacs_[sweepIdx_];
            outDac = curDac_;
            settleSkip_ = 1u;
            return true;
        }
        if (state_ == kCoarse) {
            /* Build 5-point fine hill-climb bracket around coarse peak */
            const uint32_t halfStep = (dacMacro_ - dacInf_) / 12u;
            const uint32_t lo = (bestDac_ > dacInf_ + halfStep) ? (bestDac_ - halfStep) : dacInf_;
            const uint32_t hi = (bestDac_ + halfStep < dacMacro_) ? (bestDac_ + halfStep) : dacMacro_;
            static constexpr uint32_t kFineSteps = 5u;
            for (uint32_t i = 0; i < kFineSteps; ++i) {
                sweepDacs_[i] = lo + ((hi - lo) * i) / (kFineSteps - 1u);
            }
            sweepCount_ = kFineSteps;
            sweepIdx_ = 0u;
            sweepStarted_ = true;
            curDac_ = sweepDacs_[0];
            outDac = curDac_;
            settleSkip_ = 1u;
            state_ = kFine;
            return true;
        }
        /* Fine phase complete -> move to optimal peak DAC and lock! */
        curDac_ = bestDac_;
        outDac = curDac_;
        lockedSharp_ = fmaxf(bestSharp_, ms.sharpness);
        lockedLuma_ = fmaxf(ms.lumaKey, 0.02f);
        driftFrames_ = 0u;
        cooldownFrames_ = 45u; /* Wait ~2.5s before CAF re-trigger */
        sweepStarted_ = false;
        state_ = kLocked;
        justLocked = true;
        return true;
    }

    /* kLocked: Continuous AF (CAF) scene-change / defocus detector */
    if (afLocked_ || !continuous_) return false;
    if (cooldownFrames_ > 0u) {
        cooldownFrames_--;
        return false;
    }
    if (ms.lumaKey < 0.045f) return false; /* Avoid shot-noise CAF hunting in very dim scenes */
    const float refS = fmaxf(lockedSharp_, 0.008f);
    const float refL = fmaxf(lockedLuma_, 0.03f);
    const bool sharpDrift = (fabsf(ms.sharpness - refS) > refS * 0.42f);
    const bool lumaDrift  = (fabsf(ms.lumaKey - refL) > refL * 0.40f);
    if (sharpDrift || lumaDrift) {
        if (++driftFrames_ >= 10u) {
            triggerSweep(true);
            sweepStarted_ = true;
            curDac_ = sweepDacs_[0];
            outDac = curDac_;
            settleSkip_ = 1u;
            return true;
        }
    } else if (driftFrames_ > 0u) {
        driftFrames_--;
    }
    return false;
}

void IspPipeline::configure(uint32_t camId, uint32_t baseFll, const HoujiCamCalib *calib)
{
    activeCamId_ = (camId < HOUJI_CAM_MAX_CAMS) ? camId : 0u;
    if (calib && calib->valid) {
        calib_ = *calib;
    } else {
        memset(&calib_, 0, sizeof(calib_));
        for (unsigned ch = 0; ch < 4u; ++ch)
            for (unsigned y = 0; y < HOUJI_LSC_H; ++y)
                for (unsigned x = 0; x < HOUJI_LSC_W; ++x)
                    calib_.lscGain[ch][y][x] = 1.0f;
    }
    s3a_.reset(camId, baseFll, calib);
    af_.configure(camId, calib);
    /* Refresh CPU fallback 12-bit gamma LUT to match smartphone tone curve */
    const bool hasOem = (activeCamId_ < HOUJI_CAM_MAX_CAMS && hasToneLut_[activeCamId_]);
    const float *oemPtr = hasOem ? toneLuts_[activeCamId_] : nullptr;
    for (unsigned i = 0; i < 4096u; ++i) {
        const float y = evalSmartphoneTone(static_cast<float>(i) / 4095.0f, oemPtr, hasOem);
        gammaLut_[i] = clampU8(y * 255.0f);
    }
    if (metalOk_) {
        uploadLscToMetal();
        uploadToneLutToMetal();
    }
}

static IspUniforms buildUniforms(const HoujiCamFrameMeta &meta, const State3A &s3a,
                                 const AfController &af, const RenderOpts &opts, bool useToneLut)
{
    const CamTuning &t = camTuning(s3a.camId);
    IspUniforms u = {};
    u.srcW        = meta.width;
    u.srcH        = meta.height;
    u.srcStride   = meta.lineBytes;
    u.dstW        = opts.dstW & ~1u;
    u.dstH        = opts.dstH & ~1u;
    (void)useToneLut;
    u.bayerOrder  = t.bayerOrder;
    u.bpp         = meta.bpp ? meta.bpp : 10u;
    u.rotateDeg   = static_cast<uint32_t>((opts.rotateDeg >= 0) ? opts.rotateDeg : t.rotateDeg);
    u.mirrorX     = (opts.mirrorX >= 0) ? static_cast<uint32_t>(opts.mirrorX) : (t.mirrorX ? 1u : 0u);
    u.videoRange  = opts.videoRange ? 1u : 0u;
    u.highQuality = opts.highQuality ? 1u : 0u;
    u.yuvMatrix   = opts.bt601 ? 0u : 1u;
    u.useToneLut  = 1u; /* Always sample calibrated smartphone toneBuf */
    u.afRoiX0     = af.roiX0();
    u.afRoiY0     = af.roiY0();
    u.afRoiX1     = af.roiX1();
    u.afRoiY1     = af.roiY1();
    u.blcNorm     = (u.bpp == 14u) ? (1024.0f / 16383.0f) : (t.blcRaw10 / 1023.0f);
    u.invWhite    = 1.0f / (1.0f - u.blcNorm);
    u.wbR         = s3a.wbR;
    u.wbG         = s3a.wbG;
    u.wbB         = s3a.wbB;
    u.digitalGain = s3a.digitalGain;
    u.zoom        = (opts.zoom >= 1.0f) ? opts.zoom : 1.0f;
    u.shiftX      = opts.shiftX;
    u.shiftY      = opts.shiftY;
    const float agX = static_cast<float>(s3a.curAgain) / static_cast<float>(t.gainUnity ? t.gainUnity : 1u);
    const float totGainX = agX * s3a.digitalGain;
    const float nrLo = (s3a.camId == 1u) ? 1.5f : 2.5f;
    const float nrHi = (s3a.camId == 1u) ? 9.0f : 14.0f;
    const float nrT = fminf(fmaxf((totGainX - nrLo) / (nrHi - nrLo), 0.0f), 1.0f);
    u.nrStrength  = nrT * nrT * (3.0f - 2.0f * nrT);
    u.sharpAmount = opts.highQuality ? (0.30f * (1.0f - 0.65f * u.nrStrength)) : 0.0f;
    if (opts.p3ColorSpace) {
        /* Exact linear sRGB (Rec.709) -> Display P3 (D65) chromaticity transform */
        static const float kSrgbToP3[9] = {
            0.822462f, 0.177538f, 0.000000f,
            0.033194f, 0.966806f, 0.000000f,
            0.017083f, 0.072397f, 0.910520f,
        };
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                u.ccm[r * 3 + c] = kSrgbToP3[r * 3 + 0] * s3a.ccm[0 * 3 + c] +
                                   kSrgbToP3[r * 3 + 1] * s3a.ccm[1 * 3 + c] +
                                   kSrgbToP3[r * 3 + 2] * s3a.ccm[2 * 3 + c];
            }
        }
    } else {
        for (int i = 0; i < 9; ++i) u.ccm[i] = s3a.ccm[i];
    }
    return u;
}

bool IspPipeline::meterMetal(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &out)
{
    @autoreleasepool {
        id<MTLBuffer> rawBuf = mtl_->wrapOrCopyRaw(rawPtr, meta.frameBytes);
        if (!rawBuf) return false;

        MeterOutGpu *mo = static_cast<MeterOutGpu *>([mtl_->meterBuf contents]);
        memset(mo, 0, sizeof(*mo));

        RenderOpts dummy = {};
        IspUniforms u = buildUniforms(meta, s3a_, af_, dummy, false);

        id<MTLCommandBuffer> cb = [mtl_->queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mtl_->psoMeter];
        [ce setBuffer:rawBuf offset:0 atIndex:0];
        [ce setBuffer:mtl_->lscBuf offset:0 atIndex:1];
        [ce setBytes:&u length:sizeof(u) atIndex:2];
        [ce setBuffer:mtl_->meterBuf offset:0 atIndex:3];
        [ce dispatchThreads:MTLSizeMake(128, 96, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) return false;

        const uint32_t tot = mo->totalCount;
        if (!tot) return false;
        memset(&out, 0, sizeof(out));
        out.meanR     = static_cast<float>(mo->sumR) / (256.0f * static_cast<float>(tot));
        out.meanG     = static_cast<float>(mo->sumG) / (256.0f * static_cast<float>(tot));
        out.meanB     = static_cast<float>(mo->sumB) / (256.0f * static_cast<float>(tot));
        out.lumaMean  = out.meanG;
        const float avgLog = static_cast<float>(mo->sumLogG) / (256.0f * static_cast<float>(tot)) - 7.0f;
        out.lumaKey   = powf(2.0f, avgLog);
        out.greyCount = mo->greyCount;
        if (mo->greyCount) {
            out.greyRg = static_cast<float>(mo->greySumRg) / (1024.0f * static_cast<float>(mo->greyCount));
            out.greyBg = static_cast<float>(mo->greySumBg) / (1024.0f * static_cast<float>(mo->greyCount));
        }
        if (mo->sharpCount) {
            out.sharpness = static_cast<float>(mo->sharpSum) / (1024.0f * static_cast<float>(mo->sharpCount));
        }
        uint32_t acc = 0u;
        const uint32_t thr = (tot * 99u) / 100u;
        out.p99 = 1.0f;
        for (unsigned b = 0; b < 64u; ++b) {
            acc += mo->hist[b];
            if (acc >= thr) { out.p99 = static_cast<float>(b + 1u) / 64.0f; break; }
        }
        return true;
    }
}

bool IspPipeline::meterCpu(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &out)
{
    memset(&out, 0, sizeof(out));
    const CamTuning &t = camTuning(s3a_.camId);
    const uint32_t bpp = meta.bpp ? meta.bpp : 10u;
    const float blcNorm = (bpp == 14u) ? (1024.0f / 16383.0f) : (t.blcRaw10 / 1023.0f);
    const float invWhite = 1.0f / (1.0f - blcNorm);

    double sumR = 0, sumG = 0, sumB = 0, sumLogG = 0, gRg = 0, gBg = 0, sharp = 0;
    uint32_t hist[64] = {};
    uint32_t tot = 0, gCnt = 0, sCnt = 0;

    constexpr uint32_t kGx = 64u, kGy = 48u;
    const float rx0 = af_.roiX0(), ry0 = af_.roiY0(), rx1 = af_.roiX1(), ry1 = af_.roiY1();
    for (uint32_t gy = 0; gy < kGy; ++gy) {
        const float ny = (static_cast<float>(gy) + 0.5f) / static_cast<float>(kGy);
        const int sy = static_cast<int>(ny * static_cast<float>(meta.height)) & ~1;
        for (uint32_t gx = 0; gx < kGx; ++gx) {
            const float nx = (static_cast<float>(gx) + 0.5f) / static_cast<float>(kGx);
            const int sx = static_cast<int>(nx * static_cast<float>(meta.width)) & ~1;
            float r, g, b;
            demosaicCellCpu(rawPtr, calib_, sx, sy, meta.width, meta.height, meta.lineBytes,
                            bpp, t.bayerOrder, blcNorm, invWhite, r, g, b);
            sumR += r; sumG += g; sumB += b;
            sumLogG += log2f(fmaxf(g, 0.008f));
            tot++;
            const float wbLuma = 0.299f * r * s3a_.wbR + 0.587f * g + 0.114f * b * s3a_.wbB;
            const uint32_t bin = (wbLuma >= 1.0f) ? 63u : static_cast<uint32_t>(fmaxf(wbLuma, 0.0f) * 63.99f);
            hist[bin]++;
            if (g > 0.03f && g < 0.85f && r > 0.015f && b > 0.015f && r < 0.88f && b < 0.88f) {
                const float rg = r / g, bg = b / g;
                if (rg > 0.15f && rg < 2.2f && bg > 0.15f && bg < 2.2f) {
                    gRg += rg; gBg += bg; gCnt++;
                }
            }
        }
    }
    if (!tot) return false;

    /* Dedicated noise-robust 2x2-averaged multi-scale Tenengrad focus metric strictly inside AF ROI.
     * Averaging 4 Green samples per macro-cell cuts high-ISO shot noise 4x while capturing both fine
     * edges (+4px) and broader defocused slopes (+8px) for clean unimodal CDAF hill-climbing. */
    if (af_.isEnabled()) {
        auto readG2x2 = [&](int x, int y) -> float {
            const int x0 = (x < 0) ? 0 : ((x > static_cast<int>(meta.width) - 4) ? (static_cast<int>(meta.width) - 4) : (x & ~1));
            const int y0 = (y < 0) ? 0 : ((y > static_cast<int>(meta.height) - 4) ? (static_cast<int>(meta.height) - 4) : (y & ~1));
            float gSum = 0.0f;
            const int offG0 = (t.bayerOrder == 0u || t.bayerOrder == 3u) ? 1 : 0;
            const int offG1 = 1 - offG0;
            for (int dy = 0; dy < 4; dy += 2) {
                for (int dx = 0; dx < 4; dx += 2) {
                    const float p0 = fetchRawCpu(rawPtr, x0 + dx + offG0, y0 + dy,     meta.width, meta.height, meta.lineBytes, bpp, blcNorm, invWhite);
                    const float p1 = fetchRawCpu(rawPtr, x0 + dx + offG1, y0 + dy + 1, meta.width, meta.height, meta.lineBytes, bpp, blcNorm, invWhite);
                    gSum += 0.5f * (p0 + p1);
                }
            }
            return gSum * 0.25f;
        };
        constexpr uint32_t kFx = 24u, kFy = 18u;
        const int xMin = static_cast<int>(rx0 * static_cast<float>(meta.width)) & ~1;
        const int yMin = static_cast<int>(ry0 * static_cast<float>(meta.height)) & ~1;
        const int xSpan = std::max(64, static_cast<int>((rx1 - rx0) * static_cast<float>(meta.width)));
        const int ySpan = std::max(64, static_cast<int>((ry1 - ry0) * static_cast<float>(meta.height)));
        double roiG = 0.0, roiGrad = 0.0;
        for (uint32_t fy = 0; fy < kFy; ++fy) {
            const int sy = (yMin + static_cast<int>(((fy + 0.5f) / static_cast<float>(kFy)) * ySpan)) & ~1;
            for (uint32_t fx = 0; fx < kFx; ++fx) {
                const int sx = (xMin + static_cast<int>(((fx + 0.5f) / static_cast<float>(kFx)) * xSpan)) & ~1;
                const float g0 = readG2x2(sx, sy);
                const float gx1 = readG2x2(sx + 4, sy);
                const float gy1 = readG2x2(sx, sy + 4);
                const float gx2 = readG2x2(sx + 8, sy);
                const float gy2 = readG2x2(sx, sy + 8);
                const float d1 = (gx1 - g0) * (gx1 - g0) + (gy1 - g0) * (gy1 - g0);
                const float d2 = (gx2 - g0) * (gx2 - g0) + (gy2 - g0) * (gy2 - g0);
                roiG += g0;
                roiGrad += d1 + 0.5f * d2;
                sCnt++;
            }
        }
        if (sCnt > 0u) {
            const double meanG = (roiG / static_cast<double>(sCnt)) + 0.03;
            sharp = (roiGrad / static_cast<double>(sCnt)) / (meanG * meanG);
        }
    }

    out.meanR     = static_cast<float>(sumR / tot);
    out.meanG     = static_cast<float>(sumG / tot);
    out.meanB     = static_cast<float>(sumB / tot);
    out.lumaMean  = out.meanG;
    out.lumaKey   = powf(2.0f, static_cast<float>(sumLogG / tot));
    out.greyCount = gCnt;
    if (gCnt) { out.greyRg = static_cast<float>(gRg / gCnt); out.greyBg = static_cast<float>(gBg / gCnt); }
    if (sCnt) { out.sharpness = static_cast<float>(sharp); }
    uint32_t acc = 0u;
    const uint32_t thr = (tot * 99u) / 100u;
    out.p99 = 1.0f;
    for (unsigned b = 0; b < 64u; ++b) {
        acc += hist[b];
        if (acc >= thr) { out.p99 = static_cast<float>(b + 1u) / 64.0f; break; }
    }
    return true;
}

bool IspPipeline::meter(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr, MeterStats &outStats)
{
    if (!rawPtr || !meta.width || !meta.height) return false;
    /* Strided 64x48 CPU metering reads ~12KB (<0.15ms on ARM64) and avoids a redundant
     * 15.7MB GPU dcache flush + synchronous command-buffer roundtrip before preview render. */
    return meterCpu(meta, rawPtr, outStats);
}

bool IspPipeline::step3A(const MeterStats &stats, uint32_t &outExp, uint32_t &outAgain,
                         uint32_t &outDgain, uint32_t &outFll)
{
    return s3a_.update(stats, outExp, outAgain, outDgain, outFll);
}

bool IspPipeline::renderNv12Metal(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                                  const RenderOpts &opts,
                                  uint8_t *yPlane, size_t yStride,
                                  uint8_t *uvPlane, size_t uvStride)
{
    @autoreleasepool {
        const uint32_t dstW = opts.dstW & ~1u;
        const uint32_t dstH = opts.dstH & ~1u;
        const size_t yBytes  = yStride * dstH;
        const size_t uvBytes = uvStride * (dstH / 2u);

        id<MTLBuffer> rawBuf = mtl_->wrapOrCopyRaw(rawPtr, meta.frameBytes);
        if (!rawBuf) return false;

        /* Reuse persistent shared Metal scratch buffers (zero per-frame MTLBuffer creation / zero VMA churn) */
        const size_t yAligned = (yBytes + 4095u) & ~size_t(4095u);
        const size_t uvAligned = (uvBytes + 4095u) & ~size_t(4095u);
        if (!mtl_->yScratch || mtl_->yCap < yAligned) {
            mtl_->yScratch = [mtl_->dev newBufferWithLength:yAligned options:MTLResourceStorageModeShared];
            mtl_->yCap = mtl_->yScratch ? yAligned : 0u;
        }
        if (!mtl_->uvScratch || mtl_->uvCap < uvAligned) {
            mtl_->uvScratch = [mtl_->dev newBufferWithLength:uvAligned options:MTLResourceStorageModeShared];
            mtl_->uvCap = mtl_->uvScratch ? uvAligned : 0u;
        }
        id<MTLBuffer> yBuf = mtl_->yScratch;
        id<MTLBuffer> uvBuf = mtl_->uvScratch;
        if (!yBuf || !uvBuf) return false;

        IspUniforms u = buildUniforms(meta, s3a_, af_, opts, hasToneLut_[activeCamId_]);
        u.dstYStride  = static_cast<uint32_t>(yStride);
        u.dstUvStride = static_cast<uint32_t>(uvStride);

        id<MTLCommandBuffer> cb = [mtl_->queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mtl_->psoNv12];
        [ce setBuffer:rawBuf offset:0 atIndex:0];
        [ce setBuffer:mtl_->lscBuf offset:0 atIndex:1];
        [ce setBytes:&u length:sizeof(u) atIndex:2];
        [ce setBuffer:yBuf offset:0 atIndex:3];
        [ce setBuffer:uvBuf offset:0 atIndex:4];
        [ce setBuffer:mtl_->toneBuf offset:0 atIndex:5];
        [ce dispatchThreadgroups:MTLSizeMake(((dstW / 2u) + 15u) / 16u, ((dstH / 2u) + 15u) / 16u, 1)
           threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) return false;

        memcpy(yPlane,  [yBuf contents],  yBytes);
        memcpy(uvPlane, [uvBuf contents], uvBytes);
        return true;
    }
}

bool IspPipeline::renderNv12Cpu(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                                const RenderOpts &opts,
                                uint8_t *yPlane, size_t yStride,
                                uint8_t *uvPlane, size_t uvStride)
{
    const IspUniforms u = buildUniforms(meta, s3a_, af_, opts, hasToneLut_[activeCamId_]);
    const uint32_t dstW = u.dstW, dstH = u.dstH;
    const float outAspect = (u.rotateDeg == 90u || u.rotateDeg == 270u)
                                ? (static_cast<float>(dstH) / static_cast<float>(dstW))
                                : (static_cast<float>(dstW) / static_cast<float>(dstH));
    const float srcAspect = static_cast<float>(u.srcW) / static_cast<float>(u.srcH);
    float cropW = static_cast<float>(u.srcW), cropH = static_cast<float>(u.srcH);
    if (srcAspect > outAspect) cropW = cropH * outAspect;
    else                       cropH = cropW / outAspect;
    cropW /= u.zoom;
    cropH /= u.zoom;
    const float maxDx = 0.5f * (static_cast<float>(u.srcW) - cropW);
    const float maxDy = 0.5f * (static_cast<float>(u.srcH) - cropH);
    const float x0 = fminf(fmaxf(maxDx + u.shiftX * static_cast<float>(u.srcW), 0.0f), 2.0f * maxDx);
    const float y0 = fminf(fmaxf(maxDy + u.shiftY * static_cast<float>(u.srcH), 0.0f), 2.0f * maxDy);

    for (uint32_t oy = 0; oy < dstH; oy += 2u) {
        uint8_t *uvRow = uvPlane + (oy >> 1) * uvStride;
        for (uint32_t ox = 0; ox < dstW; ox += 2u) {
            float cbSum = 0.0f, crSum = 0.0f;
            for (uint32_t dy = 0; dy < 2u; ++dy) {
                uint8_t *yRow = yPlane + (oy + dy) * yStride;
                const float ny = (static_cast<float>(oy + dy) + 0.5f) / static_cast<float>(dstH);
                for (uint32_t dx = 0; dx < 2u; ++dx) {
                    float nx = (static_cast<float>(ox + dx) + 0.5f) / static_cast<float>(dstW);
                    if (u.mirrorX) nx = 1.0f - nx;
                    float rx = nx, ry = ny;
                    if (u.rotateDeg == 90u)       { rx = ny;        ry = 1.0f - nx; }
                    else if (u.rotateDeg == 180u) { rx = 1.0f - nx; ry = 1.0f - ny; }
                    else if (u.rotateDeg == 270u) { rx = 1.0f - ny; ry = nx;        }

                    const int sx = static_cast<int>(x0 + rx * cropW);
                    const int sy = static_cast<int>(y0 + ry * cropH);
                    float r, g, b;
                    demosaicCellCpu(rawPtr, calib_, sx, sy, u.srcW, u.srcH, u.srcStride,
                                    u.bpp, u.bayerOrder, u.blcNorm, u.invWhite, r, g, b);
                    const float rawMax = fmaxf(r, fmaxf(g, b));
                    r *= u.wbR * u.digitalGain;
                    g *= u.wbG * u.digitalGain;
                    b *= u.wbB * u.digitalGain;

                    const float mx = fmaxf(r, fmaxf(g, b));
                    if (rawMax > 0.86f) {
                        const float t = fminf(fmaxf((rawMax - 0.86f) / 0.11f, 0.0f), 1.0f);
                        const float satT = t * t * (3.0f - 2.0f * t);
                        r = r * (1.0f - satT) + mx * satT;
                        g = g * (1.0f - satT) + mx * satT;
                        b = b * (1.0f - satT) + mx * satT;
                    }
                    if (mx > 0.82f) {
                        const float comp = 0.82f + 0.18f * tanhf((mx - 0.82f) * 2.5f);
                        const float sc = comp / mx;
                        const float d = fminf(fmaxf((mx - 0.95f) / 0.80f, 0.0f), 1.0f);
                        const float desat = (d * d * (3.0f - 2.0f * d)) * 0.75f;
                        r = (r * sc) * (1.0f - desat) + comp * desat;
                        g = (g * sc) * (1.0f - desat) + comp * desat;
                        b = (b * sc) * (1.0f - desat) + comp * desat;
                    }
                    const float cr0 = fminf(fmaxf(u.ccm[0]*r + u.ccm[1]*g + u.ccm[2]*b, 0.0f), 1.0f);
                    const float cg0 = fminf(fmaxf(u.ccm[3]*r + u.ccm[4]*g + u.ccm[5]*b, 0.0f), 1.0f);
                    const float cb0 = fminf(fmaxf(u.ccm[6]*r + u.ccm[7]*g + u.ccm[8]*b, 0.0f), 1.0f);

                    const float sr = static_cast<float>(gammaLut_[static_cast<uint32_t>(cr0 * 4095.0f)]) * (1.0f / 255.0f);
                    const float sg = static_cast<float>(gammaLut_[static_cast<uint32_t>(cg0 * 4095.0f)]) * (1.0f / 255.0f);
                    const float sb = static_cast<float>(gammaLut_[static_cast<uint32_t>(cb0 * 4095.0f)]) * (1.0f / 255.0f);

                    float yv, cbv, crv;
                    if (u.yuvMatrix == 0u) {
                        yv  =  0.299000f * sr + 0.587000f * sg + 0.114000f * sb;
                        cbv = -0.168736f * sr - 0.331264f * sg + 0.500000f * sb;
                        crv =  0.500000f * sr - 0.418688f * sg - 0.081312f * sb;
                    } else {
                        yv  =  0.212600f * sr + 0.715200f * sg + 0.072200f * sb;
                        cbv = -0.114572f * sr - 0.385428f * sg + 0.500000f * sb;
                        crv =  0.500000f * sr - 0.454153f * sg - 0.045847f * sb;
                    }
                    if (u.videoRange) {
                        yRow[ox + dx] = clampU8(16.0f + yv * 219.0f);
                        cbSum += 128.0f + cbv * 224.0f;
                        crSum += 128.0f + crv * 224.0f;
                    } else {
                        yRow[ox + dx] = clampU8(yv * 255.0f);
                        cbSum += (cbv + 0.5f) * 255.0f;
                        crSum += (crv + 0.5f) * 255.0f;
                    }
                }
            }
            uvRow[ox + 0u] = clampU8(cbSum * 0.25f);
            uvRow[ox + 1u] = clampU8(crSum * 0.25f);
        }
    }
    return true;
}

bool IspPipeline::renderNv12(const HoujiCamFrameMeta &meta, const uint8_t *rawPtr,
                             const RenderOpts &opts,
                             uint8_t *yPlane, size_t yStride,
                             uint8_t *uvPlane, size_t uvStride)
{
    if (!rawPtr || !yPlane || !uvPlane || !opts.dstW || !opts.dstH) return false;
    if (metalOk_ && renderNv12Metal(meta, rawPtr, opts, yPlane, yStride, uvPlane, uvStride)) return true;
    return renderNv12Cpu(meta, rawPtr, opts, yPlane, yStride, uvPlane, uvStride);
}

bool IspPipeline::renderNv12Mfnr(const HoujiCamFrameMeta &meta, const uint8_t *const *rawFrames,
                                 uint32_t frameCount, const RenderOpts &opts,
                                 uint8_t *yPlane, size_t yStride,
                                 uint8_t *uvPlane, size_t uvStride)
{
    if (!rawFrames || !frameCount || !rawFrames[0] || !yPlane || !uvPlane || !opts.dstW || !opts.dstH) return false;
    if (frameCount < 2u || !metalOk_ || !mtl_ || !mtl_->psoMfnr) {
        return renderNv12(meta, rawFrames[0], opts, yPlane, yStride, uvPlane, uvStride);
    }
    @autoreleasepool {
        const uint32_t nUse = (frameCount > 4u) ? 4u : frameCount;
        const uint32_t dstW = opts.dstW & ~1u;
        const uint32_t dstH = opts.dstH & ~1u;
        const size_t yBytes  = yStride * dstH;
        const size_t uvBytes = uvStride * (dstH / 2u);
        const size_t alignedRaw = (meta.frameBytes + 4095u) & ~size_t(4095u);

        id<MTLBuffer> b0 = mtl_->wrapOrCopyRaw(rawFrames[0], meta.frameBytes);
        if (!b0) return renderNv12(meta, rawFrames[0], opts, yPlane, yStride, uvPlane, uvStride);

        id<MTLBuffer> extra[3] = { b0, b0, b0 };
        for (uint32_t i = 1u; i < nUse; ++i) {
            if (!rawFrames[i]) continue;
            const uint32_t slot = i - 1u;
            if (!mtl_->mfnrBuf[slot] || mtl_->mfnrCap[slot] < alignedRaw) {
                mtl_->mfnrBuf[slot] = [mtl_->dev newBufferWithLength:alignedRaw options:MTLResourceStorageModeShared];
                mtl_->mfnrCap[slot] = mtl_->mfnrBuf[slot] ? alignedRaw : 0u;
            }
            if (mtl_->mfnrBuf[slot]) {
                memcpy([mtl_->mfnrBuf[slot] contents], rawFrames[i], meta.frameBytes);
                extra[slot] = mtl_->mfnrBuf[slot];
            }
        }

        const size_t yAligned  = (yBytes + 4095u) & ~size_t(4095u);
        const size_t uvAligned = (uvBytes + 4095u) & ~size_t(4095u);
        if (!mtl_->yScratch || mtl_->yCap < yAligned) {
            mtl_->yScratch = [mtl_->dev newBufferWithLength:yAligned options:MTLResourceStorageModeShared];
            mtl_->yCap = mtl_->yScratch ? yAligned : 0u;
        }
        if (!mtl_->uvScratch || mtl_->uvCap < uvAligned) {
            mtl_->uvScratch = [mtl_->dev newBufferWithLength:uvAligned options:MTLResourceStorageModeShared];
            mtl_->uvCap = mtl_->uvScratch ? uvAligned : 0u;
        }
        if (!mtl_->yScratch || !mtl_->uvScratch) {
            return renderNv12(meta, rawFrames[0], opts, yPlane, yStride, uvPlane, uvStride);
        }

        IspUniforms u = buildUniforms(meta, s3a_, af_, opts, hasToneLut_[activeCamId_]);
        u.highQuality = nUse;
        u.dstYStride  = static_cast<uint32_t>(yStride);
        u.dstUvStride = static_cast<uint32_t>(uvStride);

        id<MTLCommandBuffer> cb = [mtl_->queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mtl_->psoMfnr];
        [ce setBuffer:b0           offset:0 atIndex:0];
        [ce setBuffer:extra[0]     offset:0 atIndex:1];
        [ce setBuffer:extra[1]     offset:0 atIndex:2];
        [ce setBuffer:extra[2]     offset:0 atIndex:3];
        [ce setBuffer:mtl_->lscBuf offset:0 atIndex:4];
        [ce setBytes:&u length:sizeof(u) atIndex:5];
        [ce setBuffer:mtl_->yScratch  offset:0 atIndex:6];
        [ce setBuffer:mtl_->uvScratch offset:0 atIndex:7];
        [ce setBuffer:mtl_->toneBuf   offset:0 atIndex:8];
        [ce dispatchThreadgroups:MTLSizeMake(((dstW / 2u) + 15u) / 16u, ((dstH / 2u) + 15u) / 16u, 1)
           threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) {
            return renderNv12(meta, rawFrames[0], opts, yPlane, yStride, uvPlane, uvStride);
        }
        memcpy(yPlane,  [mtl_->yScratch contents],  yBytes);
        memcpy(uvPlane, [mtl_->uvScratch contents], uvBytes);
        return true;
    }
}

} // namespace HoujiIsp
