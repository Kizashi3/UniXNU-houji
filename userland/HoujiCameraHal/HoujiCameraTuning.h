/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) per-camera Chromatix color/AWB/CCM tuning & 3A AE/AWB solver.
 * All calibration coefficients derived cleanly from M0_CAMERA_SPEC.md §3.2 & §6. */
#ifndef HOUJI_CAMERA_TUNING_H
#define HOUJI_CAMERA_TUNING_H

#include <math.h>
#include <stdint.h>
#include "HoujiCameraClient.h"

namespace HoujiIsp {

struct AwbRefPt {
    float rg;
    float bg;
    float cct;
};

struct CcmPt {
    float cct;
    float m[9]; /* row-major 3x3, row sum = 1.0 */
};

struct CamTuning {
    uint32_t camId;
    uint32_t bayerOrder;    /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
    float    blcRaw10;
    float    goldenRg;      /* Golden module AWB R/G from M0_CAMERA_SPEC.md §5 */
    float    goldenBg;      /* Golden module AWB B/G from M0_CAMERA_SPEC.md §5 */
    uint32_t gainUnity;     /* 1.0x analog gain register (256 OV, 32 S5KJN1) */
    uint32_t gainMax;       /* Max analog gain register */
    uint32_t dgainUnity;    /* 1.0x digital gain register (1024 OV, 256 S5KJN1) */
    uint32_t expMargin;     /* max exp = fll - expMargin */
    int      rotateDeg;     /* Default portrait CW rotation (90 rear, 270 front) */
    bool     mirrorX;       /* Front camera preview mirror flag */
    uint32_t refCount;
    AwbRefPt refs[7];
    uint32_t ccmCount;
    CcmPt    ccms[4];
};

static inline const CamTuning &camTuning(uint32_t camId)
{
    static const CamTuning kTbl[4] = {
        /* 0: Wide (OVX9000, Light Fusion 900, 1x 23mm, RGGB) */
        {
            0u, 0u, 64.0f, 0.5430f, 0.6279f, 256u, 16320u, 1024u, 48u, 90, false,
            7u, {
                { 0.2095f, 1.0360f, 7500.0f },
                { 0.3463f, 0.7462f, 6500.0f },
                { 0.3767f, 0.6818f, 5000.0f },
                { 0.4537f, 0.6156f, 4500.0f },
                { 0.5322f, 0.4516f, 4000.0f },
                { 0.9158f, 0.3054f, 2856.0f },
                { 1.3660f, 0.2000f, 2300.0f },
            },
            3u, {
                { 6000.0f, {  1.0824f, -0.1456f,  0.0631f,  -0.0970f, 1.1395f, -0.0425f,   0.0049f, -0.5480f, 1.5431f } },
                { 4000.0f, {  1.0687f, -0.0458f, -0.0229f,  -0.0852f, 1.1576f, -0.0724f,   0.0734f, -0.4758f, 1.4024f } },
                { 2900.0f, {  1.0845f, -0.2979f,  0.2133f,  -0.0299f, 0.9000f,  0.1299f,   0.0495f, -0.6770f, 1.6275f } },
                { 0.0f, {} },
            },
        },
        /* 1: Front (OV32B40, 32MP, BGGR) */
        {
            1u, 3u, 64.0f, 0.6143f, 0.5771f, 256u, 4080u, 1024u, 32u, 270, true,
            7u, {
                { 0.2840f, 1.0190f, 7500.0f },
                { 0.4754f, 0.7054f, 6500.0f },
                { 0.5136f, 0.6427f, 5000.0f },
                { 0.5710f, 0.5486f, 4500.0f },
                { 0.6279f, 0.4442f, 4000.0f },
                { 1.0879f, 0.2911f, 2856.0f },
                { 1.3940f, 0.2065f, 2300.0f },
            },
            2u, {
                { 5500.0f, {  1.8602f, -0.7146f, -0.1456f,  -0.2832f, 1.6600f, -0.3769f,  -0.0958f, -0.5070f, 1.6027f } },
                { 2900.0f, {  1.8290f, -0.5185f, -0.3105f,  -0.2520f, 1.4183f, -0.1663f,  -0.2032f, -0.3549f, 1.5581f } },
                { 0.0f, {} },
                { 0.0f, {} },
            },
        },
        /* 2: UltraWide (S5KJN1, 0.6x 14mm, GRBG) */
        {
            2u, 1u, 64.0f, 0.6357f, 0.6152f, 32u, 2048u, 256u, 32u, 90, false,
            7u, {
                { 0.3048f, 0.9563f, 7500.0f },
                { 0.5077f, 0.6951f, 6500.0f },
                { 0.5381f, 0.6471f, 5000.0f },
                { 0.6167f, 0.5961f, 4500.0f },
                { 0.6751f, 0.4627f, 4000.0f },
                { 1.0475f, 0.3791f, 2856.0f },
                { 1.3968f, 0.2835f, 2300.0f },
            },
            3u, {
                { 6500.0f, {  1.5600f, -0.4600f, -0.1000f,  -0.3000f, 1.5000f, -0.2000f,  -0.1200f, -0.9600f, 2.0800f } },
                { 4000.0f, {  1.5462f, -0.1462f, -0.4000f,  -0.3200f, 1.7194f, -0.3994f,  -0.1692f, -0.4800f, 1.6493f } },
                { 2900.0f, {  1.5040f, -0.2740f, -0.2300f,  -0.3000f, 1.4400f, -0.1400f,  -0.3160f, -0.8000f, 2.1160f } },
                { 0.0f, {} },
            },
        },
        /* 3: Telephoto (S5KJN1, 3.2x 75mm floating macro, GRBG) */
        {
            3u, 1u, 64.0f, 0.6885f, 0.6250f, 32u, 2048u, 256u, 32u, 90, false,
            7u, {
                { 0.4087f, 1.0242f, 7500.0f },
                { 0.5566f, 0.7625f, 6500.0f },
                { 0.5895f, 0.7043f, 5000.0f },
                { 0.6780f, 0.6408f, 4500.0f },
                { 0.7071f, 0.4909f, 4000.0f },
                { 1.1774f, 0.3994f, 2856.0f },
                { 1.4778f, 0.3006f, 2300.0f },
            },
            4u, {
                { 6500.0f, {  1.8649f, -0.4149f, -0.4499f,  -0.3499f, 1.7098f, -0.3599f,  -0.1799f, -0.7899f, 1.9698f } },
                { 5200.0f, {  1.6674f, -0.5942f, -0.0733f,  -0.2331f, 1.4103f, -0.1772f,  -0.1193f, -0.8862f, 2.0055f } },
                { 4000.0f, {  1.6999f, -0.5199f, -0.1799f,  -0.2999f, 1.3999f, -0.0999f,  -0.2049f, -0.5149f, 1.7199f } },
                { 2900.0f, {  1.4812f, -0.1404f, -0.3408f,  -0.3006f, 1.5212f, -0.2207f,  -0.3806f, -0.5208f, 1.9015f } },
            },
        },
    };
    return kTbl[(camId < 4u) ? camId : 0u];
}

/* Quantize OVX9000 analog gain per M0_CAMERA_SPEC.md §3.2 */
static inline uint32_t quantizeAnalogGain(uint32_t camId, float gain)
{
    const CamTuning &t = camTuning(camId);
    if (gain < 1.0f) gain = 1.0f;
    uint32_t reg = static_cast<uint32_t>(roundf(gain * static_cast<float>(t.gainUnity)));
    if (camId == 0u) {
        const uint32_t step = (reg < 512u) ? 16u : (reg < 1024u) ? 32u :
                              (reg < 2048u) ? 64u : (reg < 4096u) ? 128u : 256u;
        reg = (reg / step) * step;
    } else if (camId == 1u) {
        /* Exact OV32B40 analog gain step quantization (1..2x:2, 2..4x:4, 4..8x:8, 8..15.94x:16) */
        const uint32_t step = (reg < 512u) ? 2u : (reg < 1024u) ? 4u :
                              (reg < 2048u) ? 8u : 16u;
        reg = (reg / step) * step;
    }
    if (reg < t.gainUnity) reg = t.gainUnity;
    if (reg > t.gainMax) reg = t.gainMax;
    return reg;
}

static inline void interpolateCcm(const CamTuning &t, float cct, float outM[9])
{
    if (cct >= t.ccms[0].cct || t.ccmCount <= 1u) {
        for (int i = 0; i < 9; ++i) outM[i] = t.ccms[0].m[i];
        return;
    }
    const uint32_t last = t.ccmCount - 1u;
    if (cct <= t.ccms[last].cct) {
        for (int i = 0; i < 9; ++i) outM[i] = t.ccms[last].m[i];
        return;
    }
    for (uint32_t i = 0; i < last; ++i) {
        if (cct <= t.ccms[i].cct && cct >= t.ccms[i + 1u].cct) {
            const float a = (t.ccms[i].cct - cct) / (t.ccms[i].cct - t.ccms[i + 1u].cct);
            for (int k = 0; k < 9; ++k) {
                outM[k] = t.ccms[i].m[k] * (1.0f - a) + t.ccms[i + 1u].m[k] * a;
            }
            return;
        }
    }
    for (int i = 0; i < 9; ++i) outM[i] = t.ccms[0].m[i];
}

struct MeterStats {
    float    meanR, meanG, meanB; /* LSC-corrected linear [0..1] */
    float    lumaMean;            /* Average linear G [0..1] */
    float    lumaKey;             /* Geometric/log-key luminance [0..1] */
    float    p99;                 /* 99th percentile highlight level [0..1] */
    float    greyRg, greyBg;      /* Measured grey-world R/G and B/G */
    uint32_t greyCount;
    float    sharpness;           /* Center ROI edge energy for CDAF */
};

struct State3A {
    uint32_t camId = 0;
    uint32_t baseFll = 2776;
    uint32_t curExp = 1200;
    uint32_t curAgain = 256;
    uint32_t curFll = 2776;
    uint32_t aeSkipFrames = 0;
    uint32_t frameIdx = 0;

    float    wbR = 1.85f;
    float    wbG = 1.00f;
    float    wbB = 1.60f;
    float    cct = 5000.0f;
    float    ccm[9] = { 1,0,0, 0,1,0, 0,0,1 };
    float    digitalGain = 1.0f;
    float    evBias = 1.0f;
    float    unitScaleRg = 1.0f;
    float    unitScaleBg = 1.0f;

    void reset(uint32_t cid, uint32_t fll, const HoujiCamCalib *calib)
    {
        camId = cid;
        const CamTuning &t = camTuning(cid);
        baseFll = fll ? fll : 2776u;
        if (cid == 0u) baseFll &= ~1u;
        uint32_t maxExpInit = (baseFll > t.expMargin) ? (baseFll - t.expMargin) : 64u;
        if (cid == 0u) maxExpInit &= ~1u;
        curFll = baseFll;
        curExp = maxExpInit;
        curAgain = quantizeAnalogGain(cid, 2.0f);
        aeSkipFrames = 0;
        frameIdx = 0;
        digitalGain = 1.0f;
        evBias = 1.0f;

        /* Anchor Planckian locus D50 (refs[2]) directly to factory-calibrated 5100K EEPROM (or golden). */
        const float anchorRg = (calib && calib->valid && calib->awbRg > 0.25f && calib->awbRg < 1.20f)
                                   ? calib->awbRg : t.goldenRg;
        const float anchorBg = (calib && calib->valid && calib->awbBg > 0.25f && calib->awbBg < 1.20f)
                                   ? calib->awbBg : t.goldenBg;
        unitScaleRg = anchorRg / fmaxf(t.refs[2].rg, 0.15f);
        unitScaleBg = anchorBg / fmaxf(t.refs[2].bg, 0.15f);

        wbR = fminf(fmaxf(1.0f / fmaxf(anchorRg, 0.20f), 0.90f), 3.00f);
        wbG = 1.0f;
        wbB = fminf(fmaxf(1.0f / fmaxf(anchorBg, 0.20f), 0.90f), 3.00f);
        cct = 5000.0f;
        interpolateCcm(t, cct, ccm);
    }

    /* Update AWB + CCM and compute next sensor exposure/gain (returns true if sensor regs changed) */
    bool update(const MeterStats &st, uint32_t &outExp, uint32_t &outAgain, uint32_t &outDgain, uint32_t &outFll)
    {
        const CamTuning &t = camTuning(camId);
        frameIdx++;

        /* --- 1. AWB projected onto EEPROM-anchored Planckian locus --- */
        if (st.greyCount >= 32u && st.greyRg > 0.15f && st.greyBg > 0.15f) {
            const float mRg = st.greyRg / unitScaleRg;
            const float mBg = st.greyBg / unitScaleBg;

            float bestDist = 1e9f;
            float projRg = mRg, projBg = mBg, projCct = 5000.0f;
            for (uint32_t i = 0; i + 1u < t.refCount; ++i) {
                const float x0 = t.refs[i].rg,     y0 = t.refs[i].bg;
                const float x1 = t.refs[i + 1u].rg, y1 = t.refs[i + 1u].bg;
                const float dx = x1 - x0, dy = y1 - y0;
                const float len2 = dx * dx + dy * dy + 1e-6f;
                float u = ((mRg - x0) * dx + (mBg - y0) * dy) / len2;
                if (u < 0.0f) u = 0.0f;
                if (u > 1.0f) u = 1.0f;
                const float px = x0 + u * dx;
                const float py = y0 + u * dy;
                const float d = (mRg - px) * (mRg - px) + (mBg - py) * (mBg - py);
                if (d < bestDist) {
                    bestDist = d;
                    projRg = px;
                    projBg = py;
                    projCct = t.refs[i].cct + u * (t.refs[i + 1u].cct - t.refs[i].cct);
                }
            }
            /* Blend 50% anchored Planckian locus + 50% measured grey-world for crisp indoor & daylight neutral */
            const float tgtRg = (0.50f * projRg + 0.50f * mRg) * unitScaleRg;
            const float tgtBg = (0.50f * projBg + 0.50f * mBg) * unitScaleBg;
            const float tgtWbR = fminf(fmaxf(1.0f / fmaxf(tgtRg, 0.20f), 0.85f), 3.20f);
            const float tgtWbB = fminf(fmaxf(1.0f / fmaxf(tgtBg, 0.20f), 0.85f), 3.20f);
            const float alpha = (frameIdx <= 6u) ? 0.55f : 0.20f;
            wbR = wbR * (1.0f - alpha) + tgtWbR * alpha;
            wbB = wbB * (1.0f - alpha) + tgtWbB * alpha;
            cct = cct * (1.0f - alpha) + projCct * alpha;
            interpolateCcm(t, cct, ccm);
        }

        /* --- 2. Auto-Exposure targeting bright smartphone middle-grey while locking 30fps preview --- */
        if (aeSkipFrames > 0u) {
            aeSkipFrames--;
            return false;
        }

        const float targetLuma = 0.20f * evBias; /* Linear 20% target -> ~52% sRGB after smartphone tone curve */
        const float rawMeas = fmaxf(0.55f * st.lumaMean + 0.45f * st.lumaKey, 0.002f);
        /* MeterStats is measured on pre-digitalGain RAW; account for digitalGain so AE never runs away! */
        const float effMeas = rawMeas * digitalGain;
        float ratio = targetLuma / fmaxf(effMeas, 0.002f);
        /* Gentle highlight protection: avoid clipping bright highlights while keeping indoor faces natural */
        const float effP99 = st.p99 * digitalGain;
        if (effP99 > 0.96f && effMeas > 0.14f && ratio > 1.0f) {
            ratio = 1.0f;
        } else if (effP99 > 0.99f && effMeas > 0.22f) {
            ratio = fminf(ratio, 0.88f);
        }
        if (ratio > 0.94f && ratio < 1.06f) {
            return false;
        }
        const float damp = (frameIdx <= 6u) ? 0.80f : 0.45f;
        const float maxStep = (frameIdx <= 6u) ? 6.0f : 3.5f;
        const float minStep = (frameIdx <= 6u) ? 0.16f : 0.28f;
        const float stepRatio = powf(fminf(fmaxf(ratio, minStep), maxStep), damp);

        const float curGain = static_cast<float>(curAgain) / static_cast<float>(t.gainUnity);
        const float curEV = static_cast<float>(curExp) * curGain * digitalGain;
        const float newEV = curEV * stepRatio;

        uint32_t maxExpNormal = (baseFll > t.expMargin) ? (baseFll - t.expMargin) : 64u;
        uint32_t maxExpLowLight = (maxExpNormal * 5u) / 4u; /* Keep >=24fps even in extreme dark */
        if (camId == 0u) {
            maxExpNormal &= ~1u;
            maxExpLowLight &= ~1u;
        }
        const float maxAgain = static_cast<float>(t.gainMax) / static_cast<float>(t.gainUnity);
        const float gain30FpsCap = fminf(16.0f, maxAgain);
        /* Cap digitalGain at 2.0x on 0.7um Front OV32B40 (3.0x Rear) to prevent low-light noise blow-up */
        const float maxDig = (camId == 1u) ? 2.0f : 3.0f;

        /* Priority: 1) shutter up to 1/30s (baseFll) @ 1x -> 2) analog gain up to 16x @ 30fps ->
         * 3) gentle 1/24s shutter -> 4) analog gain to max -> 5) ISP digital gain up to maxDig */
        uint32_t nExp = 8u, nFll = baseFll;
        float nGain = 1.0f, nDig = 1.0f;

        if (newEV <= static_cast<float>(maxExpNormal)) {
            nExp = static_cast<uint32_t>(fmaxf(roundf(newEV), 8.0f));
            nGain = 1.0f;
        } else if (newEV <= static_cast<float>(maxExpNormal) * gain30FpsCap) {
            nExp = maxExpNormal;
            nGain = newEV / static_cast<float>(nExp);
        } else if (newEV <= static_cast<float>(maxExpLowLight) * gain30FpsCap) {
            nGain = gain30FpsCap;
            nExp = static_cast<uint32_t>(roundf(newEV / nGain));
            if (nExp > maxExpLowLight) nExp = maxExpLowLight;
            nFll = nExp + t.expMargin;
        } else {
            nExp = maxExpLowLight;
            nFll = nExp + t.expMargin;
            nGain = newEV / static_cast<float>(nExp);
            if (nGain > maxAgain) {
                nDig = fminf(nGain / maxAgain, maxDig);
                nGain = maxAgain;
            }
        }
        if (camId == 0u) {
            nExp = (nExp >= 4u) ? (nExp & ~1u) : 4u;
            nFll = (nFll + 1u) & ~1u;
            if (nFll < nExp + t.expMargin) nFll = (nExp + t.expMargin + 1u) & ~1u;
        } else if (nFll < nExp + t.expMargin) {
            nFll = nExp + t.expMargin;
        }

        const uint32_t nAgainReg = quantizeAnalogGain(camId, nGain);
        if (nExp == curExp && nAgainReg == curAgain && nFll == curFll) {
            digitalGain = nDig;
            return false;
        }

        curExp = nExp;
        curAgain = nAgainReg;
        curFll = nFll;
        digitalGain = nDig;
        aeSkipFrames = 1u; /* 1-frame settle guard for snappy 30fps AE tracking */

        outExp = curExp;
        outAgain = curAgain;
        outDgain = t.dgainUnity;
        outFll = curFll;
        return true;
    }
};

} // namespace HoujiIsp

#endif /* HOUJI_CAMERA_TUNING_H */
