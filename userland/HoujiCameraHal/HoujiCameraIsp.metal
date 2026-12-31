/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) Adreno 750 Metal Compute Real-Time ISP.
 * Executes MIPI RAW10/RAW14 unpack -> BLC -> 17x13x4 unit EEPROM bilinear LSC ->
 * edge-directed Malvar-He-Cutler 5x5 demosaic -> Planckian AWB -> Chromatix 3x3 CCM ->
 * filmic shoulder + sRGB/P3 tone curve -> chroma suppression + USM -> direct NV12 IOSurface output. */
#include <metal_stdlib>
using namespace metal;

struct HoujiIspUniforms {
    uint   srcW;
    uint   srcH;
    uint   srcStride;    /* bytes per RAW row */
    uint   dstW;         /* even output width */
    uint   dstH;         /* even output height */
    uint   dstYStride;   /* bytes per Y row (used when writing buffer) */
    uint   dstUvStride;  /* bytes per UV row */
    uint   bayerOrder;   /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
    uint   bpp;          /* 10 or 14 */
    uint   rotateDeg;    /* 0, 90, 180, 270 CW */
    uint   mirrorX;      /* 0 or 1 */
    uint   videoRange;   /* 0=420f full range, 1=420v video range */
    uint   highQuality;  /* 0=fast 2x2 preview, 1=5x5 Malvar-He-Cutler */
    uint   yuvMatrix;    /* 0=BT.601 (ITU_R_601_4), 1=BT.709 (ITU_R_709_2) */
    uint   useToneLut;   /* 1=sample 257-pt offline gamma15_ipe_v2 tone LUT, 0=sRGB OETF */
    float  afRoiX0;      /* normalized [0..1] AF metering ROI */
    float  afRoiY0;
    float  afRoiX1;
    float  afRoiY1;
    float  blcNorm;      /* 64/1023 or 1024/16383 */
    float  invWhite;     /* 1/(1 - blcNorm) */
    float  wbR;
    float  wbG;
    float  wbB;
    float  digitalGain;
    float  zoom;         /* >= 1.0 crop zoom */
    float  sharpAmount;  /* 0.0..0.45 unsharp mask strength */
    float  nrStrength;   /* 0.0..1.0 gain-adaptive bilateral NR strength */
    float  ccm00, ccm01, ccm02;
    float  ccm10, ccm11, ccm12;
    float  ccm20, ccm21, ccm22;
    float  shiftX;
    float  shiftY;
};

struct HoujiMeterOut {
    atomic_uint sumR;        /* fixed-point * 256 */
    atomic_uint sumG;
    atomic_uint sumB;
    atomic_uint sumLogG;     /* sum of (log2(G + 0.01) + 7.0) * 256 */
    atomic_uint greySumRg;   /* fixed-point * 1024 */
    atomic_uint greySumBg;
    atomic_uint greyCount;
    atomic_uint totalCount;
    atomic_uint sharpSum;    /* center-ROI gradient energy */
    atomic_uint sharpCount;
    atomic_uint hist[64];    /* max(R,G,B) 64-bin highlight histogram */
};

/* Unpack a single MIPI RAW10 pixel at (x, y) normalized to [0..1] */
inline float fetchRaw(device const uchar *raw, int x, int y, constant HoujiIspUniforms &u)
{
    const int cx = clamp(x, 0, int(u.srcW) - 1);
    const int cy = clamp(y, 0, int(u.srcH) - 1);
    const uint rowOff = uint(cy) * u.srcStride;
    if (u.bpp == 14u) {
        /* MIPI RAW14: 4 pixels in 7 bytes (p0..p3 MSB bytes, then 3 packed 6-bit LSB bytes) */
        const uint grp = uint(cx) >> 2;
        const uint lane = uint(cx) & 3u;
        const uint base = rowOff + grp * 7u;
        const uint msb = uint(raw[base + lane]);
        const uint lsb24 = uint(raw[base + 4u]) | (uint(raw[base + 5u]) << 8) | (uint(raw[base + 6u]) << 16);
        const uint lsb = (lsb24 >> (lane * 6u)) & 0x3fu;
        const float v = float((msb << 6) | lsb) * (1.0f / 16383.0f);
        return max(0.0f, (v - u.blcNorm) * u.invWhite);
    }
    /* MIPI RAW10: 4 pixels in 5 bytes */
    const uint grp = uint(cx) >> 2;
    const uint lane = uint(cx) & 3u;
    const uint base = rowOff + grp * 5u;
    const uint msb = uint(raw[base + lane]);
    const uint lsb = (uint(raw[base + 4u]) >> (lane * 2u)) & 3u;
    const float v = float((msb << 2) | lsb) * (1.0f / 1023.0f);
    return max(0.0f, (v - u.blcNorm) * u.invWhite);
}

/* Bilinear sample of 17x13x4 EEPROM LSC gain table: float4(R, Gr, Gb, B) */
inline float4 sampleLsc(device const float4 *lsc, float fx, float fy, constant HoujiIspUniforms &u)
{
    const float gx = clamp(fx / float(max(u.srcW - 1u, 1u)) * 16.0f, 0.0f, 16.0f);
    const float gy = clamp(fy / float(max(u.srcH - 1u, 1u)) * 12.0f, 0.0f, 12.0f);
    const uint x0 = min(uint(gx), 15u);
    const uint y0 = min(uint(gy), 11u);
    const float tx = gx - float(x0);
    const float ty = gy - float(y0);
    const float4 c00 = lsc[y0 * 17u + x0];
    const float4 c10 = lsc[y0 * 17u + x0 + 1u];
    const float4 c01 = lsc[(y0 + 1u) * 17u + x0];
    const float4 c11 = lsc[(y0 + 1u) * 17u + x0 + 1u];
    return mix(mix(c00, c10, tx), mix(c01, c11, tx), ty);
}

/* Determine color channel (0=R, 1=Gr, 2=Gb, 3=B) at sensor pixel (x, y) */
inline uint bayerChan(uint x, uint y, uint order)
{
    const uint q = ((y & 1u) << 1) | (x & 1u);
    /* 0=RGGB: [R,Gr,Gb,B], 1=GRBG: [Gr,R,B,Gb], 2=GBRG: [Gb,B,R,Gr], 3=BGGR: [B,Gb,Gr,R] */
    constexpr uchar kMap[4][4] = {
        { 0, 1, 2, 3 },
        { 1, 0, 3, 2 },
        { 2, 3, 0, 1 },
        { 3, 2, 1, 0 },
    };
    return uint(kMap[order & 3u][q]);
}

/* Fetch LSC-corrected single Bayer sample */
inline float fetchLsc(device const uchar *raw, device const float4 *lsc,
                      int x, int y, constant HoujiIspUniforms &u)
{
    const float v = fetchRaw(raw, x, y, u);
    const float4 g = sampleLsc(lsc, float(x), float(y), u);
    const uint ch = bayerChan(uint(max(x, 0)), uint(max(y, 0)), u.bayerOrder);
    return v * ((ch == 0u) ? g.x : (ch == 1u) ? g.y : (ch == 2u) ? g.z : g.w);
}

/* Malvar-He-Cutler 5x5 high-quality edge-directed demosaic at integer sensor pixel (x, y) */
inline float3 demosaicMalvar(device const uchar *raw, device const float4 *lsc,
                             int x, int y, constant HoujiIspUniforms &u)
{
    const float c = fetchLsc(raw, lsc, x, y, u);
    const uint ch = bayerChan(uint(x), uint(y), u.bayerOrder);

    const float n1 = fetchLsc(raw, lsc, x, y - 1, u);
    const float s1 = fetchLsc(raw, lsc, x, y + 1, u);
    const float w1 = fetchLsc(raw, lsc, x - 1, y, u);
    const float e1 = fetchLsc(raw, lsc, x + 1, y, u);

    const float nw = fetchLsc(raw, lsc, x - 1, y - 1, u);
    const float ne = fetchLsc(raw, lsc, x + 1, y - 1, u);
    const float sw = fetchLsc(raw, lsc, x - 1, y + 1, u);
    const float se = fetchLsc(raw, lsc, x + 1, y + 1, u);

    const float n2 = fetchLsc(raw, lsc, x, y - 2, u);
    const float s2 = fetchLsc(raw, lsc, x, y + 2, u);
    const float w2 = fetchLsc(raw, lsc, x - 2, y, u);
    const float e2 = fetchLsc(raw, lsc, x + 2, y, u);

    float r, g, b;
    if (ch == 0u || ch == 3u) {
        /* R or B site */
        const float gVal = (4.0f * c + 2.0f * (n1 + s1 + w1 + e1) - (n2 + s2 + w2 + e2)) * 0.125f;
        const float opp  = (6.0f * c + 2.0f * (nw + ne + sw + se) - 1.5f * (n2 + s2 + w2 + e2)) * 0.125f;
        if (ch == 0u) { r = c; g = gVal; b = opp; }
        else          { b = c; g = gVal; r = opp; }
    } else {
        /* Gr (ch=1: R left/right, B up/down) or Gb (ch=2: B left/right, R up/down) */
        const float horiz = (5.0f * c + 4.0f * (w1 + e1) - (w2 + e2 + nw + ne + sw + se) + 0.5f * (n2 + s2)) * 0.125f;
        const float vert  = (5.0f * c + 4.0f * (n1 + s1) - (n2 + s2 + nw + ne + sw + se) + 0.5f * (w2 + e2)) * 0.125f;
        g = c;
        if (ch == 1u) { r = horiz; b = vert; }
        else          { b = horiz; r = vert; }
    }
    return max(float3(r, g, b), float3(0.0f));
}

/* Coalesced 2-pixel MIPI RAW10 pair fetch at even x (reads same 5-byte packet once -> 2x fewer global loads) */
inline float2 fetchRawPair(device const uchar *raw, int bx, int cy, constant HoujiIspUniforms &u)
{
    if (u.bpp == 14u) {
        return float2(fetchRaw(raw, bx, cy, u), fetchRaw(raw, bx + 1, cy, u));
    }
    const uint ux = uint(bx);
    const uint base = uint(cy) * u.srcStride + (ux >> 2) * 5u;
    const uint lane = ux & 2u; /* 0 or 2 since bx is even */
    const uint lsbByte = uint(raw[base + 4u]);
    const uint msb0 = uint(raw[base + lane]);
    const uint msb1 = uint(raw[base + lane + 1u]);
    const uint v0 = (msb0 << 2) | ((lsbByte >> (lane * 2u)) & 3u);
    const uint v1 = (msb1 << 2) | ((lsbByte >> ((lane + 1u) * 2u)) & 3u);
    const float f0 = max(0.0f, (float(v0) * (1.0f / 1023.0f) - u.blcNorm) * u.invWhite);
    const float f1 = max(0.0f, (float(v1) * (1.0f / 1023.0f) - u.blcNorm) * u.invWhite);
    return float2(f0, f1);
}

/* Fast 2x2 Bayer cell demosaic with caller-supplied LSC gain (4x fewer LSC reads + 2x fewer RAW reads) */
inline float3 demosaicCellLsc(device const uchar *raw, float4 lg,
                              int x, int y, constant HoujiIspUniforms &u)
{
    const int bx = clamp(x & ~1, 0, int(u.srcW) - 2);
    const int by = clamp(y & ~1, 0, int(u.srcH) - 2);
    const float2 r0 = fetchRawPair(raw, bx, by,     u);
    const float2 r1 = fetchRawPair(raw, bx, by + 1, u);

    float r, gr, gb, b;
    if (u.bayerOrder == 0u)      { r = r0.x; gr = r0.y; gb = r1.x; b = r1.y; }
    else if (u.bayerOrder == 1u) { gr = r0.x; r = r0.y; b = r1.x; gb = r1.y; }
    else if (u.bayerOrder == 2u) { gb = r0.x; b = r0.y; r = r1.x; gr = r1.y; }
    else                         { b = r0.x; gb = r0.y; gr = r1.x; r = r1.y; }

    return float3(r * lg.x, 0.5f * (gr * lg.y + gb * lg.z), b * lg.w);
}

inline float3 demosaicCell(device const uchar *raw, device const float4 *lsc,
                           int x, int y, constant HoujiIspUniforms &u)
{
    const int bx = clamp(x & ~1, 0, int(u.srcW) - 2);
    const int by = clamp(y & ~1, 0, int(u.srcH) - 2);
    return demosaicCellLsc(raw, sampleLsc(lsc, float(bx), float(by), u), bx, by, u);
}

inline float sampleTone1D(float v, device const float *toneLut)
{
    const float f = clamp(v, 0.0f, 1.0f) * 256.0f;
    const uint i0 = min(uint(f), 255u);
    const float t = f - float(i0);
    return mix(toneLut[i0], toneLut[i0 + 1u], t);
}

/* Filmic highlight roll-off + raw-saturation highlight recovery + OEM 257-pt tone LUT / sRGB OETF */
inline float3 applyColorAndTone(float3 rgb, constant HoujiIspUniforms &u, device const float *toneLut)
{
    /* 1. White balance + digital exposure gain */
    float3 wb = rgb * float3(u.wbR, u.wbG, u.wbB) * u.digitalGain;

    /* 2. Raw-saturation highlight recovery: when any raw channel hits sensor clip (>0.88),
     * WB gains would otherwise create pink/magenta highlights (e.g. R=1.76, G=1.00, B=1.70).
     * Smoothly recover clipped highlights toward neutral white before tone compression. */
    const float rawMax = max(rgb.r, max(rgb.g, rgb.b));
    const float mx = max(wb.r, max(wb.g, wb.b));
    if (rawMax > 0.86f) {
        const float satT = smoothstep(0.86f, 0.97f, rawMax);
        wb = mix(wb, float3(mx), satT);
    }

    /* 3. Smooth per-channel highlight shoulder + gentle highlight desaturation above 0.82 */
    if (mx > 0.82f) {
        const float comp = 0.82f + 0.18f * tanh((mx - 0.82f) * 2.5f);
        const float desat = smoothstep(0.95f, 1.75f, mx) * 0.75f;
        wb = mix(wb * (comp / mx), float3(comp), desat);
    }

    /* 4. Per-camera Chromatix 3x3 CCM */
    float3 c;
    c.r = u.ccm00 * wb.r + u.ccm01 * wb.g + u.ccm02 * wb.b;
    c.g = u.ccm10 * wb.r + u.ccm11 * wb.g + u.ccm12 * wb.b;
    c.b = u.ccm20 * wb.r + u.ccm21 * wb.g + u.ccm22 * wb.b;
    c = clamp(c, 0.0f, 1.0f);

    /* 5. Offline-compiled 257-pt gamma15_ipe_v2 tone curve (fallback: exact sRGB OETF) */
    if (u.useToneLut != 0u) {
        return clamp(float3(sampleTone1D(c.r, toneLut),
                            sampleTone1D(c.g, toneLut),
                            sampleTone1D(c.b, toneLut)), 0.0f, 1.0f);
    }
    const float3 lin = c;
    const float3 low = lin * 12.92f;
    const float3 hi  = 1.055f * pow(max(lin, float3(1e-5f)), float3(1.0f / 2.4f)) - 0.055f;
    float3 srgb = select(hi, low, lin <= 0.0031308f);
    return clamp(srgb, 0.0f, 1.0f);
}

inline float3 rgbToYuv(float3 rgb, uint videoRange, uint yuvMatrix)
{
    float y, cb, cr;
    if (yuvMatrix == 0u) {
        /* ITU-R BT.601-4 matrix (Apple iOS Camera default StillImage/Preview) */
        y  =  0.299000f * rgb.r + 0.587000f * rgb.g + 0.114000f * rgb.b;
        cb = -0.168736f * rgb.r - 0.331264f * rgb.g + 0.500000f * rgb.b;
        cr =  0.500000f * rgb.r - 0.418688f * rgb.g - 0.081312f * rgb.b;
    } else {
        /* ITU-R BT.709-2 matrix */
        y  =  0.212600f * rgb.r + 0.715200f * rgb.g + 0.072200f * rgb.b;
        cb = -0.114572f * rgb.r - 0.385428f * rgb.g + 0.500000f * rgb.b;
        cr =  0.500000f * rgb.r - 0.454153f * rgb.g - 0.045847f * rgb.b;
    }
    if (videoRange != 0u) {
        y  = (16.0f + y * 219.0f) * (1.0f / 255.0f);
        cb = (128.0f + cb * 224.0f) * (1.0f / 255.0f);
        cr = (128.0f + cr * 224.0f) * (1.0f / 255.0f);
    } else {
        cb += 0.5f;
        cr += 0.5f;
    }
    return clamp(float3(y, cb, cr), 0.0f, 1.0f);
}

/* Map output coordinate (ox, oy) -> sensor (sx, sy) with rotation, mirror, aspect-fit crop, and zoom */
inline float2 mapOutToSensor(float ox, float oy, constant HoujiIspUniforms &u)
{
    float nx = (ox + 0.5f) / float(u.dstW);
    float ny = (oy + 0.5f) / float(u.dstH);
    if (u.mirrorX != 0u) nx = 1.0f - nx;

    float rx = nx, ry = ny;
    if (u.rotateDeg == 90u)       { rx = ny;        ry = 1.0f - nx; }
    else if (u.rotateDeg == 180u) { rx = 1.0f - nx; ry = 1.0f - ny; }
    else if (u.rotateDeg == 270u) { rx = 1.0f - ny; ry = nx;        }

    /* Aspect-preserving center crop + digital zoom */
    const float outAspect = (u.rotateDeg == 90u || u.rotateDeg == 270u)
                                ? (float(u.dstH) / float(u.dstW))
                                : (float(u.dstW) / float(u.dstH));
    const float srcAspect = float(u.srcW) / float(u.srcH);
    float cropW = float(u.srcW);
    float cropH = float(u.srcH);
    if (srcAspect > outAspect) cropW = cropH * outAspect;
    else                       cropH = cropW / outAspect;

    const float z = max(u.zoom, 1.0f);
    cropW /= z;
    cropH /= z;
    const float maxDx = 0.5f * (float(u.srcW) - cropW);
    const float maxDy = 0.5f * (float(u.srcH) - cropH);
    const float x0 = clamp(maxDx + u.shiftX * float(u.srcW), 0.0f, 2.0f * maxDx);
    const float y0 = clamp(maxDy + u.shiftY * float(u.srcH), 0.0f, 2.0f * maxDy);
    return float2(x0 + rx * cropW, y0 + ry * cropH);
}

/* Kernel 1: Fast GPU 3A Metering + Center-ROI Sharpness (dispatched at 128 x 96 grid) */
kernel void houji_isp_meter(
    device const uchar        *rawBuf  [[buffer(0)]],
    device const float4       *lscGrid [[buffer(1)]],
    constant HoujiIspUniforms &u       [[buffer(2)]],
    device HoujiMeterOut      *out     [[buffer(3)]],
    uint2 gid                          [[thread_position_in_grid]],
    uint2 gridSize                     [[threads_per_grid]])
{
    if (gid.x >= gridSize.x || gid.y >= gridSize.y) return;

    const int sx = int((float(gid.x) + 0.5f) * float(u.srcW) / float(gridSize.x)) & ~1;
    const int sy = int((float(gid.y) + 0.5f) * float(u.srcH) / float(gridSize.y)) & ~1;
    const float3 rgb = demosaicCell(rawBuf, lscGrid, sx, sy, u);

    atomic_fetch_add_explicit(&out->sumR, uint(clamp(rgb.r, 0.0f, 4.0f) * 256.0f), memory_order_relaxed);
    atomic_fetch_add_explicit(&out->sumG, uint(clamp(rgb.g, 0.0f, 4.0f) * 256.0f), memory_order_relaxed);
    atomic_fetch_add_explicit(&out->sumB, uint(clamp(rgb.b, 0.0f, 4.0f) * 256.0f), memory_order_relaxed);

    const float logG = clamp(log2(max(rgb.g, 0.008f)) + 7.0f, 0.0f, 9.0f);
    atomic_fetch_add_explicit(&out->sumLogG, uint(logG * 256.0f), memory_order_relaxed);
    atomic_fetch_add_explicit(&out->totalCount, 1u, memory_order_relaxed);

    const float wbLuma = 0.299f * rgb.r * u.wbR + 0.587f * rgb.g + 0.114f * rgb.b * u.wbB;
    const uint bin = min(uint(clamp(wbLuma, 0.0f, 0.9999f) * 64.0f), 63u);
    atomic_fetch_add_explicit(&out->hist[bin], 1u, memory_order_relaxed);

    /* Non-clipped, non-dark pixels contribute to grey-world AWB statistics */
    if (rgb.g > 0.04f && rgb.g < 0.82f && rgb.r > 0.02f && rgb.b > 0.02f && rgb.r < 0.85f && rgb.b < 0.85f) {
        const float rg = rgb.r / rgb.g;
        const float bg = rgb.b / rgb.g;
        if (rg > 0.15f && rg < 2.2f && bg > 0.15f && bg < 2.2f) {
            atomic_fetch_add_explicit(&out->greySumRg, uint(rg * 1024.0f), memory_order_relaxed);
            atomic_fetch_add_explicit(&out->greySumBg, uint(bg * 1024.0f), memory_order_relaxed);
            atomic_fetch_add_explicit(&out->greyCount, 1u, memory_order_relaxed);
        }
    }

    /* Programmable AF ROI multi-scale gradient energy (2px fine + 4px coarse) for CDAF hill-climbing */
    const float nx = (float(gid.x) + 0.5f) / float(gridSize.x);
    const float ny = (float(gid.y) + 0.5f) / float(gridSize.y);
    if (nx >= u.afRoiX0 && nx <= u.afRoiX1 && ny >= u.afRoiY0 && ny <= u.afRoiY1) {
        const float3 rgbR2 = demosaicCell(rawBuf, lscGrid, sx + 2, sy, u);
        const float3 rgbD2 = demosaicCell(rawBuf, lscGrid, sx, sy + 2, u);
        const float3 rgbR4 = demosaicCell(rawBuf, lscGrid, sx + 4, sy, u);
        const float3 rgbD4 = demosaicCell(rawBuf, lscGrid, sx, sy + 4, u);
        const float gx2 = rgbR2.g - rgb.g, gy2 = rgbD2.g - rgb.g;
        const float gx4 = rgbR4.g - rgb.g, gy4 = rgbD4.g - rgb.g;
        const float normG = max(rgb.g, 0.04f);
        const float grad = ((gx2 * gx2 + gy2 * gy2) + 0.6f * (gx4 * gx4 + gy4 * gy4)) / (normG * normG);
        atomic_fetch_add_explicit(&out->sharpSum, uint(min(grad, 24.0f) * 1024.0f), memory_order_relaxed);
        atomic_fetch_add_explicit(&out->sharpCount, 1u, memory_order_relaxed);
    }
}

/* Kernel 2: Direct RAW10/RAW14 -> NV12 (420f / 420v) into output Y & UV plane buffers (2x2 pixels/thread) */
kernel void houji_isp_demosaic_nv12(
    device const uchar        *rawBuf  [[buffer(0)]],
    device const float4       *lscGrid [[buffer(1)]],
    constant HoujiIspUniforms &u       [[buffer(2)]],
    device uchar              *yOut    [[buffer(3)]],
    device uchar              *uvOut   [[buffer(4)]],
    device const float        *toneLut [[buffer(5)]],
    uint2 gid                          [[thread_position_in_grid]])
{
    const uint ox = gid.x * 2u;
    const uint oy = gid.y * 2u;
    if (ox + 1u >= u.dstW || oy + 1u >= u.dstH) return;

    const float2 spCenter = mapOutToSensor(float(ox) + 0.5f, float(oy) + 0.5f, u);
    const float4 blockLsc = (u.highQuality == 0u) ? sampleLsc(lscGrid, spCenter.x, spCenter.y, u) : float4(1.0f);
    float2 uvSum = float2(0.0f);

    if (u.highQuality == 0u) {
        /* Fast preview path with gain-adaptive edge-preserving chroma + luma bilateral denoise */
        float3 blk[4];
        for (uint dy = 0u; dy < 2u; ++dy) {
            for (uint dx = 0u; dx < 2u; ++dx) {
                const float2 sp = mapOutToSensor(float(ox + dx), float(oy + dy), u);
                const int sx = clamp(int(sp.x), 2, int(u.srcW) - 3);
                const int sy = clamp(int(sp.y), 2, int(u.srcH) - 3);
                blk[dy * 2u + dx] = demosaicCellLsc(rawBuf, blockLsc, sx, sy, u);
            }
        }
        const bool doNr = (u.nrStrength > 0.05f);
        float3 nb[4];
        if (doNr) {
            const int cx = clamp(int(spCenter.x), 4, int(u.srcW) - 5);
            const int cy = clamp(int(spCenter.y), 4, int(u.srcH) - 5);
            nb[0] = demosaicCellLsc(rawBuf, blockLsc, cx - 2, cy,     u);
            nb[1] = demosaicCellLsc(rawBuf, blockLsc, cx + 2, cy,     u);
            nb[2] = demosaicCellLsc(rawBuf, blockLsc, cx,     cy - 2, u);
            nb[3] = demosaicCellLsc(rawBuf, blockLsc, cx,     cy + 2, u);
        }
        for (uint dy = 0u; dy < 2u; ++dy) {
            device uchar *yRow = yOut + (oy + dy) * u.dstYStride;
            for (uint dx = 0u; dx < 2u; ++dx) {
                const uint idx = dy * 2u + dx;
                float3 rgb = blk[idx];
                if (doNr) {
                    const float sigL = (0.014f + 0.050f * sqrt(max(rgb.g, 0.002f))) * (0.35f + 0.65f * u.nrStrength);
                    const float invL = 0.5f / (sigL * sigL);
                    const float invC = 0.5f / ((sigL * 2.5f) * (sigL * 2.5f));
                    float  sumG = rgb.g, wG = 1.0f;
                    float3 sumC = rgb;   float wC = 1.0f;
                    for (uint k = 0u; k < 4u; ++k) {
                        if (k != idx) {
                            const float3 s = blk[k];
                            const float3 d = s - rgb;
                            const float dg2 = d.g * d.g;
                            const float dc2 = dg2 + 0.35f * (d.r * d.r + d.b * d.b);
                            const float wl = exp(-dg2 * invL);
                            const float wc = exp(-dc2 * invC);
                            sumG += s.g * wl; wG += wl;
                            sumC += s   * wc; wC += wc;
                        }
                        const float3 s2 = nb[k];
                        const float3 d2 = s2 - rgb;
                        const float dg2_2 = d2.g * d2.g;
                        const float dc2_2 = dg2_2 + 0.35f * (d2.r * d2.r + d2.b * d2.b);
                        const float wl2 = exp(-dg2_2 * invL);
                        const float wc2 = exp(-dc2_2 * invC);
                        sumG += s2.g * wl2; wG += wl2;
                        sumC += s2   * wc2; wC += wc2;
                    }
                    const float  filtG = sumG / wG;
                    const float3 chr   = sumC / wC;
                    const float  scale = (chr.g > 0.004f) ? clamp(filtG / chr.g, 0.55f, 1.85f) : 1.0f;
                    const float3 den   = max(chr * scale, float3(0.0f));
                    rgb = mix(rgb, den, u.nrStrength);
                }
                const float3 srgb = applyColorAndTone(rgb, u, toneLut);
                const float3 yuv  = rgbToYuv(srgb, u.videoRange, u.yuvMatrix);
                yRow[ox + dx] = uchar(clamp(yuv.x * 255.0f + 0.5f, 0.0f, 255.0f));
                uvSum += yuv.yz;
            }
        }
    } else {
        /* High-quality 5x5 Malvar-He-Cutler StillImage path with gain-adaptive NR + noise-gated USM */
        for (uint dy = 0u; dy < 2u; ++dy) {
            const uint py = oy + dy;
            device uchar *yRow = yOut + py * u.dstYStride;
            for (uint dx = 0u; dx < 2u; ++dx) {
                const uint px = ox + dx;
                const float2 sp = mapOutToSensor(float(px), float(py), u);
                const int sx = clamp(int(sp.x), 2, int(u.srcW) - 3);
                const int sy = clamp(int(sp.y), 2, int(u.srcH) - 3);

                float3 rgb = demosaicMalvar(rawBuf, lscGrid, sx, sy, u);
                float gAvg = rgb.g;
                if (u.nrStrength > 0.10f || u.sharpAmount > 0.001f) {
                    const float3 nbL = demosaicCell(rawBuf, lscGrid, sx - 2, sy, u);
                    const float3 nbR = demosaicCell(rawBuf, lscGrid, sx + 2, sy, u);
                    const float3 nbU = demosaicCell(rawBuf, lscGrid, sx, sy - 2, u);
                    const float3 nbD = demosaicCell(rawBuf, lscGrid, sx, sy + 2, u);
                    gAvg = 0.25f * (nbL.g + nbR.g + nbU.g + nbD.g);
                    if (u.nrStrength > 0.10f) {
                        const float sigL = (0.012f + 0.042f * sqrt(max(rgb.g, 0.002f))) * (0.35f + 0.65f * u.nrStrength);
                        const float invL = 0.5f / (sigL * sigL);
                        const float invC = 0.5f / ((sigL * 2.4f) * (sigL * 2.4f));
                        float3 nbs[4] = { nbL, nbR, nbU, nbD };
                        float sumG = rgb.g, wG = 1.0f;
                        float3 sumC = rgb; float wC = 1.0f;
                        for (uint k = 0u; k < 4u; ++k) {
                            const float3 d = nbs[k] - rgb;
                            const float dg2 = d.g * d.g;
                            const float dc2 = dg2 + 0.35f * (d.r * d.r + d.b * d.b);
                            const float wl = exp(-dg2 * invL);
                            const float wc = exp(-dc2 * invC);
                            sumG += nbs[k].g * wl; wG += wl;
                            sumC += nbs[k]   * wc; wC += wc;
                        }
                        const float  filtG = sumG / wG;
                        const float3 chr   = sumC / wC;
                        const float  scale = (chr.g > 0.004f) ? clamp(filtG / chr.g, 0.60f, 1.75f) : 1.0f;
                        rgb = mix(rgb, max(chr * scale, float3(0.0f)), u.nrStrength * 0.85f);
                    }
                }
                const float3 srgb = applyColorAndTone(rgb, u, toneLut);
                float3 yuv = rgbToYuv(srgb, u.videoRange, u.yuvMatrix);
                if (u.sharpAmount > 0.001f) {
                    const float detail = (rgb.g - gAvg) * u.digitalGain;
                    const float absD = fabs(detail);
                    if (absD > 0.008f) {
                        const float gain = u.sharpAmount * smoothstep(0.008f, 0.035f, absD);
                        yuv.x = clamp(yuv.x + clamp(detail * gain, -0.06f, 0.06f), 0.0f, 1.0f);
                    }
                }

                yRow[px] = uchar(clamp(yuv.x * 255.0f + 0.5f, 0.0f, 255.0f));
                uvSum += yuv.yz;
            }
        }
    }

    const float2 uvAvg = uvSum * 0.25f;
    device uchar *uvRow = uvOut + gid.y * u.dstUvStride;
    uvRow[gid.x * 2u + 0u] = uchar(clamp(uvAvg.x * 255.0f + 0.5f, 0.0f, 255.0f));
    uvRow[gid.x * 2u + 1u] = uchar(clamp(uvAvg.y * 255.0f + 0.5f, 0.0f, 255.0f));
}

/* Kernel 3 (M5 Night/Low-Light MFNR): Up to 4-frame RAW10/RAW14 ghost-rejected temporal fusion -> NV12.
 * u.highQuality carries frameCount (2..4). Static pixels achieve +6dB SNR; moving regions reject ghosts. */
kernel void houji_isp_mfnr_nv12(
    device const uchar        *raw0    [[buffer(0)]],
    device const uchar        *raw1    [[buffer(1)]],
    device const uchar        *raw2    [[buffer(2)]],
    device const uchar        *raw3    [[buffer(3)]],
    device const float4       *lscGrid [[buffer(4)]],
    constant HoujiIspUniforms &u       [[buffer(5)]],
    device uchar              *yOut    [[buffer(6)]],
    device uchar              *uvOut   [[buffer(7)]],
    device const float        *toneLut [[buffer(8)]],
    uint2 gid                          [[thread_position_in_grid]])
{
    const uint ox = gid.x * 2u;
    const uint oy = gid.y * 2u;
    if (ox + 1u >= u.dstW || oy + 1u >= u.dstH) return;

    const uint nFrames = clamp(u.highQuality, 2u, 4u);
    float2 uvSum = float2(0.0f);
    for (uint dy = 0u; dy < 2u; ++dy) {
        const uint py = oy + dy;
        device uchar *yRow = yOut + py * u.dstYStride;
        for (uint dx = 0u; dx < 2u; ++dx) {
            const uint px = ox + dx;
            const float2 sp = mapOutToSensor(float(px), float(py), u);
            const int sx = clamp(int(sp.x), 2, int(u.srcW) - 3);
            const int sy = clamp(int(sp.y), 2, int(u.srcH) - 3);

            const float3 rgb0 = demosaicMalvar(raw0, lscGrid, sx, sy, u);
            float3 acc = rgb0;
            float  wSum = 1.0f;
            const float normG = max(rgb0.g, 0.035f);

            const float4 lgM = sampleLsc(lscGrid, float(sx), float(sy), u);
            if (nFrames >= 2u) {
                const float3 r1 = demosaicCellLsc(raw1, lgM, sx, sy, u);
                const float d1 = fabs(r1.g - rgb0.g) / normG;
                const float w1 = exp(-d1 * d1 * 18.0f);
                acc += r1 * w1; wSum += w1;
            }
            if (nFrames >= 3u) {
                const float3 r2 = demosaicCellLsc(raw2, lgM, sx, sy, u);
                const float d2 = fabs(r2.g - rgb0.g) / normG;
                const float w2 = exp(-d2 * d2 * 18.0f);
                acc += r2 * w2; wSum += w2;
            }
            if (nFrames >= 4u) {
                const float3 r3 = demosaicCellLsc(raw3, lgM, sx, sy, u);
                const float d3 = fabs(r3.g - rgb0.g) / normG;
                const float w3 = exp(-d3 * d3 * 18.0f);
                acc += r3 * w3; wSum += w3;
            }

            const float3 rgb  = acc / wSum;
            const float3 srgb = applyColorAndTone(rgb, u, toneLut);
            float3 yuv        = rgbToYuv(srgb, u.videoRange, u.yuvMatrix);

            if (u.sharpAmount > 0.001f) {
                const float gL = demosaicCell(raw0, lscGrid, sx - 2, sy, u).g;
                const float gR = demosaicCell(raw0, lscGrid, sx + 2, sy, u).g;
                const float gU = demosaicCell(raw0, lscGrid, sx, sy - 2, u).g;
                const float gD = demosaicCell(raw0, lscGrid, sx, sy + 2, u).g;
                const float detail = (rgb.g - 0.25f * (gL + gR + gU + gD)) * u.digitalGain;
                const float absD = fabs(detail);
                if (absD > 0.012f) {
                    const float gain = (u.sharpAmount * 0.8f) * smoothstep(0.012f, 0.045f, absD);
                    yuv.x = clamp(yuv.x + clamp(detail * gain, -0.05f, 0.05f), 0.0f, 1.0f);
                }
            }

            yRow[px] = uchar(clamp(yuv.x * 255.0f + 0.5f, 0.0f, 255.0f));
            uvSum += yuv.yz;
        }
    }

    const float2 uvAvg = uvSum * 0.25f;
    device uchar *uvRow = uvOut + gid.y * u.dstUvStride;
    uvRow[gid.x * 2u + 0u] = uchar(clamp(uvAvg.x * 255.0f + 0.5f, 0.0f, 255.0f));
    uvRow[gid.x * 2u + 1u] = uchar(clamp(uvAvg.y * 255.0f + 0.5f, 0.0f, 255.0f));
}
