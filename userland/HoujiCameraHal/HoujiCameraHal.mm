/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) iOS 18.6.2 (22G100, D73AP) cameracaptured HAL.
 *
 * Hooks +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]
 * to supply a genuine arm64e PAC-signed CMDerivedObject FigCaptureDevice backed by:
 *   - 4 physical FigCaptureStreams (Back Wide OVX9000, Back UltraWide S5KJN1,
 *     Back Telephoto S5KJN1, Front OV32B40) mapped to D73 DefaultSensorIDs
 *   - FigCaptureSynchronizedStreamsGroup for Back Triple/Dual/DualWide zoom switching
 *   - Zero-copy HoujiCamera IOService + Adreno 750 Metal Compute ISP (with CPU fallback)
 *   - HoujiTorch IOService for PM8550 rear dual-LED flash/torch
 *   - Diagnostic boot-arg houji-cam=6 4-camera Metal ISP JPEG snapshot verifier */
#import <Accelerate/Accelerate.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <algorithm>
#include <arm_neon.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach_time.h>
#include <ptrauth.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <atomic>
#include <vector>

#include "HoujiCameraClient.h"
#include "HoujiCameraIsp.h"

namespace {

/* ---- Kernel-visible diagnostic logger (writes to XNU console via HOUJI_KB syscall + stderr) ---- */
using MacSyscallFn = int (*)(const char *, int, void *);
static MacSyscallFn gMacSyscall = nullptr;
static constexpr int kHoujiKbDiagCall = 0x484b4231;
static pthread_mutex_t gLogLock = PTHREAD_MUTEX_INITIALIZER;

static void camDbg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void camDbg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "HOUJI-CAM-HAL: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void camLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void camLog(const char *fmt, ...)
{
    pthread_mutex_lock(&gLogLock);
    if (!gMacSyscall) gMacSyscall = reinterpret_cast<MacSyscallFn>(dlsym(RTLD_DEFAULT, "__mac_syscall"));
    char body[480];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    char line[512];
    snprintf(line, sizeof(line), "CAMHAL %s", body);
    if (gMacSyscall) (void)gMacSyscall("HOUJI_KB", kHoujiKbDiagCall, line);
    fprintf(stderr, "HOUJI-CAM-HAL: %s\n", body);
    fflush(stderr);
    pthread_mutex_unlock(&gLogLock);
}

/* ---- CoreMedia CMDerivedObject + arm64e PAC-signed VTable ABI (verified from 22G100 DSC) ---- */
#if defined(__arm64e__) || __has_feature(ptrauth_calls)
#define CAM_PA_DA(div) __ptrauth(ptrauth_key_asda, 1, div)
#define CAM_PA_IA(div) __ptrauth(ptrauth_key_asia, 1, div)
#else
#define CAM_PA_DA(div)
#define CAM_PA_IA(div)
#endif

typedef const void *CMBaseObjectRef;
typedef const void *FigCaptureDeviceRef;
typedef const void *FigCaptureStreamRef;
typedef const void *FigCaptureSyncGroupRef;
typedef uint32_t CMBaseClassID;

typedef OSStatus (*CMBaseInvalidateFn)(CMBaseObjectRef obj);
typedef void     (*CMBaseFinalizeFn)(CMBaseObjectRef obj);
typedef CFStringRef (*CMBaseCopyDebugDescFn)(CMBaseObjectRef obj);
typedef OSStatus (*CMBaseCopyPropertyFn)(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *valueOut);
typedef OSStatus (*CMBaseSetPropertyFn)(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value);
typedef Boolean  (*CMBaseEqualFn)(CMBaseObjectRef a, CMBaseObjectRef b);

struct HoujiCMBaseClass {
    uint64_t version;
    size_t   derivedStorageSize;
    void    *reserved;
    CMBaseInvalidateFn    CAM_PA_IA(0x3af8) invalidate;
    CMBaseFinalizeFn      CAM_PA_IA(0x5680) finalize;
    CMBaseCopyDebugDescFn CAM_PA_IA(0xf18e) copyDebugDescription;
    CMBaseCopyPropertyFn  CAM_PA_IA(0x9725) copyProperty;
    CMBaseSetPropertyFn   CAM_PA_IA(0x2724) setProperty;
    CMBaseEqualFn         CAM_PA_IA(0xd563) equal;
    void *pad[3];
};

typedef OSStatus (*DevCopyIspSessionFn)(FigCaptureDeviceRef dev, int type, CFDictionaryRef opts, void **outSession);
typedef OSStatus (*DevRequestControlFn)(FigCaptureDeviceRef dev, CFArrayRef streams, CFDictionaryRef opts);
typedef OSStatus (*DevRelinquishControlFn)(FigCaptureDeviceRef dev, CFArrayRef streams, CFDictionaryRef opts);

struct HoujiFigCaptureDeviceClass {
    uint64_t version;
    DevCopyIspSessionFn    CAM_PA_IA(0x14b9) copyIspProcessingSession;
    DevRequestControlFn    CAM_PA_IA(0x0d64) requestControlOfStreams;
    DevRelinquishControlFn CAM_PA_IA(0x8abf) relinquishControlOfStreams;
    void *pad[2];
};

struct HoujiFigCaptureDeviceVTable {
    uint64_t reserved;
    const HoujiCMBaseClass          *CAM_PA_DA(0xb911) baseClass;
    const HoujiFigCaptureDeviceClass *CAM_PA_DA(0xe0cc) deviceClass;
};

typedef OSStatus (*StreamStartFn)(FigCaptureStreamRef stream);
typedef OSStatus (*StreamStopFn)(FigCaptureStreamRef stream);
typedef OSStatus (*StreamAddAttachFn)(FigCaptureStreamRef stream, CMSampleBufferRef sbuf, CFDictionaryRef opts);
typedef OSStatus (*StreamEnqueueReactFn)(FigCaptureStreamRef stream, CFStringRef reaction);

struct HoujiFigCaptureStreamClass {
    uint64_t version;
    StreamStartFn        CAM_PA_IA(0x0d9f) start;
    StreamStopFn         CAM_PA_IA(0x82f5) stop;
    StreamAddAttachFn    CAM_PA_IA(0xd980) addAttachmentsToSampleBuffer;
    StreamEnqueueReactFn CAM_PA_IA(0x1c5f) enqueueReactionEffect;
    void *pad[1];
};

struct HoujiFigCaptureStreamVTable {
    uint64_t reserved;
    const HoujiCMBaseClass          *CAM_PA_DA(0xb911) baseClass;
    const HoujiFigCaptureStreamClass *CAM_PA_DA(0x49c6) streamClass;
};

typedef OSStatus (*SyncGroupStopFn)(FigCaptureSyncGroupRef grp);

struct HoujiFigCaptureSyncGroupClass {
    uint64_t version;
    SyncGroupStopFn CAM_PA_IA(0x74b6) stop;
    void *pad[2];
};

struct HoujiFigCaptureSyncGroupVTable {
    uint64_t reserved;
    const HoujiCMBaseClass              *CAM_PA_DA(0xb911) baseClass;
    const HoujiFigCaptureSyncGroupClass *CAM_PA_DA(0x06b0) groupClass;
};

/* ---- Dynamic CoreMedia / CMCaptureDevice symbol lookups ---- */
using CMDerivedObjectCreateFn = OSStatus (*)(CFAllocatorRef, const void *, CMBaseClassID, CMBaseObjectRef *);
using CMBaseObjectGetDerivedStorageFn = void *(*)(CMBaseObjectRef);
using FigClassIdFn = CMBaseClassID (*)(void);
using CMNotificationCenterGetDefaultLocalCenterFn = void *(*)(void);
using CMNotificationCenterPostNotificationFn = OSStatus (*)(void *, CFStringRef, const void *, CFTypeRef);

struct CmApi {
    CMDerivedObjectCreateFn                     derivedCreate = nullptr;
    CMBaseObjectGetDerivedStorageFn             getStorage = nullptr;
    FigClassIdFn                                devClassId = nullptr;
    FigClassIdFn                                streamClassId = nullptr;
    FigClassIdFn                                syncClassId = nullptr;
    CMNotificationCenterGetDefaultLocalCenterFn getNotifCenter = nullptr;
    CMNotificationCenterPostNotificationFn      postNotif = nullptr;
    bool                                        ready = false;
};

static CmApi gCm;

static bool initCmApi()
{
    if (gCm.ready) return true;
    dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY | RTLD_GLOBAL);
    dlopen("/System/Library/PrivateFrameworks/CMCaptureDevice.framework/CMCaptureDevice", RTLD_LAZY | RTLD_GLOBAL);
    dlopen("/System/Library/PrivateFrameworks/CMCaptureCore.framework/CMCaptureCore", RTLD_LAZY | RTLD_GLOBAL);

    gCm.derivedCreate  = reinterpret_cast<CMDerivedObjectCreateFn>(dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate"));
    gCm.getStorage     = reinterpret_cast<CMBaseObjectGetDerivedStorageFn>(dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage"));
    gCm.devClassId     = reinterpret_cast<FigClassIdFn>(dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID"));
    gCm.streamClassId  = reinterpret_cast<FigClassIdFn>(dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID"));
    gCm.syncClassId    = reinterpret_cast<FigClassIdFn>(dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID"));
    gCm.getNotifCenter = reinterpret_cast<CMNotificationCenterGetDefaultLocalCenterFn>(dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter"));
    gCm.postNotif      = reinterpret_cast<CMNotificationCenterPostNotificationFn>(dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification"));
    gCm.ready = (gCm.derivedCreate && gCm.getStorage && gCm.devClassId && gCm.streamClassId);
    camLog("CM API ready=%d (create=%p storage=%p devCls=%p strCls=%p syncCls=%p)",
           gCm.ready ? 1 : 0, (void *)gCm.derivedCreate, (void *)gCm.getStorage,
           (void *)gCm.devClassId, (void *)gCm.streamClassId, (void *)gCm.syncClassId);
    return gCm.ready;
}

static NSString *symStr(const char *sym, NSString *fallback)
{
    void *p = dlsym(RTLD_DEFAULT, sym);
    if (p) {
        CFStringRef s = *reinterpret_cast<CFStringRef *>(p);
        if (s) return (__bridge NSString *)s;
    }
    return fallback;
}

static uint32_t readBootArgU32(const char *name)
{
    char args[1024] = {};
    size_t len = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &len, nullptr, 0) != 0) return 0u;
    const size_t nlen = strlen(name);
    const char *p = args;
    while ((p = strstr(p, name)) != nullptr) {
        if ((p == args || p[-1] == ' ') && p[nlen] == '=') {
            return static_cast<uint32_t>(strtoul(p + nlen + 1, nullptr, 0));
        }
        p += nlen;
    }
    return 0u;
}

/* ---- Global Dual-IFE hardware & ISP coordinator (IFE-Lite0 + IFE-Lite1 concurrent streaming!) ---- */
static pthread_mutex_t       gHwLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t       gMetalRenderLock = PTHREAD_MUTEX_INITIALIZER; /* Serializes Adreno 750 Metal submits */
static HoujiCamClient       *gHwClient = nullptr;
static HoujiCamCaps          gHwCaps = {};
static HoujiIsp::IspPipeline gIsp[HOUJI_CAM_MAX_PIPES];
static bool                  gIspInited = false;
static int                   gPipeCam[HOUJI_CAM_MAX_PIPES] = { -1, -1 }; /* camId owning each IFE-Lite pipe */
static int                   gCamPipe[4] = { -1, -1, -1, -1 };           /* pipeIdx owned by each camId */
static std::atomic<bool>     gPipeReady[HOUJI_CAM_MAX_PIPES] = { false, false };
static std::atomic<int>      gWantedCam{-1};
static std::atomic<int>      gPrewarmCam{-1};
static std::atomic<double>   gPrewarmExpireSec{0.0};
static bool                  gStreamStarted[4] = { false, false, false, false };
struct HoujiStreamStorage;
static HoujiStreamStorage   *gLiveStreams[4] = { nullptr, nullptr, nullptr, nullptr };
struct SavedCam3A {
    bool     valid = false;
    uint32_t curExp = 0;
    uint32_t curAgain = 0;
    uint32_t curFll = 0;
    float    wbR = 1.8f;
    float    wbB = 1.6f;
    float    cct = 5000.0f;
    float    digitalGain = 1.0f;
};
static SavedCam3A            gSaved3A[4] = {};
static float                 gLastSceneEv   = 0.0f; /* luma-normalized (exp/baseFll)*gainX of rear scene */
static float                 gLastSceneLuma = 0.0f;
static std::atomic<int>      gLastRearCam{0};
static std::atomic<float>    gZoomTargetFactor{0.0f};
static std::atomic<bool>     gZoomRampActive{false};
static std::atomic<double>   gZoomRampStartSec{0.0};

/* Live viewfinder frame snapshot shared for SYNC-STANDBY and Dual-IFE optical registration */
static pthread_mutex_t       gLastLiveLock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<uint8_t>  gLastLiveY;
static std::vector<uint8_t>  gLastLiveUV;
static uint32_t              gLastLiveW = 0u, gLastLiveH = 0u;
static int                   gLastLiveCam = -1;
static float                 gLastLiveRawZoom = 1.0f;
static std::atomic<float>    gCamLastLuma[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
static std::atomic<float>    gTeleShiftX{-0.115f};
static std::atomic<float>    gTeleShiftY{-0.013f};
static std::atomic<float>    gLastValidTeleShiftX{-0.115f};
static std::atomic<float>    gLastValidTeleShiftY{-0.013f};
static std::atomic<double>   gRampFreezeUntilSec{0.0};
static std::atomic<bool>     gFCoordRecActive{false};
/* Real-silicon measured Xiaomi 14 exact optical FOV crops (boot139bt3 OPT-CAL ncc=0.797 / 0.906):
 *   - Wide: 1.000x full 23mm sensor
 *   - UW:   1.107x (1.157 / 1.045 -> trims raw 115deg border to exact 14.0mm = 1/1.6429 of Wide, 卤0.048 shift)
 *   - Tele: 1.438x (1.503 / 1.045 -> exact 75.0mm = 3.26087x of Wide, 卤0.152 shift in BOTH X and Y!) */
static std::atomic<float>    gWideShiftX{0.0f};
static std::atomic<float>    gWideShiftY{0.0f};
static std::atomic<float>    gUwShiftX{-0.032f};
static std::atomic<float>    gUwShiftY{-0.045f};
static std::atomic<float>    gDynCropWide{1.000f};
static std::atomic<float>    gDynCropUw{1.200f};
static std::atomic<float>    gDynCropTele{1.440f};
static std::atomic<bool>     gScaleCalTeleDone{false};
static std::atomic<bool>     gScaleCalUwDone{false};

static inline float camApertureScale(uint32_t cid)
{
    /* Physical + boot139bs real-silicon sensitivity vs Wide OVX9000 (2.4um binned, f/1.6):
     * Tele S5KJN1 (1.28um binned, f/2.0) needs ~5.5x EV; UltraWide S5KJN1 (1.28um, f/2.2) needs ~6.5x EV. */
    if (cid == 3u) return 5.5f;
    if (cid == 2u) return 4.6f;
    return 1.0f;
}

static inline float camBaseZoomForReg(int cid)
{
    if (cid == 0) return 23.0f / 14.0f;
    if (cid == 3) return 75.0f / 14.0f;
    return 1.0f;
}

static inline int camIdForRearZoom(float z)
{
    if (z >= 5.30f) return 3;
    if (z >= 1.60f) return 0;
    return 2;
}

/* Scale-exact (<0.6ms) Sobel-gradient Normalized Cross-Correlation (NCC) optical shift estimator.
 * Handles BOTH unzoomed Wide (relScale=3.26x -> crops center 1/3.26 of Wide!) AND zoomed Wide (relScale=1.0x),
 * and is 100% invariant to brightness/tone-curve differences between OVX9000 and S5KJN1! */
static bool estimateOpticalShiftNcc(const uint8_t *refY, uint32_t refW, uint32_t refH, float relScale,
                                    const uint8_t *curY, uint32_t curW, uint32_t curH, size_t curStride,
                                    float &outDx, float &outDy,
                                    float *bestNccOut = nullptr, float *zeroNccOut = nullptr)
{
    outDx = 0.0f; outDy = 0.0f;
    if (bestNccOut) *bestNccOut = 0.0f;
    if (zeroNccOut) *zeroNccOut = 0.0f;
    if (!refY || !curY || refW < 256u || refH < 192u || curW < 256u || curH < 192u || curStride < curW) return false;
    const float sc = fmaxf(relScale, 1.0f);
    const float winW = static_cast<float>(refW) / sc;
    const float winH = static_cast<float>(refH) / sc;
    const float rx0  = 0.5f * (static_cast<float>(refW) - winW);
    const float ry0  = 0.5f * (static_cast<float>(refH) - winH);

    static constexpr int kGW = 96;
    static constexpr int kGH = 72;
    float sRef[kGW * kGH], sCur[kGW * kGH];
    for (int gy = 0; gy < kGH; ++gy) {
        const float fy = ry0 + (static_cast<float>(gy) + 0.5f) * winH / static_cast<float>(kGH);
        int iy = static_cast<int>(fy);
        if (iy < 0) iy = 0; else if (iy >= static_cast<int>(refH) - 1) iy = static_cast<int>(refH) - 2;
        const float ty = fy - static_cast<float>(iy);
        const uint8_t *r0 = refY + static_cast<size_t>(iy) * refW;
        const uint8_t *r1 = r0 + refW;
        const uint32_t cy = (static_cast<uint32_t>(gy) * curH + (kGH / 2u)) / kGH;
        const uint8_t *cRow = curY + static_cast<size_t>(cy) * curStride;
        for (int gx = 0; gx < kGW; ++gx) {
            const float fx = rx0 + (static_cast<float>(gx) + 0.5f) * winW / static_cast<float>(kGW);
            int ix = static_cast<int>(fx);
            if (ix < 0) ix = 0; else if (ix >= static_cast<int>(refW) - 1) ix = static_cast<int>(refW) - 2;
            const float tx = fx - static_cast<float>(ix);
            const float top = static_cast<float>(r0[ix]) * (1.0f - tx) + static_cast<float>(r0[ix + 1]) * tx;
            const float bot = static_cast<float>(r1[ix]) * (1.0f - tx) + static_cast<float>(r1[ix + 1]) * tx;
            sRef[gy * kGW + gx] = top * (1.0f - ty) + bot * ty;
            const uint32_t cx = (static_cast<uint32_t>(gx) * curW + (kGW / 2u)) / kGW;
            sCur[gy * kGW + gx] = static_cast<float>(cRow[cx]);
        }
    }
    /* 3x3 Gaussian-like blur to equalize digital-zoom softness with native optical sharpness */
    float bRef[kGW * kGH], bCur[kGW * kGH];
    for (int gy = 0; gy < kGH; ++gy) {
        const int y0 = (gy > 0) ? (gy - 1) : 0;
        const int y2 = (gy + 1 < kGH) ? (gy + 1) : (kGH - 1);
        for (int gx = 0; gx < kGW; ++gx) {
            const int x0 = (gx > 0) ? (gx - 1) : 0;
            const int x2 = (gx + 1 < kGW) ? (gx + 1) : (kGW - 1);
            bRef[gy * kGW + gx] = (sRef[y0 * kGW + x0] + sRef[y0 * kGW + gx] + sRef[y0 * kGW + x2] +
                                   sRef[gy * kGW + x0] + sRef[gy * kGW + gx] + sRef[gy * kGW + x2] +
                                   sRef[y2 * kGW + x0] + sRef[y2 * kGW + gx] + sRef[y2 * kGW + x2]) * (1.0f / 9.0f);
            bCur[gy * kGW + gx] = (sCur[y0 * kGW + x0] + sCur[y0 * kGW + gx] + sCur[y0 * kGW + x2] +
                                   sCur[gy * kGW + x0] + sCur[gy * kGW + gx] + sCur[gy * kGW + x2] +
                                   sCur[y2 * kGW + x0] + sCur[y2 * kGW + gx] + sCur[y2 * kGW + x2]) * (1.0f / 9.0f);
        }
    }
    /* Sobel edge vectors (Gx, Gy) -> 100% immune to brightness/tone-curve differences */
    float rxG[kGW * kGH] = {}, ryG[kGW * kGH] = {};
    float cxG[kGW * kGH] = {}, cyG[kGW * kGH] = {};
    for (int y = 1; y < kGH - 1; ++y) {
        for (int x = 1; x < kGW - 1; ++x) {
            const int i = y * kGW + x;
            rxG[i] = -bRef[i - kGW - 1] + bRef[i - kGW + 1] - 2.0f * bRef[i - 1] + 2.0f * bRef[i + 1] - bRef[i + kGW - 1] + bRef[i + kGW + 1];
            ryG[i] = -bRef[i - kGW - 1] - 2.0f * bRef[i - kGW] - bRef[i - kGW + 1] + bRef[i + kGW - 1] + 2.0f * bRef[i + kGW] + bRef[i + kGW + 1];
            cxG[i] = -bCur[i - kGW - 1] + bCur[i - kGW + 1] - 2.0f * bCur[i - 1] + 2.0f * bCur[i + 1] - bCur[i + kGW - 1] + bCur[i + kGW + 1];
            cyG[i] = -bCur[i - kGW - 1] - 2.0f * bCur[i - kGW] - bCur[i - kGW + 1] + bCur[i + kGW - 1] + 2.0f * bCur[i + kGW] + bCur[i + kGW + 1];
        }
    }

    auto evalNcc = [&](int dx, int dy, int step) -> float {
        float dot = 0.0f, nr = 0.0f, nc = 0.0f;
        for (int y = 14; y < kGH - 14; y += step) {
            const int rRow = y * kGW;
            const int cRow = (y + dy) * kGW + dx;
            for (int x = 18; x < kGW - 18; x += step) {
                const float ax = rxG[rRow + x], ay = ryG[rRow + x];
                const float bx = cxG[cRow + x], by = cyG[cRow + x];
                dot += ax * bx + ay * by;
                nr  += ax * ax + ay * ay;
                nc  += bx * bx + by * by;
            }
        }
        const float den = sqrtf(nr * nc);
        return (den > 1e3f) ? (dot / den) : -1.0f;
    };

    int bestDx = 0, bestDy = 0;
    float bestC = -2.0f;
    for (int dy = -12; dy <= 12; dy += 2) {
        for (int dx = -16; dx <= 16; dx += 2) {
            const float n = evalNcc(dx, dy, 2);
            if (n > bestC) { bestC = n; bestDx = dx; bestDy = dy; }
        }
    }
    int globDx = bestDx, globDy = bestDy;
    float globF = -2.0f;
    const int xLo = (bestDx - 2 < -16) ? -16 : (bestDx - 2);
    const int xHi = (bestDx + 2 >  16) ?  16 : (bestDx + 2);
    const int yLo = (bestDy - 2 < -12) ? -12 : (bestDy - 2);
    const int yHi = (bestDy + 2 >  12) ?  12 : (bestDy + 2);
    for (int dy = yLo; dy <= yHi; ++dy) {
        for (int dx = xLo; dx <= xHi; ++dx) {
            const float n = evalNcc(dx, dy, 1);
            if (n > globF) { globF = n; globDx = dx; globDy = dy; }
        }
    }
    /* Always search local [-3..+3] neighborhood around (0,0) at full step=1 resolution so
     * coarse step=2 aliasing on periodic lines can NEVER teleport an already-locked lens! */
    int locDx = 0, locDy = 0;
    float locF = -2.0f;
    for (int dy = -3; dy <= 3; ++dy) {
        for (int dx = -3; dx <= 3; ++dx) {
            const float n = evalNcc(dx, dy, 1);
            if (n > locF) { locF = n; locDx = dx; locDy = dy; }
        }
    }
    const float zeroN = evalNcc(0, 0, 1);
    int fDx = locDx, fDy = locDy;
    float bestF = locF;
    const bool farJump = (abs(globDx) > 3 || abs(globDy) > 3);
    if (!farJump) {
        if (globF > bestF) { bestF = globF; fDx = globDx; fDy = globDy; }
    } else if (locF < 0.48f ? (globF > locF + 0.04f) : (globF >= locF + 0.14f)) {
        bestF = globF; fDx = globDx; fDy = globDy;
    }
    if (bestF < zeroN) {
        bestF = zeroN; fDx = 0; fDy = 0;
    }
    if (bestNccOut) *bestNccOut = bestF;
    if (zeroNccOut) *zeroNccOut = zeroN;
    if (bestF < 0.35f) return false;

    float subX = static_cast<float>(fDx);
    float subY = static_cast<float>(fDy);
    if (fDx > -16 && fDx < 16) {
        const float nl = evalNcc(fDx - 1, fDy, 1);
        const float nr = evalNcc(fDx + 1, fDy, 1);
        const float den = nl - 2.0f * bestF + nr;
        if (den < -1e-4f) subX += fminf(fmaxf(0.5f * (nl - nr) / den, -0.5f), 0.5f);
    }
    if (fDy > -12 && fDy < 12) {
        const float nu = evalNcc(fDx, fDy - 1, 1);
        const float nd = evalNcc(fDx, fDy + 1, 1);
        const float den = nu - 2.0f * bestF + nd;
        if (den < -1e-4f) subY += fminf(fmaxf(0.5f * (nu - nd) / den, -0.5f), 0.5f);
    }
    outDx = subX / static_cast<float>(kGW);
    outDy = subY / static_cast<float>(kGH);
    return true;
}

/* Multi-Scale Sobel-Gradient NCC (~3.2ms): measures exact optical scale ratio mismatch (bestScaleMult in [0.80..1.24])
 * between simultaneous Dual-IFE lenses so zooming UP (0.6x->1x and 1x->3.2x) has ZERO 'small-to-big' FOV jump! */
static bool estimateOpticalScaleNcc(const uint8_t *refY, uint32_t refW, uint32_t refH, float nomRelScale,
                                    const uint8_t *curY, uint32_t curW, uint32_t curH, size_t curStride,
                                    float &outScaleMult, float &outBestNcc)
{
    outScaleMult = 1.0f; outBestNcc = 0.0f;
    if (!refY || !curY || refW < 256u || refH < 192u || curW < 256u || curH < 192u || curStride < curW) return false;
    static constexpr int kGW = 64;
    static constexpr int kGH = 48;
    float sCur[kGW * kGH], bCur[kGW * kGH], cxG[kGW * kGH] = {}, cyG[kGW * kGH] = {};
    for (int gy = 0; gy < kGH; ++gy) {
        const uint32_t cy = (static_cast<uint32_t>(gy) * curH + (kGH / 2u)) / kGH;
        const uint8_t *cRow = curY + static_cast<size_t>(cy) * curStride;
        for (int gx = 0; gx < kGW; ++gx) {
            const uint32_t cx = (static_cast<uint32_t>(gx) * curW + (kGW / 2u)) / kGW;
            sCur[gy * kGW + gx] = static_cast<float>(cRow[cx]);
        }
    }
    for (int gy = 0; gy < kGH; ++gy) {
        const int y0 = (gy > 0) ? (gy - 1) : 0, y2 = (gy + 1 < kGH) ? (gy + 1) : (kGH - 1);
        for (int gx = 0; gx < kGW; ++gx) {
            const int x0 = (gx > 0) ? (gx - 1) : 0, x2 = (gx + 1 < kGW) ? (gx + 1) : (kGW - 1);
            bCur[gy * kGW + gx] = (sCur[y0*kGW+x0]+sCur[y0*kGW+gx]+sCur[y0*kGW+x2]+
                                   sCur[gy*kGW+x0]+sCur[gy*kGW+gx]+sCur[gy*kGW+x2]+
                                   sCur[y2*kGW+x0]+sCur[y2*kGW+gx]+sCur[y2*kGW+x2]) * (1.0f / 9.0f);
        }
    }
    for (int y = 1; y < kGH - 1; ++y) {
        for (int x = 1; x < kGW - 1; ++x) {
            const int i = y * kGW + x;
            cxG[i] = -bCur[i-kGW-1]+bCur[i-kGW+1]-2.0f*bCur[i-1]+2.0f*bCur[i+1]-bCur[i+kGW-1]+bCur[i+kGW+1];
            cyG[i] = -bCur[i-kGW-1]-2.0f*bCur[i-kGW]-bCur[i-kGW+1]+bCur[i+kGW-1]+2.0f*bCur[i+kGW]+bCur[i+kGW+1];
        }
    }

    auto evalScale = [&](float scMult) -> float {
        const float sc = fmaxf(nomRelScale * scMult, 1.0f);
        const float winW = static_cast<float>(refW) / sc;
        const float winH = static_cast<float>(refH) / sc;
        const float rx0  = 0.5f * (static_cast<float>(refW) - winW);
        const float ry0  = 0.5f * (static_cast<float>(refH) - winH);
        float sRef[kGW * kGH], bRef[kGW * kGH], rxG[kGW * kGH] = {}, ryG[kGW * kGH] = {};
        for (int gy = 0; gy < kGH; ++gy) {
            const float fy = ry0 + (static_cast<float>(gy) + 0.5f) * winH / static_cast<float>(kGH);
            int iy = static_cast<int>(fy);
            if (iy < 0) iy = 0; else if (iy >= static_cast<int>(refH) - 1) iy = static_cast<int>(refH) - 2;
            const float ty = fy - static_cast<float>(iy);
            const uint8_t *r0 = refY + static_cast<size_t>(iy) * refW, *r1 = r0 + refW;
            for (int gx = 0; gx < kGW; ++gx) {
                const float fx = rx0 + (static_cast<float>(gx) + 0.5f) * winW / static_cast<float>(kGW);
                int ix = static_cast<int>(fx);
                if (ix < 0) ix = 0; else if (ix >= static_cast<int>(refW) - 1) ix = static_cast<int>(refW) - 2;
                const float tx = fx - static_cast<float>(ix);
                const float top = static_cast<float>(r0[ix]) * (1.0f - tx) + static_cast<float>(r0[ix + 1]) * tx;
                const float bot = static_cast<float>(r1[ix]) * (1.0f - tx) + static_cast<float>(r1[ix + 1]) * tx;
                sRef[gy * kGW + gx] = top * (1.0f - ty) + bot * ty;
            }
        }
        for (int gy = 0; gy < kGH; ++gy) {
            const int y0 = (gy > 0) ? (gy - 1) : 0, y2 = (gy + 1 < kGH) ? (gy + 1) : (kGH - 1);
            for (int gx = 0; gx < kGW; ++gx) {
                const int x0 = (gx > 0) ? (gx - 1) : 0, x2 = (gx + 1 < kGW) ? (gx + 1) : (kGW - 1);
                bRef[gy * kGW + gx] = (sRef[y0*kGW+x0]+sRef[y0*kGW+gx]+sRef[y0*kGW+x2]+
                                       sRef[gy*kGW+x0]+sRef[gy*kGW+gx]+sRef[gy*kGW+x2]+
                                       sRef[y2*kGW+x0]+sRef[y2*kGW+gx]+sRef[y2*kGW+x2]) * (1.0f / 9.0f);
            }
        }
        for (int y = 1; y < kGH - 1; ++y) {
            for (int x = 1; x < kGW - 1; ++x) {
                const int i = y * kGW + x;
                rxG[i] = -bRef[i-kGW-1]+bRef[i-kGW+1]-2.0f*bRef[i-1]+2.0f*bRef[i+1]-bRef[i+kGW-1]+bRef[i+kGW+1];
                ryG[i] = -bRef[i-kGW-1]-2.0f*bRef[i-kGW]-bRef[i-kGW+1]+bRef[i+kGW-1]+2.0f*bRef[i+kGW]+bRef[i+kGW+1];
            }
        }
        float peak = -2.0f;
        for (int dy = -9; dy <= 9; dy += 2) {
            for (int dx = -11; dx <= 11; dx += 2) {
                float dot = 0.0f, nr = 0.0f, nc = 0.0f;
                for (int y = 11; y < kGH - 11; y += 2) {
                    const int rRow = y * kGW, cRow = (y + dy) * kGW + dx;
                    for (int x = 13; x < kGW - 13; x += 2) {
                        const float ax = rxG[rRow+x], ay = ryG[rRow+x], bx = cxG[cRow+x], by = cyG[cRow+x];
                        dot += ax * bx + ay * by; nr += ax * ax + ay * ay; nc += bx * bx + by * by;
                    }
                }
                const float den = sqrtf(nr * nc);
                if (den > 500.0f) {
                    const float n = dot / den;
                    if (n > peak) peak = n;
                }
            }
        }
        return peak;
    };

    float bestSc = 1.0f, bestN = -2.0f;
    for (int i = -4; i <= 5; ++i) {
        const float sc = 1.0f + static_cast<float>(i) * 0.04f; /* 0.84 .. 1.20 */
        const float n = evalScale(sc);
        if (n > bestN) { bestN = n; bestSc = sc; }
    }
    if (bestN < 0.36f) return false;
    const float nl = evalScale(bestSc - 0.02f);
    const float nr = evalScale(bestSc + 0.02f);
    float fineSc = bestSc;
    const float den = nl - 2.0f * bestN + nr;
    if (den < -1e-4f) {
        fineSc += fminf(fmaxf(0.5f * (nl - nr) / den, -0.5f), 0.5f) * 0.02f;
    } else if (nl > bestN && nl >= nr) {
        fineSc = bestSc - 0.02f; bestN = nl;
    } else if (nr > bestN) {
        fineSc = bestSc + 0.02f; bestN = nr;
    }
    outScaleMult = fineSc;
    outBestNcc = bestN;
    return true;
}

/* Fast scale-matched center crop-upscale of outgoing NV12 frame into gFadePrevY/UV (<1.4ms) */
static void buildZoomedFadeSnapshot(const uint8_t *srcY, const uint8_t *srcUV, uint32_t sw, uint32_t sh,
                                    float relScale, uint32_t dw, uint32_t dh,
                                    std::vector<uint8_t> &dstY, std::vector<uint8_t> &dstUV)
{
    dstY.resize(static_cast<size_t>(dw) * dh);
    dstUV.resize(static_cast<size_t>(dw) * (dh / 2u));
    const float sc = fmaxf(relScale, 1.0f);
    const float winW = static_cast<float>(sw) / sc;
    const float winH = static_cast<float>(sh) / sc;
    const float x0 = 0.5f * (static_cast<float>(sw) - winW);
    const float y0 = 0.5f * (static_cast<float>(sh) - winH);
    const uint32_t stepX = static_cast<uint32_t>((winW / static_cast<float>(dw)) * 65536.0f);
    const uint32_t startX = static_cast<uint32_t>(x0 * 65536.0f);
    for (uint32_t r = 0; r < dh; ++r) {
        const uint32_t sy = static_cast<uint32_t>(y0 + (static_cast<float>(r) + 0.5f) * winH / static_cast<float>(dh));
        const uint8_t *sRow = srcY + static_cast<size_t>(sy < sh ? sy : (sh - 1u)) * sw;
        uint8_t *dRow = dstY.data() + static_cast<size_t>(r) * dw;
        uint32_t fx = startX;
        for (uint32_t c = 0; c < dw; ++c) {
            const uint32_t sx = fx >> 16;
            dRow[c] = sRow[sx < sw ? sx : (sw - 1u)];
            fx += stepX;
        }
    }
    const uint32_t sh2 = sh / 2u, dh2 = dh / 2u, sw2 = sw / 2u, dw2 = dw / 2u;
    const uint32_t stepU = static_cast<uint32_t>(((winW * 0.5f) / static_cast<float>(dw2)) * 65536.0f);
    const uint32_t startU = static_cast<uint32_t>((x0 * 0.5f) * 65536.0f);
    for (uint32_t r = 0; r < dh2; ++r) {
        const uint32_t sy = static_cast<uint32_t>(y0 * 0.5f + (static_cast<float>(r) + 0.5f) * (winH * 0.5f) / static_cast<float>(dh2));
        const uint8_t *sRow = srcUV + static_cast<size_t>(sy < sh2 ? sy : (sh2 - 1u)) * sw;
        uint8_t *dRow = dstUV.data() + static_cast<size_t>(r) * dw;
        uint32_t fx = startU;
        for (uint32_t c = 0; c < dw2; ++c) {
            const uint32_t sx = (fx >> 16);
            const uint32_t idx = (sx < sw2 ? sx : (sw2 - 1u)) * 2u;
            dRow[c * 2u]     = sRow[idx];
            dRow[c * 2u + 1u] = sRow[idx + 1u];
            fx += stepU;
        }
    }
}

static inline void blendPlaneNeon(uint8_t *dst, size_t dstStride, const uint8_t *prev,
                                  uint32_t w, uint32_t h, uint16_t alpha256)
{
    const uint16_t inv = static_cast<uint16_t>(256u - alpha256);
    const uint8x8_t va = vdup_n_u8(static_cast<uint8_t>(alpha256));
    const uint8x8_t vb = vdup_n_u8(static_cast<uint8_t>(inv));
    for (uint32_t r = 0; r < h; ++r) {
        uint8_t *d = dst + static_cast<size_t>(r) * dstStride;
        const uint8_t *p = prev + static_cast<size_t>(r) * w;
        uint32_t x = 0;
        for (; x + 16u <= w; x += 16u) {
            uint8x16_t vd = vld1q_u8(d + x);
            uint8x16_t vp = vld1q_u8(p + x);
            uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(vd), va), vget_low_u8(vp), vb);
            uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(vd), va), vget_high_u8(vp), vb);
            vst1q_u8(d + x, vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8)));
        }
        for (; x < w; ++x) {
            d[x] = static_cast<uint8_t>((static_cast<uint32_t>(d[x]) * alpha256 +
                                         static_cast<uint32_t>(p[x]) * inv) >> 8);
        }
    }
}

static inline float camOpticalCrop(uint32_t cid)
{
    if (cid == 0u) return gDynCropWide.load(std::memory_order_acquire);
    if (cid == 2u) return gDynCropUw.load(std::memory_order_acquire);
    if (cid == 3u) return gDynCropTele.load(std::memory_order_acquire);
    return 1.0f;
}

static inline void saveCur3ALocked(int pipeIdx, int camId, float lastLuma = 0.0f)
{
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(HOUJI_CAM_MAX_PIPES) || camId < 0 || camId >= 4) return;
    const auto &s = gIsp[pipeIdx].state3A();
    if (s.camId == static_cast<uint32_t>(camId) && s.frameIdx >= 2u && s.curExp > 0u) {
        gSaved3A[camId].valid = true;
        gSaved3A[camId].curExp = s.curExp;
        gSaved3A[camId].curAgain = s.curAgain;
        gSaved3A[camId].curFll = s.curFll;
        gSaved3A[camId].wbR = s.wbR;
        gSaved3A[camId].wbB = s.wbB;
        gSaved3A[camId].cct = s.cct;
        gSaved3A[camId].digitalGain = s.digitalGain;
        if (camId != 1 && lastLuma > 0.02f && lastLuma < 0.98f) {
            const auto &t = HoujiIsp::camTuning(static_cast<uint32_t>(camId));
            const float agX = static_cast<float>(s.curAgain) / static_cast<float>(t.gainUnity ? t.gainUnity : 1u);
            const float baseFll = (s.baseFll > 0u) ? static_cast<float>(s.baseFll) : 2776.0f;
            /* Normalize to target 0.22 luma so unconverged frames NEVER bias outgoing scene EV! */
            const float lumaCorr = fminf(fmaxf(0.22f / lastLuma, 0.25f), 4.0f);
            const float relEv = (static_cast<float>(s.curExp) / baseFll) * agX * s.digitalGain * lumaCorr /
                                camApertureScale(static_cast<uint32_t>(camId));
            if (relEv > 0.001f && relEv < 200.0f) gLastSceneEv = relEv;
            gLastSceneLuma = lastLuma;
        }
    }
}

/* Synchronized Back-Triple frame clock so secondary started streams stay live with matching PTS
 * (prevents BWGraph _waitForStartOrCommitToComplete watchdog timeout while single VFE-Lite0 serves gWantedCam). */
static pthread_mutex_t       gSyncClockLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t        gSyncClockCond = PTHREAD_COND_INITIALIZER;
static uint64_t              gSyncClockSeq  = 0u;
static CMTime                gSyncClockPts  = kCMTimeInvalid;
static CMTime                gLastMasterPts = kCMTimeInvalid;
static int                   gSyncClockCam  = -1;
static inline void wakeSyncWaiters()
{
    pthread_mutex_lock(&gSyncClockLock);
    pthread_cond_broadcast(&gSyncClockCond);
    pthread_mutex_unlock(&gSyncClockLock);
}

static HoujiCamClient *ensureHwClientLocked()
{
    if (!gHwClient) {
        gHwClient = houji_cam_open();
        if (gHwClient) {
            houji_cam_get_caps(gHwClient, &gHwCaps);
            camLog("connected HoujiCamera IOService: cams=%u slots=%u x %u MiB tables=%u",
                   gHwCaps.camCount, gHwCaps.slotCount, gHwCaps.slotBytes >> 20, gHwCaps.tablesLoaded);
        } else {
            camLog("ERROR: houji_cam_open() failed!");
        }
    }
    if (!gIspInited) {
        gIspInited = true;
        uint32_t lutOk = 0u;
        for (uint32_t p = 0u; p < HOUJI_CAM_MAX_PIPES; ++p) {
            gIsp[p].init(true /* Adreno 750 Metal Compute ISP */);
        }
        if (gHwClient) {
            for (uint32_t c = 0u; c < HOUJI_CAM_MAX_CAMS; ++c) {
                HoujiCamToneLut tl = {};
                if (houji_cam_get_tone_lut(gHwClient, c, &tl)) {
                    for (uint32_t p = 0u; p < HOUJI_CAM_MAX_PIPES; ++p) {
                        gIsp[p].setToneLut(c, tl.lut, tl.count);
                    }
                    lutOk++;
                }
            }
        }
        camLog("Dual-IFE ISP initialized (metal=%d/%d, toneLuts=%u/4, slots=%u)",
               gIsp[0].isMetalActive() ? 1 : 0, gIsp[1].isMetalActive() ? 1 : 0, lutOk, gHwCaps.slotCount);
    }
    return gHwClient;
}

static void requestDualIfePrewarm(int targetCid, double holdSec = 2.6)
{
    if (targetCid != 0 && targetCid != 2 && targetCid != 3) return;
    const int curW = gWantedCam.load(std::memory_order_acquire);
    if (curW == 1 || curW < 0 || targetCid == curW) return;
    const double exp = CFAbsoluteTimeGetCurrent() + holdSec;
    gPrewarmExpireSec.store(exp, std::memory_order_release);
    const int prevPre = gPrewarmCam.exchange(targetCid, std::memory_order_acq_rel);
    if (prevPre != targetCid) {
        pthread_mutex_lock(&gHwLock);
        /* If another stale companion occupies the second pipe, wake it so targetCid gets the pipe immediately */
        for (int p = 0; p < static_cast<int>(HOUJI_CAM_MAX_PIPES); ++p) {
            if (gPipeCam[p] >= 0 && gPipeCam[p] != curW && gPipeCam[p] != targetCid && gHwClient) {
                houji_cam_abort_wait_pipe(gHwClient, static_cast<uint32_t>(p));
            }
        }
        pthread_mutex_unlock(&gHwLock);
        wakeSyncWaiters();
    }
}

/* ---- Per-stream and device derived storage ---- */
struct CamStreamSpec {
    uint32_t    camId;
    const char *portTypeSym;
    const char *portTypeFallback;
    const char *sensorIdStr;   /* Matches D73/CameraSetup.plist DefaultSensorIDs */
    const char *uniqueId;
    uint32_t    nativeW;
    uint32_t    nativeH;
    float       fovDeg;
    float       baseZoom;
    float       fNumber;
    float       focalLengthMm;
    float       pixelSizeUm;
    uint32_t    minFocusDistMm;
    bool        hasAf;
    bool        hasFlash;
};

/* Genuine Xiaomi 14 (houji) Leica Summilux quad-camera physical parameters:
 *   cam0 Wide (OVX9000):     23mm eq., 6.76mm EFL, f/1.6, 1.20um native, baseZoom=23/14=1.6429
 *   cam1 Front (OV32B40):    22mm eq., 2.71mm EFL, f/2.0, 0.70um native, baseZoom=1.0
 *   cam2 UltraWide (S5KJN1): 14mm eq., 1.86mm EFL, f/2.2, 0.64um native, baseZoom=1.0
 *   cam3 Telephoto (S5KJN1): 75mm eq. (M08 1.256x), 9.00mm EFL, f/2.0, 0.64um, baseZoom=75/14=5.3571 */
static const CamStreamSpec kCamSpecs[4] = {
    { 0u, "kFigCapturePortType_BackFacingCamera",          "PortTypeBack",          "0x0803", "com.apple.avfoundation.avcapturedevice.built-in_video:0", 4096u, 3072u,  75.0f, 1.6429f, 1.6f, 6.76f, 1.200f, 100u, true,  true  },
    { 1u, "kFigCapturePortType_FrontFacingCamera",         "PortTypeFront",         "0x0714", "com.apple.avfoundation.avcapturedevice.built-in_video:1", 3264u, 2448u,  76.0f, 1.0000f, 2.0f, 2.71f, 0.700f, 200u, false, false },
    { 2u, "kFigCapturePortType_BackFacingSuperWideCamera", "PortTypeBackSuperWide", "0x0633", "com.apple.avfoundation.avcapturedevice.built-in_video:5", 4080u, 3072u, 108.0f, 1.0000f, 2.2f, 1.86f, 0.640f, 100u, false, false },
    { 3u, "kFigCapturePortType_BackFacingTelephotoCamera", "PortTypeBackTelephoto", "0x0713", "com.apple.avfoundation.avcapturedevice.built-in_video:2", 4080u, 3072u,  27.6f, 5.3571f, 2.0f, 9.00f, 0.640f, 100u, true,  false },
};

typedef void (^PixelBufHandlerBlock)(CVPixelBufferRef pb, CMTime pts);

struct HoujiStreamStorage {
    uint32_t               camId;
    FigCaptureStreamRef    selfRef;
    pthread_mutex_t        lock;
    bool                   invalidated;
    bool                   running;
    bool                   stopFlag;
    bool                   stillRequested;
    bool                   slaveStreamingEnabled;
    pthread_t              thread;
    bool                   threadAlive;

    int32_t                formatIndex;
    float                  minFps;
    float                  maxFps;
    float                  zoomFactor;
    float                  torchLevel;
    int32_t                flashMode;
    float                  exposureBias;
    float                  lensPosition; /* 0.0 (near/macro) .. 1.0 (infinity) */
    float                  focusRoi[4];
    bool                   hasFocusRoi;

    void                  *propsDict;       /* retained NSMutableDictionary* */
    void                  *formatsArray;    /* retained NSArray* */
    void                  *outputConfigs;   /* retained NSMutableDictionary* */
    void                  *outputHandlers;  /* retained NSMutableDictionary* */
    void                  *outputsEnabled;  /* retained NSMutableDictionary* */
    void                  *supportedProps;  /* retained NSDictionary* */
    void                  *stillReqDict;    /* retained NSDictionary* from StillImageCaptureNow */
    void                  *lastMetaDict;    /* retained NSDictionary* for addAttachmentsToSampleBuffer */
    void                  *loggedUnknowns;  /* retained NSMutableSet* */
    uint32_t               unknownPropLogs;
};

struct HoujiSyncGroupStorage {
    void                  *streamsArray;    /* retained NSArray* of FigCaptureStreamRef */
    void                  *activeStreams;   /* retained NSArray* */
    void                  *masterStream;    /* unretained/retained */
    void                  *propsDict;       /* retained NSMutableDictionary* */
    void                  *supportedProps;  /* retained NSDictionary* */
    void                  *loggedUnknowns;  /* retained NSMutableSet* */
};

struct HoujiDeviceStorage {
    pthread_mutex_t        lock;
    bool                   invalidated;
    FigCaptureStreamRef    streams[4];
    FigCaptureSyncGroupRef backSyncGroup;
    void                  *streamsArray;    /* retained NSArray* */
    void                  *syncGroupsArray; /* retained NSArray* */
    void                  *propsDict;       /* retained NSMutableDictionary* */
    void                  *supportedProps;  /* retained NSDictionary* */
    void                  *loggedUnknowns;  /* retained NSMutableSet* */
    uint32_t               unknownPropLogs;
};

/* ---- Build D73-compatible SupportedFormatsArray matching AVCaptureSession.plist FigCaptureStreamFormats ---- */
static NSArray *buildSupportedFormatsForCam(uint32_t camId)
{
    const CamStreamSpec &sp = kCamSpecs[camId];
    struct FmtEntry {
        uint32_t sensorW, sensorH;
        uint32_t fesW, fesH;
        float    maxFps;
        bool     binned;
        bool     sifr;
        uint32_t sifrBin;
    };

    const uint32_t bin240H = (camId == 0u) ? 1192u : 1188u;
    const FmtEntry backEntries[] = {
        /* Photo main + FES/Depth/NonSIFR/FullFOV companions */
        { 4224u, 3024u,    0u,    0u,  60.0f, false, true,  1u }, /* Photo */
        { 4224u, 3024u, 2464u, 1764u,  30.0f, false, true,  1u }, /* Photo FES / Video-FullSensor-FES-30 */
        { 4224u, 3024u, 1920u, 1440u,  60.0f, false, true,  1u }, /* Photo Depth companion */
        { 4224u, 3024u,    0u,    0u,  60.0f, false, false, 0u }, /* Photo NonSIFR */
        { 4224u, 3024u,    0u,    0u,  60.0f, false, true,  2u }, /* Video-FullFOV-60 / ActionCam 60 */
        { 4224u, 3024u,    0u,    0u,  30.0f, false, true,  2u }, /* ActionCam 30 companion */
        { 4224u, 3024u, 2464u, 1764u,  30.0f, false, true,  2u }, /* Video-FullSensor-FES-30 SIFR2 */
        { 4224u, 3024u, 1440u, 1080u,  60.0f, false, true,  2u }, /* Video-4by3-Low-Resolution */
        { 4224u, 3024u, 2464u, 1764u,  60.0f, false, true,  2u }, /* Video-4by3-Medium-Resolution */
        /* 16:9 Video 30/60/FES/120 */
        { 4224u, 2640u,    0u,    0u,  30.0f, false, true,  2u }, /* Video-30 */
        { 4224u, 2640u,    0u,    0u,  60.0f, false, true,  2u }, /* Video-60 */
        { 4224u, 2640u, 2464u, 1540u,  60.0f, false, true,  2u }, /* Video-FES-60 */
        { 4224u, 2384u, 2464u, 1386u,  30.0f, false, true,  2u }, /* Video-30 Depth companion */
        { 4224u, 2384u, 2112u, 1188u, 120.0f, false, false, 0u }, /* Video-120 */
        /* Binned 60/240 */
        { 2112u, 1512u,    0u,    0u,  60.0f, true,  false, 0u }, /* Video-Binned-60 */
        { 2112u, 1512u, 1440u, 1080u,  60.0f, true,  false, 0u }, /* Video-Binned-FES-60 */
        { 2112u, bin240H,  0u,    0u, 240.0f, true,  false, 0u }, /* Video-Binned-240 */
        { 2112u, bin240H, 1536u, 864u, 240.0f, true, false, 0u }, /* Video-Binned-FES-240 */
    };
    const FmtEntry frontEntries[] = {
        { 4032u, 3024u,    0u,    0u,  60.0f, false, true,  1u }, /* Photo */
        { 4032u, 3024u,    0u,    0u,  60.0f, false, false, 0u }, /* Photo NonSIFR */
        { 4032u, 3024u, 2112u, 1584u,  60.0f, false, true,  1u }, /* Photo FES / Video-4by3-Medium-Resolution */
        { 4032u, 3024u, 1656u, 1242u,  60.0f, false, true,  1u }, /* Photo Depth companion */
        { 4032u, 3024u, 2112u, 1584u,  30.0f, false, true,  1u }, /* Video-FullSensor-FES-30 */
        { 4032u, 3024u, 1136u,  852u,  60.0f, false, false, 0u }, /* Video-4by3-Low-Resolution */
        { 4032u, 2528u,    0u,    0u,  30.0f, false, true,  1u }, /* Video-30 */
        { 4032u, 2528u,    0u,    0u,  60.0f, false, false, 0u }, /* Video-60 */
        { 4032u, 2528u, 2112u, 1320u,  60.0f, false, false, 0u }, /* Video-FES-60 */
        { 2016u, 1512u,    0u,    0u,  60.0f, true,  true,  2u }, /* Video-4by3-Binned-60 */
        { 2016u, 1512u, 1440u, 1080u,  60.0f, true,  true,  2u }, /* Video-4by3-Binned-FES-60 */
        { 2016u, 1136u,    0u,    0u, 120.0f, true,  false, 0u }, /* Video-Binned-120 */
        { 2016u, 1136u, 1536u,  864u, 120.0f, true,  false, 0u }, /* Video-Binned-FES-120 */
        { 2016u, 1136u,    0u,    0u,  60.0f, true,  true,  2u }, /* Video-Binned-SIFR-60 */
        { 2016u, 1136u, 1536u,  864u,  60.0f, true,  true,  2u }, /* Video-Binned-FES-SIFR-60 */
    };
    const FmtEntry *entries = (camId == 1u) ? frontEntries : backEntries;
    const size_t entryCount = (camId == 1u) ? (sizeof(frontEntries) / sizeof(frontEntries[0]))
                                            : (sizeof(backEntries) / sizeof(backEntries[0]));

    NSString *kFmtDesc   = symStr("kFigSupportedFormat_FormatDescription", @"FormatDescription");
    NSString *kMinFps    = symStr("kFigSupportedFormat_VideoMinFrameRate", @"VideoMinFrameRate");
    NSString *kMaxFps    = symStr("kFigSupportedFormat_VideoMaxFrameRate", @"VideoMaxFrameRate");
    NSString *kMaxW      = symStr("kFigSupportedFormat_VideoMaxWidth", @"VideoMaxWidth");
    NSString *kMaxH      = symStr("kFigSupportedFormat_VideoMaxHeight", @"VideoMaxHeight");
    NSString *kFov       = symStr("kFigSupportedFormat_VideoFieldOfView", @"VideoFieldOfView");
    NSString *kBinned    = symStr("kFigSupportedFormat_VideoIsBinned", @"VideoIsBinned");
    NSString *kScale     = symStr("kFigSupportedFormat_VideoScaleFactor", @"VideoScaleFactor");
    NSString *kMinInt    = symStr("kFigSupportedFormat_VideoMinIntegrationTime", @"VideoMinIntegrationTime");
    NSString *kMaxInt    = symStr("kFigSupportedFormat_VideoMaxIntegrationTime", @"VideoMaxIntegrationTime");
    NSString *kOutPrim   = symStr("kFigCaptureStreamVideoOutputID_PrimaryScaler", @"PrimaryScaler");
    NSString *kOutSec    = symStr("kFigCaptureStreamVideoOutputID_SecondaryScaler", @"SecondaryScaler");
    NSString *kOutTap    = symStr("kFigCaptureStreamVideoOutputID_IntermediateTap", @"IntermediateTap");
    NSString *kOutRaw    = symStr("kFigCaptureStreamVideoOutputID_Raw", @"Raw");
    NSString *kOutStill  = symStr("kFigCaptureStreamVideoOutputID_StillImage", @"StillImage");
    NSString *kOutStillTap = symStr("kFigCaptureStreamVideoOutputID_StillImageIntermediateTap", @"StillImageIntermediateTap");
    NSString *kOutStillRaw = symStr("kFigCaptureStreamVideoOutputID_StillImageRaw", @"StillImageRaw");
    NSString *kNatW      = symStr("kFigCaptureStreamVideoOutputKey_NativeWidth", @"NativeWidth");
    NSString *kNatH      = symStr("kFigCaptureStreamVideoOutputKey_NativeHeight", @"NativeHeight");
    NSString *kSupPix    = symStr("kFigCaptureStreamVideoOutputKey_SupportedPixelFormats", @"SupportedPixelFormats");
    NSString *kMinSc     = symStr("kFigCaptureStreamVideoOutputKey_MinScaleFactor", @"MinScaleFactor");
    NSString *kMaxSc     = symStr("kFigCaptureStreamVideoOutputKey_MaxScaleFactor", @"MaxScaleFactor");
    NSString *kMaxDn     = symStr("kFigCaptureStreamVideoOutputKey_MaxDownscaleFactor", @"MaxDownscaleFactor");
    NSString *kOutAlign  = symStr("kFigCaptureStreamVideoOutputKey_OutputWidthAlignmentRequirement", @"OutputWidthAlignmentRequirement");
    NSString *kGdcSup    = symStr("kFigCaptureStreamVideoScalerOutputKey_GeometricDistortionCorrectionSupported", @"GeometricDistortionCorrectionSupported");
    NSString *kStabSup   = symStr("kFigCaptureStreamVideoScalerOutputKey_StabilizationSupported", @"StabilizationSupported");
    NSString *kNatWGdc   = symStr("kFigCaptureStreamVideoOutputKey_NativeWidthPostGeometricDistortionCorrection", @"NativeWidthPostGeometricDistortionCorrection");
    NSString *kNatHGdc   = symStr("kFigCaptureStreamVideoOutputKey_NativeHeightPostGeometricDistortionCorrection", @"NativeHeightPostGeometricDistortionCorrection");
    NSString *kFaceSup   = symStr("kFigCaptureStreamVideoOutputKey_FaceTrackingSupported", @"FaceTrackingSupported");
    NSString *kSupOuts   = symStr("kFigCaptureStreamVideoFormatKey_SupportedOutputs", @"SupportedOutputs");
    NSString *kSensW     = symStr("kFigCaptureStreamVideoFormatKey_SensorWidth", @"SensorWidth");
    NSString *kSensH     = symStr("kFigCaptureStreamVideoFormatKey_SensorHeight", @"SensorHeight");
    NSString *kFesW      = symStr("kFigCaptureStreamVideoFormatKey_FrontEndScalerOutputWidth", @"FrontEndScalerOutputWidth");
    NSString *kFesH      = symStr("kFigCaptureStreamVideoFormatKey_FrontEndScalerOutputHeight", @"FrontEndScalerOutputHeight");
    NSString *kSifrEn    = symStr("kFigCaptureStreamVideoFormatKey_SIFREnabled", @"SIFREnabled");
    NSString *kSifrBin   = symStr("kFigCaptureStreamVideoFormatKey_SIFRBinningFactor", @"SIFRBinningFactor");
    NSString *kHdrMode   = symStr("kFigCaptureStreamVideoFormatKey_SensorHDRMode", @"SensorHDRMode");
    NSString *kRawPixFmt = symStr("kFigCaptureStreamVideoFormatKey_SensorRawPixelFormat", @"SensorRawPixelFormat");
    NSString *kIsoBase   = symStr("kFigCaptureStreamVideoFormatKey_ISOBase", @"ISOBase");
    NSString *kMaxGain   = symStr("kFigCaptureStreamVideoFormatKey_DefaultAEMaxGain", @"DefaultAEMaxGain");
    NSString *kBinH      = symStr("kFigSupportedFormat_VideoBinningFactorHorizontal", @"VideoBinningFactorHorizontal");
    NSString *kBinV      = symStr("kFigSupportedFormat_VideoBinningFactorVertical", @"VideoBinningFactorVertical");

    NSArray *pixFmts = @[ @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
                          @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) ];
    /* 22G100 BWPhotonicEngineNode.sensorRawInput strictly requires 'bvc8' (0x62766338) or 'bxc8' (0x62786338),
     * both of which satisfy _FigCapturePixelFormatIsVersatileRaw and allow [any width] x [any height] on StillImageRaw. */
    static constexpr OSType kPixelFormatVersatileBayerUncomp = 0x62766338u; /* 'bvc8' */
    static constexpr OSType kPixelFormatVersatileBayerComp   = 0x62786338u; /* 'bxc8' */
    NSArray *rawPixFmts = @[ @(kPixelFormatVersatileBayerUncomp),
                             @(kPixelFormatVersatileBayerComp),
                             @(kCVPixelFormatType_16VersatileBayer),
                             @(kCVPixelFormatType_14Bayer_RGGB),
                             @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ];
    NSMutableArray *arr = [NSMutableArray array];
    for (size_t i = 0; i < entryCount; ++i) {
        const FmtEntry &e = entries[i];
        const uint32_t outW = e.fesW ? e.fesW : e.sensorW;
        const uint32_t outH = e.fesH ? e.fesH : e.sensorH;
        CMVideoFormatDescriptionRef fdesc = nullptr;
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                       kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                       static_cast<int32_t>(outW), static_cast<int32_t>(outH),
                                       nullptr, &fdesc);
        NSDictionary *outInfo = @{
            kNatW: @(outW),
            kNatH: @(outH),
            kNatWGdc: @(outW),
            kNatHGdc: @(outH),
            kSupPix: pixFmts,
            kMinSc: @1.0f,
            kMaxSc: @8.0f,
            kMaxDn: @8.0f,
            kOutAlign: @16,
            kGdcSup: @YES,
            kStabSup: @YES,
            kFaceSup: @YES,
        };
        NSDictionary *stillOutInfo = @{
            kNatW: @(e.sensorW),
            kNatH: @(e.sensorH),
            kNatWGdc: @(e.sensorW),
            kNatHGdc: @(e.sensorH),
            kSupPix: pixFmts,
            kMinSc: @1.0f,
            kMaxSc: @8.0f,
            kMaxDn: @8.0f,
            kOutAlign: @16,
            kGdcSup: @YES,
            kStabSup: @YES,
            kFaceSup: @YES,
        };
        NSDictionary *rawOutInfo = @{
            kNatW: @(e.sensorW),
            kNatH: @(e.sensorH),
            kSupPix: rawPixFmts,
            kMinSc: @1.0f,
            kMaxSc: @1.0f,
            kMaxDn: @1.0f,
            kOutAlign: @16,
        };
        NSDictionary *outsDict = @{
            kOutPrim: outInfo,
            kOutSec: outInfo,
            kOutTap: outInfo,
            kOutRaw: rawOutInfo,
            kOutStill: stillOutInfo,
            kOutStillTap: stillOutInfo,
            kOutStillRaw: rawOutInfo,
        };
        NSMutableDictionary *fmt = [NSMutableDictionary dictionaryWithDictionary:@{
            kMinFps: @15.0f,
            kMaxFps: @(e.maxFps),
            kMaxW: @(outW),
            kMaxH: @(outH),
            kFov: @(sp.fovDeg),
            kBinned: @(e.binned),
            kBinH: @(e.binned ? 2 : 1),
            kBinV: @(e.binned ? 2 : 1),
            kScale: @1.0f,
            kMinInt: @0.0001f,
            kMaxInt: @0.100f,
            kSensW: @(e.sensorW),
            kSensH: @(e.sensorH),
            kHdrMode: @0,
            kRawPixFmt: @(kPixelFormatVersatileBayerUncomp),
            kSifrEn: @(e.sifr),
            kIsoBase: @100.0f,
            kMaxGain: @16.0f,
            @"HighQualitySensorWidth": @(4032u),
            @"HighQualitySensorHeight": @(3024u),
            @"AutoFocusSystem": @(sp.hasAf ? 2 : 0),
            kSupOuts: outsDict,
        }];
        if (e.fesW && e.fesH) {
            fmt[kFesW] = @(e.fesW);
            fmt[kFesH] = @(e.fesH);
        }
        if (e.sifr && e.sifrBin) {
            fmt[kSifrBin] = @(e.sifrBin);
        }
        if (fdesc) {
            fmt[kFmtDesc] = (__bridge id)fdesc;
            CFRelease(fdesc);
        }
        [arr addObject:fmt];
    }
    return arr;
}

/* ---- Build 6-key SensorRawOutputBufferPoolRequirements dictionary (verified from 22G100 _updateSensorRawPool & BWPhotonicEngineNode) ---- */
static NSDictionary *buildSensorRawPoolReqs(uint32_t w, uint32_t h)
{
    static constexpr OSType kPixelFormatVersatileBayerUncomp = 0x62766338u; /* 'bvc8' */
    return @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey: @2,
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @64,
        (id)kCVPixelBufferPlaneAlignmentKey: @64,
        (id)kCVPixelBufferPixelFormatTypeKey: @(kPixelFormatVersatileBayerUncomp),
    };
}

/* ---- Build IOSurface-backed NV12 (8-bit 420f/420v or 10-bit xf20) CVPixelBuffer ---- */
static CVPixelBufferRef createNv12PixelBuffer(uint32_t w, uint32_t h, bool videoRange, OSType explicitFmt = 0)
{
    const OSType fmt = explicitFmt ? explicitFmt
                                   : (videoRange ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                                                 : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferPixelFormatTypeKey: @(fmt),
    };
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, (__bridge CFDictionaryRef)attrs, &pb);
    return pb;
}

/* Replicate edge pixels into extended bottom/right padding rows of an IOSurface-backed NV12 buffer
 * so Camera.app lens-switch blur/zoom crossfade shaders never sample zeroed (UV=0 -> neon green!) padding. */
static void padExtendedNv12Rows(CVPixelBufferRef pb, uint32_t validW, uint32_t validH)
{
    if (!pb || CVPixelBufferGetPlaneCount(pb) < 2u || validW == 0u || validH < 2u) return;
    size_t extL = 0, extR = 0, extT = 0, extB = 0;
    CVPixelBufferGetExtendedPixels(pb, &extL, &extR, &extT, &extB);
    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
    size_t allocH0 = CVPixelBufferGetHeightOfPlane(pb, 0) + extB;
    size_t allocH1 = CVPixelBufferGetHeightOfPlane(pb, 1) + (extB >> 1);
    if (ios) {
        const size_t sH0 = IOSurfaceGetHeightOfPlane(ios, 0);
        const size_t sH1 = IOSurfaceGetHeightOfPlane(ios, 1);
        if (sH0 > allocH0) allocH0 = sH0;
        if (sH1 > allocH1) allocH1 = sH1;
        /* Also cover up to 16-row macroblock alignment if safely inside IOSurface plane allocation */
        const size_t alignH0 = (allocH0 + 15u) & ~size_t(15u);
        const size_t alignH1 = (allocH1 + 7u) & ~size_t(7u);
        const size_t ySt0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvSt0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        const uintptr_t baseA = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(ios));
        const uintptr_t p0A   = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(ios, 0));
        const uintptr_t p1A   = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(ios, 1));
        const size_t totalSz  = IOSurfaceGetAllocSize(ios);
        if (baseA && p0A >= baseA && p1A > p0A) {
            const size_t p0Off = static_cast<size_t>(p0A - baseA);
            const size_t p1Off = static_cast<size_t>(p1A - baseA);
            if (ySt0 > 0u && p0Off + alignH0 * ySt0 <= p1Off) allocH0 = alignH0;
            if (uvSt0 > 0u && totalSz > p1Off && p1Off + alignH1 * uvSt0 <= totalSz) allocH1 = alignH1;
        }
    }
    uint8_t *yBase  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    uint8_t *uvBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint32_t validUvH = validH >> 1;
    if (yBase && ySt >= validW) {
        if (ySt > validW) {
            const size_t pad = ySt - validW;
            for (uint32_t r = 0; r < validH; ++r) {
                uint8_t *row = yBase + static_cast<size_t>(r) * ySt;
                memset(row + validW, row[validW - 1u], pad);
            }
        }
        const uint8_t *lastY = yBase + static_cast<size_t>(validH - 1u) * ySt;
        for (size_t r = validH; r < allocH0; ++r) {
            memcpy(yBase + r * ySt, lastY, ySt);
        }
    }
    if (uvBase && uvSt >= validW) {
        if (uvSt > validW) {
            const size_t pad = uvSt - validW;
            for (uint32_t r = 0; r < validUvH; ++r) {
                uint8_t *row = uvBase + static_cast<size_t>(r) * uvSt;
                memset(row + validW, 128, pad);
            }
        }
        const uint8_t *lastUv = uvBase + static_cast<size_t>(validUvH - 1u) * uvSt;
        for (size_t r = validUvH; r < allocH1; ++r) {
            memcpy(uvBase + r * uvSt, lastUv, uvSt);
        }
    }
}

static void clearFullNv12Black(CVPixelBufferRef pb, uint32_t oh)
{
    if (!pb || CVPixelBufferGetPlaneCount(pb) < 2u) return;
    size_t extL = 0, extR = 0, extT = 0, extB = 0;
    CVPixelBufferGetExtendedPixels(pb, &extL, &extR, &extT, &extB);
    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
    size_t allocH0 = std::max<size_t>(oh, CVPixelBufferGetHeightOfPlane(pb, 0)) + extB;
    size_t allocH1 = std::max<size_t>(oh >> 1, CVPixelBufferGetHeightOfPlane(pb, 1)) + (extB >> 1);
    if (ios) {
        allocH0 = std::max<size_t>(allocH0, IOSurfaceGetHeightOfPlane(ios, 0));
        allocH1 = std::max<size_t>(allocH1, IOSurfaceGetHeightOfPlane(ios, 1));
    }
    uint8_t *yP  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    uint8_t *uvP = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    if (yP)  memset(yP,  16,  CVPixelBufferGetBytesPerRowOfPlane(pb, 0) * allocH0);
    if (uvP) memset(uvP, 128, CVPixelBufferGetBytesPerRowOfPlane(pb, 1) * allocH1);
}

static inline void widenRow8To10Neon(uint16_t *dst, const uint8_t *src, uint32_t w)
{
    uint32_t c = 0;
    for (; c + 16u <= w; c += 16u) {
        uint8x16_t v = vld1q_u8(src + c);
        uint8x16_t lo = vzip1q_u8(v, v);
        uint8x16_t hi = vzip2q_u8(v, v);
        vst1q_u8(reinterpret_cast<uint8_t *>(dst + c), lo);
        vst1q_u8(reinterpret_cast<uint8_t *>(dst + c + 8u), hi);
    }
    for (; c < w; ++c) dst[c] = static_cast<uint16_t>((src[c] << 8) | src[c]);
}

static inline void narrowRow10To8Neon(uint8_t *dst, const uint16_t *src, uint32_t w)
{
    uint32_t c = 0;
    for (; c + 16u <= w; c += 16u) {
        uint16x8_t a = vld1q_u16(src + c);
        uint16x8_t b = vld1q_u16(src + c + 8u);
        uint8x8_t na = vshrn_n_u16(a, 8);
        uint8x8_t nb = vshrn_n_u16(b, 8);
        vst1q_u8(dst + c, vcombine_u8(na, nb));
    }
    for (; c < w; ++c) dst[c] = static_cast<uint8_t>(src[c] >> 8);
}

/* ---- Build CoreVideo ColorInfo dictionary matching +[BWVideoFormat pixelBufferAttachmentsForColorSpaceProperties:] ---- */
static NSDictionary *buildColorInfoDict(int colorSpace, NSString *ycbcrMatrix)
{
    NSString *prim = (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2;
    NSString *xfer = (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2;
    if (colorSpace == 1) {
        prim = (__bridge NSString *)kCVImageBufferColorPrimaries_P3_D65;
    } else if (colorSpace == 3 || colorSpace == 4) {
        prim = (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_2020;
        xfer = (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    }
    NSString *mat = ycbcrMatrix ?: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_709_2;
    return @{
        (__bridge NSString *)kCVImageBufferColorPrimariesKey: prim,
        (__bridge NSString *)kCVImageBufferTransferFunctionKey: xfer,
        (__bridge NSString *)kCVImageBufferYCbCrMatrixKey: mat,
    };
}

/* ---- Streaming worker thread for an active FigCaptureStream ---- */
static void *dcimCheckThread(void *)
{
    sleep(4);
    @autoreleasepool {
        NSString *root = @"/private/var/mobile/Media/DCIM";
        NSArray<NSString *> *subs = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:nil];
        NSMutableArray<NSDictionary *> *files = [NSMutableArray array];
        for (NSString *sub in subs) {
            if ([sub hasPrefix:@"."]) continue;
            NSString *dir = [root stringByAppendingPathComponent:sub];
            NSArray<NSString *> *items = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil];
            for (NSString *fn in items) {
                if ([fn hasPrefix:@"."]) continue;
                NSString *full = [dir stringByAppendingPathComponent:fn];
                NSDictionary *at = [[NSFileManager defaultManager] attributesOfItemAtPath:full error:nil];
                if (![at[NSFileType] isEqualToString:NSFileTypeRegular]) continue;
                NSDate *md = at[NSFileModificationDate] ?: [NSDate distantPast];
                [files addObject:@{
                    @"rel": [NSString stringWithFormat:@"%@/%@", sub, fn],
                    @"full": full,
                    @"date": md,
                    @"size": at[NSFileSize] ?: @0,
                }];
            }
        }
        [files sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
            return [b[@"date"] compare:a[@"date"]];
        }];
        NSMutableArray<NSString *> *topStrs = [NSMutableArray array];
        for (NSUInteger i = 0; i < files.count && i < 4u; ++i) {
            NSDictionary *f = files[i];
            int pw = 0, ph = 0;
            NSURL *u = [NSURL fileURLWithPath:f[@"full"]];
            CGImageSourceRef isrc = CGImageSourceCreateWithURL((__bridge CFURLRef)u, nullptr);
            if (isrc) {
                NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(isrc, 0, nullptr));
                pw = [props[(id)kCGImagePropertyPixelWidth] intValue];
                ph = [props[(id)kCGImagePropertyPixelHeight] intValue];
                CFRelease(isrc);
            }
            if (pw > 0 && ph > 0) {
                [topStrs addObject:[NSString stringWithFormat:@"%@(%dx%d,%lluB)",
                                    f[@"rel"], pw, ph, [f[@"size"] unsignedLongLongValue]]];
            } else {
                [topStrs addObject:[NSString stringWithFormat:@"%@(%lluB)",
                                    f[@"rel"], [f[@"size"] unsignedLongLongValue]]];
            }
        }
        camLog("DCIM_CHECK files=%lu top=[%.140s]",
               (unsigned long)files.count, [topStrs componentsJoinedByString:@" "].UTF8String);
    }
    return nullptr;
}

static void scheduleDcimCheck()
{
    pthread_t th = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, dcimCheckThread, nullptr) != 0) {
        /* ignore */
    }
    pthread_attr_destroy(&attr);
}

static void *streamWorkerMain(void *arg)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(arg);
    const uint32_t cid = st->camId;
    camDbg("stream[%u] worker started (gWantedCam=%d)", cid, gWantedCam.load(std::memory_order_acquire));

    pthread_mutex_lock(&gHwLock);
    HoujiCamClient *cli = ensureHwClientLocked();
    if (!cli) {
        pthread_mutex_unlock(&gHwLock);
        return nullptr;
    }
    HoujiCamCalib calib = {};
    houji_cam_read_calib(cli, cid, &calib);
    pthread_mutex_unlock(&gHwLock);

    NSString *kOutPrim    = symStr("kFigCaptureStreamVideoOutputID_PrimaryScaler", @"PrimaryScaler");
    NSString *kOutStill   = symStr("kFigCaptureStreamVideoOutputID_StillImage", @"StillImage");
    NSString *kOutStillRaw = symStr("kFigCaptureStreamVideoOutputID_StillImageRaw", @"StillImageRaw");
    NSString *kPbHandler  = symStr("kFigCaptureStreamVideoOutputHandlerKey_PixelBufferHandler", @"PixelBufferHandler");
    NSString *kCfgW       = symStr("kFigCaptureStreamVideoOutputConfigurationKey_Width", @"Width");
    NSString *kCfgH       = symStr("kFigCaptureStreamVideoOutputConfigurationKey_Height", @"Height");
    NSString *kCfgFmt     = symStr("kFigCaptureStreamVideoOutputConfigurationKey_PixelFormat", @"PixelFormat");
    NSString *kCfgPool    = symStr("kFigCaptureStreamVideoOutputConfigurationKey_BufferPool", @"BufferPool");
    NSString *kMetaKey    = symStr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", @"MetadataDictionary");
    NSString *kIsPrimKey  = symStr("kFigCaptureStreamMetadata_SynchronizedStreamsIsPrimaryStream", @"SynchronizedStreamsIsPrimaryStream");
    NSString *kIsMastKey  = symStr("kFigCaptureStreamMetadata_SynchronizedStreamsIsMaster", @"SynchronizedStreamsIsMaster");
    NSString *kSyncIdKey  = symStr("kFigCaptureStreamMetadata_SynchronizedStreamsCaptureID", @"SynchronizedStreamsCaptureID");
    NSString *kUbParamsKey = symStr("kFigCaptureStreamStillImageCaptureNowKey_UnifiedBracketedCaptureParams", @"UnifiedBracketedCaptureParams");
    NSString *kPreBrKey   = symStr("kFigCaptureStreamStillImageCaptureNowKey_PreBracketFrameCaptureParams", @"PreBracketFrameCaptureParams");
    NSString *kPreBrMetaKey = symStr("kFigCaptureStreamMetadata_PreBracketingFrame", @"PreBracketingFrame");
    NSString *kTmParamsKey = symStr("kFigCaptureStreamStillImageCaptureNowKey_TimeMachineBracketedCaptureParams", @"TimeMachineBracketedCaptureParams");
    NSString *kAeParamsKey = symStr("kFigCaptureStreamPropertyValue_AEBracketedCaptureParams", @"AEBracketedCaptureParams");
    NSString *kManParamsKey = symStr("kFigCaptureStreamPropertyValue_ManualExposureBracketedCaptureParams", @"ManualExposureBracketedCaptureParams");
    NSString *kFpEnabledKey = symStr("kFigCaptureStreamStillImageCaptureNow_FrameParam_EnabledOutputs", @"EnabledOutputs");
    NSString *kFpDelivStrKey = symStr("kFigCaptureStreamStillImageCaptureNow_FrameParam_DeliverOnStreamingOutputs", @"DeliverOnStreamingOutputs");
    NSString *kFpRawBufKey = symStr("kFigCaptureStreamStillImageCaptureNow_FrameParam_SensorRawOutputBuffer", @"SensorRawOutputBuffer");
    NSString *kBrSeqKey   = symStr("kFigCaptureStreamMetadata_BracketedCaptureSequenceNumber", @"BracketedCaptureSequenceNumber");
    NSString *kPortType   = symStr(kCamSpecs[cid].portTypeSym, @(kCamSpecs[cid].portTypeFallback));
    NSString *kMetaPort   = symStr("kFigCaptureStreamMetadata_PortType", @"PortType");
    NSString *kOrigPtsKey = symStr("kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp", @"OriginalPresentationTimeStamp");
    NSString *kSlaveMetaKey = symStr("kFigCaptureStreamMetadata_SynchronizedStreamsSlaveMetadataByPortType", @"SynchronizedStreamsSlaveMetadataByPortType");
    NSString *kMetaExp    = symStr("kFigCaptureStreamMetadata_ExposureTime", @"ExposureTime");
    NSString *kMetaAgc    = symStr("kFigCaptureStreamMetadata_AGC", @"AGC");
    NSString *kMetaIspDG  = symStr("kFigCaptureStreamMetadata_ispDGain", @"ispDGain");
    NSString *kMetaSnsDG  = symStr("kFigCaptureStreamMetadata_sensorDGain", @"sensorDGain");
    NSString *kMetaIspExp = symStr("kFigCaptureStreamMetadata_ispDGainRangeExpansionFactor", @"ispDGainRangeExpansionFactor");
    NSString *kMetaIsoB   = symStr("kFigCaptureStreamMetadata_ISOBase", @"ISOBase");
    NSString *kMetaExpB   = symStr("kFigCaptureStreamMetadata_ExposureBias", @"ExposureBias");
    NSString *kMetaConvG  = symStr("kFigCaptureStreamMetadata_ConversionGain", @"ConversionGain");
    NSString *kMetaCurFps = symStr("kFigCaptureStreamMetadata_CurrentFrameRate", @"CurrentFrameRate");
    NSString *kMetaAeTgt  = symStr("kFigCaptureStreamMetadata_AETarget", @"AETarget");
    NSString *kMetaAeAvg  = symStr("kFigCaptureStreamMetadata_AEAverage", @"AEAverage");
    NSString *kMetaAeLim  = symStr("kFigCaptureStreamMetadata_AELimitsReached", @"AELimitsReached");
    NSString *kMetaAeStb  = symStr("kFigCaptureStreamMetadata_AEStable", @"AEStable");
    NSString *kMetaAeLock = symStr("kFigCaptureStreamMetadata_AELocked", @"AELocked");
    NSString *kMetaAfStb  = symStr("kFigCaptureStreamMetadata_AFStable", @"AFStable");
    NSString *kMetaAfLock = symStr("kFigCaptureStreamMetadata_AFLocked", @"AFLocked");
    NSString *kMetaAfStat = symStr("kFigCaptureStreamMetadata_AFStatus", @"AFStatus");
    NSString *kMetaFocMth = symStr("kFigCaptureStreamMetadata_FocusingMethod", @"FocusingMethod");
    NSString *kMetaFocDst = symStr("kFigCaptureStreamMetadata_FocusDistance", @"FocusDistance");
    NSString *kMetaCurFoc = symStr("kFigCaptureStreamMetadata_CurrentFocusPosition", @"CurrentFocusPosition");
    NSString *kMetaLogFoc = symStr("kFigCaptureStreamMetadata_LogicalFocusLensPosition", @"LogicalFocusLensPosition");
    NSString *kMetaLux    = symStr("kFigCaptureStreamMetadata_LuxLevel", @"LuxLevel");
    NSString *kMetaSnr    = symStr("kFigCaptureStreamMetadata_NormalizedSNR", @"NormalizedSNR");
    NSString *kMetaAwbStb = symStr("kFigCaptureStreamMetadata_AWBStable", @"AWBStable");
    NSString *kMetaAwbLck = symStr("kFigCaptureStreamMetadata_AWBLocked", @"AWBLocked");
    NSString *kMetaAwbR   = symStr("kFigCaptureStreamMetadata_AWBRGain", @"AWBRGain");
    NSString *kMetaAwbG   = symStr("kFigCaptureStreamMetadata_AWBGGain", @"AWBGGain");
    NSString *kMetaAwbB   = symStr("kFigCaptureStreamMetadata_AWBBGain", @"AWBBGain");
    NSString *kMetaAwbCR  = symStr("kFigCaptureStreamMetadata_AWBComboRGain", @"AWBComboRGain");
    NSString *kMetaAwbCG  = symStr("kFigCaptureStreamMetadata_AWBComboGGain", @"AWBComboGGain");
    NSString *kMetaAwbCB  = symStr("kFigCaptureStreamMetadata_AWBComboBGain", @"AWBComboBGain");
    NSString *kMetaCct    = symStr("kFigCaptureStreamMetadata_CCT", @"CCT");
    NSString *kMetaZoom   = symStr("kFigCaptureStreamMetadata_ZoomFactor", @"ZoomFactor");
    NSString *kMetaTs     = symStr("kFigCaptureStreamMetadata_Timestamp", @"Timestamp");
    NSString *kMetaCrop   = symStr("kFigCaptureStreamMetadata_TotalSensorCropRect", @"TotalSensorCropRect");
    NSString *kPortByCid[4] = {
        symStr(kCamSpecs[0].portTypeSym, @(kCamSpecs[0].portTypeFallback)),
        symStr(kCamSpecs[1].portTypeSym, @(kCamSpecs[1].portTypeFallback)),
        symStr(kCamSpecs[2].portTypeSym, @(kCamSpecs[2].portTypeFallback)),
        symStr(kCamSpecs[3].portTypeSym, @(kCamSpecs[3].portTypeFallback)),
    };
    NSDictionary *kStandbyPoolAux = @{ (id)kCVPixelBufferPoolAllocationThresholdKey: @8 };
    NSDictionary *kMasterPoolAux  = @{ (id)kCVPixelBufferPoolAllocationThresholdKey: @12 };

    uint64_t delivered = 0;
    uint64_t activeDelivered = 0;
    uint64_t hwSessionFrames = 0;
    uint64_t lastSyncSeq = 0;
    int      myPipe = -1;
    int      teleRegPasses = 0;
    int      uwRegPasses   = 0;
    std::vector<uint8_t> fadePrevY, fadePrevUV;
    uint32_t fadePrevW = 0u, fadePrevH = 0u, fadeFramesLeft = 0u;
    bool     wasMaster = false;
    HoujiIsp::MeterStats lastMs = {};
    CVPixelBufferRef clearedStandby[64] = {};
    uint32_t clearedStandbyCnt = 0;
    while (!st->stopFlag) {
        /* Dual-IFE Hardware Ownership:
         *   - Master (cid == gWantedCam) always owns a pipe (IFE-Lite0 or IFE-Lite1).
         *   - Companion (cid == gPrewarmCam before gPrewarmExpireSec) streams CONCURRENTLY on the SECOND
         *     hardware IFE-Lite pipe so AE/AWB & Dual-IFE optical registration converge BEFORE handoff (0ms switch!).
         *   - After gPrewarmExpireSec expires, companion auto-parks to <2mW SW standby -> cool steady-state! */
        const double nowSec = CFAbsoluteTimeGetCurrent();
        int wanted = gWantedCam.load(std::memory_order_acquire);
        if (cid == 1u && wanted != 1) {
            int exp = wanted;
            if (gWantedCam.compare_exchange_strong(exp, 1, std::memory_order_acq_rel)) {
                wanted = 1;
                gPrewarmCam.store(-1, std::memory_order_release);
                houji_cam_abort_wait_pipe(cli, 0xffu);
                wakeSyncWaiters();
            }
        }
        const bool dualSupported = (gHwCaps.slotCount >= 4u);
        int preCam = gPrewarmCam.load(std::memory_order_acquire);
        if (preCam >= 0 && (nowSec >= gPrewarmExpireSec.load(std::memory_order_acquire) || wanted == 1 || wanted < 0)) {
            gPrewarmCam.store(-1, std::memory_order_release);
            preCam = -1;
        }
        const bool isMaster = (wanted == static_cast<int>(cid));
        const bool isCompanion = (!isMaster && dualSupported && cid != 1u && preCam == static_cast<int>(cid) && wanted >= 0 && wanted != 1);
        const bool wantPipe = isMaster || isCompanion;

        if (wantPipe && myPipe < 0) {
            /* Claim an available hardware pipe (exclusively owned by this thread until parked/stopped) */
            int allocPipe = -1;
            int evictPipe = -1;
            pthread_mutex_lock(&gHwLock);
            if (cid == 1u) {
                if (gPipeCam[0] < 0 && gPipeCam[1] < 0) {
                    allocPipe = 0;
                    gPipeCam[0] = 1;
                    gCamPipe[1] = 0;
                } else {
                    evictPipe = (gPipeCam[0] >= 0) ? 0 : 1;
                }
            } else {
                const int maxP = dualSupported ? static_cast<int>(HOUJI_CAM_MAX_PIPES) : 1;
                for (int p = 0; p < maxP; ++p) {
                    if (gPipeCam[p] < 0) {
                        allocPipe = p;
                        gPipeCam[p] = static_cast<int>(cid);
                        gCamPipe[cid] = p;
                        break;
                    }
                }
                if (allocPipe < 0) {
                    /* Both pipes busy: ask any non-master (or non-wanted if we are master) pipe to park immediately */
                    for (int p = 0; p < maxP; ++p) {
                        if (gPipeCam[p] >= 0 && gPipeCam[p] != wanted) { evictPipe = p; break; }
                    }
                    if (evictPipe < 0 && isMaster) evictPipe = 0;
                }
            }
            pthread_mutex_unlock(&gHwLock);

            if (allocPipe < 0) {
                if (evictPipe >= 0) houji_cam_abort_wait_pipe(cli, static_cast<uint32_t>(evictPipe));
                usleep(2000);
                continue;
            }

            /* Configure per-pipe ISP + warm exposure BEFORE startStream so Frame #1 integrates at target gain! */
            const uint32_t baseFll = (cid < gHwCaps.camCount && gHwCaps.cams[cid].modeCount > 0u)
                                         ? gHwCaps.cams[cid].modes[0].frameLenLines : 2776u;
            if (cid == 3u) {
                teleRegPasses = 0;
                uwRegPasses   = 0;
                const float initSx = gLastValidTeleShiftX.load(std::memory_order_acquire);
                const float initSy = gLastValidTeleShiftY.load(std::memory_order_acquire);
                gTeleShiftX.store(initSx, std::memory_order_release);
                gTeleShiftY.store(initSy, std::memory_order_release);
            }
            HoujiIsp::State3A pre3A = {};
            bool seedExp = false;
            pthread_mutex_lock(&gMetalRenderLock);
            gIsp[allocPipe].configure(cid, baseFll, calib.valid ? &calib : nullptr);
            pthread_mutex_lock(&gHwLock);
            if (cid != 1u && gLastSceneEv > 0.002f) {
                auto &s3 = gIsp[allocPipe].state3AMut();
                if (gSaved3A[cid].valid) {
                    s3.wbR = gSaved3A[cid].wbR; s3.wbB = gSaved3A[cid].wbB; s3.cct = gSaved3A[cid].cct;
                }
                const auto &t = HoujiIsp::camTuning(cid);
                const float targetEv = gLastSceneEv * camApertureScale(cid);
                const uint32_t maxExp = (baseFll > 64u) ? (baseFll - 48u) : baseFll;
                float wantExp = targetEv * static_cast<float>(baseFll);
                float wantGainX = 1.0f;
                if (wantExp > static_cast<float>(maxExp)) {
                    wantGainX = wantExp / static_cast<float>(maxExp);
                    wantExp   = static_cast<float>(maxExp);
                }
                if (wantExp < 16.0f) wantExp = 16.0f;
                const float maxAgX = static_cast<float>(t.gainMax) / static_cast<float>(t.gainUnity ? t.gainUnity : 1u);
                if (wantGainX > maxAgX) {
                    s3.digitalGain = fminf(wantGainX / maxAgX, 3.0f);
                    wantGainX = maxAgX;
                } else {
                    s3.digitalGain = 1.0f;
                }
                s3.curExp   = static_cast<uint32_t>(wantExp);
                s3.curAgain = HoujiIsp::quantizeAnalogGain(cid, wantGainX);
                s3.curFll   = baseFll;
                seedExp = true;
            } else if (gSaved3A[cid].valid) {
                auto &s3 = gIsp[allocPipe].state3AMut();
                s3.curExp      = gSaved3A[cid].curExp;
                s3.curAgain    = gSaved3A[cid].curAgain;
                s3.curFll      = gSaved3A[cid].curFll ? gSaved3A[cid].curFll : s3.curFll;
                s3.wbR         = gSaved3A[cid].wbR;
                s3.wbB         = gSaved3A[cid].wbB;
                s3.cct         = gSaved3A[cid].cct;
                s3.digitalGain = gSaved3A[cid].digitalGain;
                seedExp = true;
            }
            pre3A = gIsp[allocPipe].state3A();
            pthread_mutex_unlock(&gHwLock);
            pthread_mutex_unlock(&gMetalRenderLock);

            if (seedExp) {
                houji_cam_set_exposure_pipe(cli, pre3A.curExp, pre3A.curAgain,
                                            HoujiIsp::camTuning(cid).dgainUnity, pre3A.curFll,
                                            static_cast<uint32_t>(allocPipe));
            }

            /* Start hardware pipe OUTSIDE gHwLock so the other IFE-Lite pipe keeps streaming at 30 FPS! */
            uint32_t w = 0, h = 0, lb = 0, fb = 0;
            if (houji_cam_start_pipe(cli, cid, 0u, static_cast<uint32_t>(allocPipe), &w, &h, &lb, &fb)) {
                myPipe = allocPipe;
                hwSessionFrames = 0u;
                wasMaster = isMaster;
                gPipeReady[myPipe].store(false, std::memory_order_release);
                if (!calib.valid && houji_cam_read_calib(cli, cid, &calib) && calib.valid) {
                    pthread_mutex_lock(&gMetalRenderLock);
                    gIsp[myPipe].configure(cid, baseFll, &calib);
                    auto &s3 = gIsp[myPipe].state3AMut();
                    s3.curExp = pre3A.curExp; s3.curAgain = pre3A.curAgain; s3.curFll = pre3A.curFll;
                    s3.wbR = pre3A.wbR; s3.wbB = pre3A.wbB; s3.cct = pre3A.cct; s3.digitalGain = pre3A.digitalGain;
                    pthread_mutex_unlock(&gMetalRenderLock);
                }
                if (gIsp[myPipe].af().isEnabled()) {
                    houji_cam_set_focus_pipe(cli, gIsp[myPipe].af().currentDac(), static_cast<uint32_t>(myPipe));
                    st->lensPosition = gIsp[myPipe].af().lensPosNorm();
                }
                static uint32_t sHwOnLogs[4] = {};
                if (++sHwOnLogs[cid] <= 2u || isCompanion) {
                    static uint32_t sDualLogs = 0u;
                    if (sHwOnLogs[cid] <= 2u || ++sDualLogs <= 12u) {
                        camLog("stream[%u] DUAL-IFE ON p%d role=%s (%ux%u af=%d dac=%u exp=%u ag=%u)",
                               cid, myPipe, isCompanion ? "PREWARM" : "MASTER", w, h,
                               gIsp[myPipe].af().isEnabled() ? 1 : 0, gIsp[myPipe].af().currentDac(),
                               pre3A.curExp, pre3A.curAgain);
                    }
                }
            } else {
                camLog("stream[%u] houji_cam_start_pipe(p%d) FAILED", cid, allocPipe);
                pthread_mutex_lock(&gHwLock);
                if (gPipeCam[allocPipe] == static_cast<int>(cid)) gPipeCam[allocPipe] = -1;
                if (gCamPipe[cid] == allocPipe) gCamPipe[cid] = -1;
                pthread_mutex_unlock(&gHwLock);
                usleep(10000);
                continue;
            }
        } else if (!wantPipe && myPipe >= 0) {
            /* Park rear pipe to <2mW standby (keeping the other IFE-Lite pipe uninterrupted!), or full stop if idle/Front */
            pthread_mutex_lock(&gHwLock);
            saveCur3ALocked(myPipe, static_cast<int>(cid), lastMs.lumaMean);
            const bool parkRear = (cid != 1u && wanted >= 0 && wanted != 1 && gStreamStarted[wanted]);
            pthread_mutex_unlock(&gHwLock);

            gPipeReady[myPipe].store(false, std::memory_order_release);
            if (parkRear) {
                houji_cam_park_pipe(cli, static_cast<uint32_t>(myPipe));
            } else {
                houji_cam_stop_pipe(cli, static_cast<uint32_t>(myPipe));
            }
            pthread_mutex_lock(&gHwLock);
            if (gPipeCam[myPipe] == static_cast<int>(cid)) gPipeCam[myPipe] = -1;
            if (gCamPipe[cid] == myPipe) gCamPipe[cid] = -1;
            pthread_mutex_unlock(&gHwLock);
            myPipe = -1;
            wasMaster = false;
            wakeSyncWaiters();
        }

        const bool ownHw = (myPipe >= 0);
        if (ownHw && isMaster && !wasMaster) {
            wasMaster = true;
            if (cid == 3u || cid == 0u) {
                pthread_mutex_lock(&gLastLiveLock);
                const bool isZoomUp = ((cid == 3u && (gLastLiveCam == 0 || gLastLiveCam == 2)) ||
                                       (cid == 0u && gLastLiveCam == 2));
                if (isZoomUp && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                    gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH &&
                    gLastLiveUV.size() >= static_cast<size_t>(gLastLiveW) * (gLastLiveH / 2u)) {
                    const float curZ = st->zoomFactor >= 1.0f ? st->zoomFactor : 1.0f;
                    const float relSc = (curZ * camBaseZoomForReg(static_cast<int>(cid))) /
                                        fmaxf(gLastLiveRawZoom * camBaseZoomForReg(gLastLiveCam), 0.1f);
                    buildZoomedFadeSnapshot(gLastLiveY.data(), gLastLiveUV.data(), gLastLiveW, gLastLiveH,
                                            relSc, gLastLiveW, gLastLiveH, fadePrevY, fadePrevUV);
                    fadePrevW = gLastLiveW; fadePrevH = gLastLiveH;
                    fadeFramesLeft = 2u;
                } else {
                    fadeFramesLeft = 0u;
                }
                pthread_mutex_unlock(&gLastLiveLock);
            }
            static uint32_t sHandoffLogs = 0u;
            if (++sHandoffLogs <= 6u) {
                camLog("DUAL-IFE 0ms HANDOFF -> cam=%u p%d (preFrames=%llu luma=%.3f reg=%d tSh=(%+.4f,%+.4f) uSh=(%+.4f,%+.4f) crop=%.3f/%.3f)",
                       cid, myPipe, static_cast<unsigned long long>(hwSessionFrames), lastMs.lumaMean,
                       teleRegPasses,
                       gTeleShiftX.load(std::memory_order_acquire), gTeleShiftY.load(std::memory_order_acquire),
                       gUwShiftX.load(std::memory_order_acquire), gUwShiftY.load(std::memory_order_acquire),
                       gDynCropUw.load(std::memory_order_acquire), gDynCropTele.load(std::memory_order_acquire));
            }
        } else if (ownHw && !isMaster) {
            wasMaster = false;
        }

        if (!ownHw) {
            if (cid == 1u) {
                usleep(20000);
                continue;
            }
            /* Secondary started back stream: emit synchronized standby PrimaryScaler frames on the master's PTS
             * so BWGraph/BWBravoStreamSelectorNode transitions all sinks to Live immediately and never times out. */
            CMTime syncPts = kCMTimeInvalid;
            uint64_t syncSeq = 0;
            bool gotTick = false;
            if (gWantedCam.load(std::memory_order_acquire) == static_cast<int>(cid) ||
                (gHwCaps.slotCount >= 4u && gPrewarmCam.load(std::memory_order_acquire) == static_cast<int>(cid))) continue;
            pthread_mutex_lock(&gSyncClockLock);
            if (!st->stopFlag &&
                gWantedCam.load(std::memory_order_acquire) != static_cast<int>(cid) &&
                !(gHwCaps.slotCount >= 4u && gPrewarmCam.load(std::memory_order_acquire) == static_cast<int>(cid)) &&
                gSyncClockSeq == lastSyncSeq) {
                struct timespec ts = {};
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 40000000L; /* 40ms timeout */
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&gSyncClockCond, &gSyncClockLock, &ts);
            }
            if (!st->stopFlag && gSyncClockSeq != lastSyncSeq && gSyncClockCam >= 0 && gSyncClockCam != 1 &&
                CMTIME_IS_VALID(gSyncClockPts)) {
                lastSyncSeq = gSyncClockSeq;
                syncSeq = gSyncClockSeq;
                syncPts = gSyncClockPts;
                gotTick = true;
            }
            pthread_mutex_unlock(&gSyncClockLock);

            if (!gotTick || st->stopFlag) continue;

            @autoreleasepool {
                NSDictionary *handlersCopy = nil;
                NSDictionary *configsCopy = nil;
                NSDictionary *enabledCopy = nil;
                NSDictionary *standbyStillReq = nil;
                bool standbyDoStill = false;
                bool slaveAllow = true;
                float sZoom = 1.0f;
                pthread_mutex_lock(&st->lock);
                handlersCopy = [(__bridge NSDictionary *)st->outputHandlers copy];
                configsCopy  = [(__bridge NSDictionary *)st->outputConfigs copy];
                enabledCopy  = [(__bridge NSDictionary *)st->outputsEnabled copy];
                slaveAllow   = st->slaveStreamingEnabled;
                sZoom        = st->zoomFactor >= 1.0f ? st->zoomFactor : 1.0f;
                const int curWc = gWantedCam.load(std::memory_order_acquire);
                if (st->stillRequested && curWc != static_cast<int>(cid) &&
                    (curWc == 0 || curWc == 2 || curWc == 3)) {
                    standbyDoStill = true;
                    st->stillRequested = false;
                    if (st->stillReqDict) {
                        standbyStillReq = [(__bridge NSDictionary *)st->stillReqDict copy];
                        CFRelease(st->stillReqDict);
                        st->stillReqDict = nullptr;
                    }
                }
                pthread_mutex_unlock(&st->lock);
                if (standbyDoStill) {
                    HoujiStreamStorage *dstSt = gLiveStreams[curWc];
                    if (dstSt && dstSt != st) {
                        pthread_mutex_lock(&dstSt->lock);
                        dstSt->stillRequested = true;
                        if (dstSt->stillReqDict) { CFRelease(dstSt->stillReqDict); dstSt->stillReqDict = nullptr; }
                        if (standbyStillReq) dstSt->stillReqDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)[standbyStillReq copy]));
                        pthread_mutex_unlock(&dstSt->lock);
                        camLog("stream[%u] STANDBY SHUTTER forwarded -> active cam=%d", cid, curWc);
                    }
                }

                if (slaveAllow && [enabledCopy[kOutPrim] boolValue]) {
                    id hEntry = handlersCopy[kOutPrim];
                    id blk = [hEntry isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)hEntry)[kPbHandler] : nil;
                    if (blk && blk != (id)[NSNull null]) {
                        NSDictionary *cfg = configsCopy[kOutPrim];
                        uint32_t ow = [cfg[kCfgW] unsignedIntValue];
                        uint32_t oh = [cfg[kCfgH] unsignedIntValue];
                        if (!ow || !oh) { ow = 1440u; oh = 1080u; }
                        CVPixelBufferRef pb = nullptr;
                        bool hasPool = false;
                        id poolObj = cfg[kCfgPool];
                        if (poolObj && poolObj != (id)[NSNull null] &&
                            CFGetTypeID((__bridge CFTypeRef)poolObj) == CVPixelBufferPoolGetTypeID()) {
                            hasPool = true;
                            const CVReturn pr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
                                kCFAllocatorDefault, (__bridge CVPixelBufferPoolRef)poolObj,
                                (__bridge CFDictionaryRef)kStandbyPoolAux, &pb);
                            if (pb) {
                                ow = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
                                oh = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
                            } else {
                                static uint32_t sStandbyPoolFull[4] = {};
                                if (++sStandbyPoolFull[cid] == 1u) {
                                    camLog("stream[%u] SYNC-STANDBY pool capped@32 (rc=%d), dropping cleanly", cid, (int)pr);
                                }
                            }
                        }
                        if (!pb && !hasPool) pb = createNv12PixelBuffer(ow, oh, false);
                        if (pb) {
                            bool copiedLive = false;
                            pthread_mutex_lock(&gLastLiveLock);
                            if (gLastLiveW == ow && gLastLiveH == oh &&
                                gLastLiveY.size() >= static_cast<size_t>(ow) * oh &&
                                gLastLiveUV.size() >= static_cast<size_t>(ow) * (oh / 2u)) {
                                CVPixelBufferLockBaseAddress(pb, 0);
                                uint8_t *dy  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                uint8_t *duv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                                const size_t dys  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                                const size_t duvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                                if (dy && duv && dys >= ow && duvs >= ow) {
                                    for (uint32_t r = 0; r < oh; ++r) {
                                        memcpy(dy + static_cast<size_t>(r) * dys, gLastLiveY.data() + static_cast<size_t>(r) * ow, ow);
                                    }
                                    for (uint32_t r = 0; r < oh / 2u; ++r) {
                                        memcpy(duv + static_cast<size_t>(r) * duvs, gLastLiveUV.data() + static_cast<size_t>(r) * ow, ow);
                                    }
                                    padExtendedNv12Rows(pb, ow, oh);
                                    copiedLive = true;
                                }
                                CVPixelBufferUnlockBaseAddress(pb, 0);
                            }
                            pthread_mutex_unlock(&gLastLiveLock);
                            if (!copiedLive) {
                                bool alreadyCleared = false;
                                for (uint32_t ci = 0; ci < clearedStandbyCnt; ++ci) {
                                    if (clearedStandby[ci] == pb) { alreadyCleared = true; break; }
                                }
                                if (!alreadyCleared) {
                                    CVPixelBufferLockBaseAddress(pb, 0);
                                    clearFullNv12Black(pb, oh);
                                    CVPixelBufferUnlockBaseAddress(pb, 0);
                                    if (clearedStandbyCnt < 64u) clearedStandby[clearedStandbyCnt++] = pb;
                                }
                            }

                            const int64_t ptsNs = (syncPts.timescale > 0) ? ((syncPts.value * 1000000000LL) / syncPts.timescale) : 0;
                            NSDictionary *sPtsDict = CFBridgingRelease(CMTimeCopyAsDictionary(syncPts, kCFAllocatorDefault));
                            NSDictionary *sMeta = @{
                                kMetaPort: kPortType,
                                kOrigPtsKey: sPtsDict ?: @{},
                                @"SensorIDString": @(kCamSpecs[cid].sensorIdStr),
                                kMetaExp: @(0.016),
                                kMetaAgc: @(256),
                                kMetaIspDG: @(256),
                                kMetaSnsDG: @(256),
                                kMetaIspExp: @(1.0f),
                                kMetaIsoB: @(100.0f),
                                kMetaExpB: @(0.0),
                                kMetaConvG: @(1),
                                kMetaCurFps: @(30.0f),
                                kMetaSnr: @(35.0f),
                                kMetaAeTgt: @(128),
                                kMetaAeAvg: @(128),
                                kMetaAeLim: @NO,
                                kMetaAeStb: @YES,
                                kMetaAeLock: @NO,
                                kMetaAwbStb: @YES,
                                kMetaAwbLck: @NO,
                                kMetaAwbR: @(4096),
                                kMetaAwbG: @(4096),
                                kMetaAwbB: @(4096),
                                kMetaAwbCR: @(4096),
                                kMetaAwbCG: @(4096),
                                kMetaAwbCB: @(4096),
                                kMetaCct: @(5000u),
                                kMetaAfStb: @YES,
                                kMetaAfLock: @NO,
                                kMetaAfStat: @(4),
                                kMetaFocMth: @(0),
                                kMetaFocDst: @(200.0f),
                                kMetaCurFoc: @(500),
                                kMetaLogFoc: @(0.5f),
                                kMetaLux: @(500),
                                kMetaZoom: @(sZoom),
                                kMetaTs: @(ptsNs),
                                kIsPrimKey: @NO,
                                kIsMastKey: @NO,
                                kSyncIdKey: @(syncSeq),
                                @"ValidBufferRect": @{ @"X": @0, @"Y": @0, @"Width": @(ow), @"Height": @(oh) },
                                kMetaCrop: @{ @"X": @0, @"Y": @0, @"Width": @(kCamSpecs[cid].nativeW), @"Height": @(kCamSpecs[cid].nativeH) },
                            };
                            CVBufferSetAttachment(pb, (__bridge CFStringRef)kMetaKey,
                                                  (__bridge CFDictionaryRef)sMeta, kCVAttachmentMode_ShouldPropagate);
                            /* Never emit a standby black frame if this stream just became gWantedCam */
                            if (gWantedCam.load(std::memory_order_acquire) == static_cast<int>(cid)) {
                                CFRelease(pb);
                                continue;
                            }
                            PixelBufHandlerBlock fn = (PixelBufHandlerBlock)blk;
                            fn(pb, syncPts);
                            CFRelease(pb);
                            delivered++;
                            if (delivered <= 2) {
                                camDbg("stream[%u] SYNC-STANDBY EMIT out=PrimaryScaler (%ux%u pool=%d) delivered=%llu",
                                       cid, ow, oh, poolObj ? 1 : 0, static_cast<unsigned long long>(delivered));
                            }
                        }
                    }
                }
            }
            continue;
        }

        @autoreleasepool {
            HoujiCamFrameMeta fm = {};
            const uint8_t *rawPtr = nullptr;

            bool afScanning = false, afLockedFlag = false;
            int afStat = 4;
            uint32_t afCurDac = 500u;
            float afNormPos = 0.5f;
            bool afJustLockedLog = false;
            float afLockedSharpLog = 0.0f;
            float afMinSharpLog = 0.0f;
            uint32_t afInfLog = 0u, afMacLog = 0u;

            const double tAcq0 = CFAbsoluteTimeGetCurrent();
            /* Acquire frame on our EXCLUSIVE hardware pipe OUTSIDE gHwLock -> 100% concurrent Dual-IFE! */
            const bool got = houji_cam_acquire_pipe(cli, isMaster ? 500u : 150u, static_cast<uint32_t>(myPipe), &fm);
            const double tAcqMs = (CFAbsoluteTimeGetCurrent() - tAcq0) * 1000.0;
            uint32_t expOut = 0, agOut = 0, dgOut = 0, fllOut = 0, afDacOut = 0;
            bool sendExp = false, sendAf = false;
            if (got) {
                rawPtr = houji_cam_slot_ptr(cli, fm.slotIdx, nullptr);
                pthread_mutex_lock(&gMetalRenderLock);
                auto &isp = gIsp[myPipe];
                if (fm.sequence == 12u && isp.af().isEnabled() && !isp.af().isScanning() && !isp.af().isLocked()) {
                    isp.afMut().triggerSweep(true);
                }
                const bool afWasScanning = isp.af().isScanning();
                const bool needMeter = rawPtr && (afWasScanning || fm.sequence <= 15u || (fm.sequence % 3u) == 0u);
                if (needMeter) {
                    HoujiIsp::MeterStats ms = {};
                    if (isp.meter(fm, rawPtr, ms)) {
                        lastMs = ms;
                        gCamLastLuma[cid].store(ms.lumaMean, std::memory_order_release);
                        const bool coldDarkF1 = (hwSessionFrames == 0u && gLastSceneLuma > 0.06f &&
                                                 ms.lumaMean < gLastSceneLuma * 0.25f);
                        if (!afWasScanning && !coldDarkF1) {
                            if (isp.step3A(ms, expOut, agOut, dgOut, fllOut)) {
                                sendExp = true;
                            }
                        }
                        bool justLocked = false;
                        if (isp.afMut().step(ms, afDacOut, justLocked)) {
                            sendAf = true;
                            if (justLocked) {
                                afJustLockedLog = true;
                                afLockedSharpLog = isp.af().lockedSharp();
                                afMinSharpLog = isp.af().lockedMinSharp();
                                afInfLog = isp.af().dacInf();
                                afMacLog = isp.af().dacMacro();
                            }
                        }
                    }
                }
                afScanning   = isp.af().isScanning();
                afLockedFlag = isp.af().isLocked();
                afStat       = isp.af().afStatus();
                afCurDac     = isp.af().currentDac();
                afNormPos    = isp.af().lensPosNorm();
                pthread_mutex_unlock(&gMetalRenderLock);
                if (sendExp) houji_cam_set_exposure_pipe(cli, expOut, agOut, dgOut, fllOut, static_cast<uint32_t>(myPipe));
                if (sendAf)  houji_cam_set_focus_pipe(cli, afDacOut, static_cast<uint32_t>(myPipe));
                if (isMaster && lastMs.lumaMean > 0.02f) {
                    pthread_mutex_lock(&gHwLock);
                    saveCur3ALocked(myPipe, static_cast<int>(cid), lastMs.lumaMean);
                    pthread_mutex_unlock(&gHwLock);
                }
                gPipeReady[myPipe].store(true, std::memory_order_release);
            }
            if (afJustLockedLog) {
                const float ratio = (afMinSharpLog > 1e-6f) ? (afLockedSharpLog / afMinSharpLog) : 1.0f;
                static uint32_t sAfLogs[4] = {}; if (++sAfLogs[cid] <= 2u) camLog("AF[cam=%u] LOCKED dac=%u (%u..%u) norm=%.2f peak=%.4f min=%.4f ratio=%.2fx",
                       cid, afCurDac, afInfLog, afMacLog, afNormPos, afLockedSharpLog, afMinSharpLog, ratio);
            }

            if (!got || !rawPtr) continue;

            /* Snapshot configured handlers & dimensions */
            NSDictionary *handlersCopy = nil;
            NSDictionary *configsCopy = nil;
            NSDictionary *enabledCopy = nil;
            NSDictionary *stillReqCopy = nil;
            bool doStill = false;
            bool slaveAllow = true;
            float zoom = 1.0f;

            bool useBt601 = true;
            bool useP3 = false;
            pthread_mutex_lock(&st->lock);
            handlersCopy = [(__bridge NSDictionary *)st->outputHandlers copy];
            configsCopy  = [(__bridge NSDictionary *)st->outputConfigs copy];
            enabledCopy  = [(__bridge NSDictionary *)st->outputsEnabled copy];
            slaveAllow   = st->slaveStreamingEnabled;
            NSString *ym = ((__bridge NSMutableDictionary *)st->propsDict)[symStr("kFigCaptureStreamProperty_YCbCrMatrix", @"YCbCrMatrix")];
            if ([ym isKindOfClass:[NSString class]] && [ym containsString:@"709"]) useBt601 = false;
            NSNumber *csNum = ((__bridge NSMutableDictionary *)st->propsDict)[symStr("kFigCaptureStreamProperty_ColorSpace", @"ColorSpace")];
            if ([csNum isKindOfClass:[NSNumber class]] && [csNum intValue] == 1) useP3 = true;
            st->lensPosition = afNormPos;
            doStill      = st->stillRequested;
            st->stillRequested = false;
            if (st->stillReqDict) {
                stillReqCopy = [(__bridge NSDictionary *)st->stillReqDict copy];
                CFRelease(st->stillReqDict);
                st->stillReqDict = nullptr;
            }
            zoom = st->zoomFactor >= 1.0f ? st->zoomFactor : 1.0f;
            pthread_mutex_unlock(&st->lock);

            hwSessionFrames++;
            const bool curIsMaster = (gWantedCam.load(std::memory_order_acquire) == static_cast<int>(cid));
            const bool isSwitchWarmup = (curIsMaster && cid != 1u && hwSessionFrames <= 4u && (activeDelivered > 0u || gLastSceneLuma > 0.02f));
            bool dropColdFrame = false;
            if (!doStill && isSwitchWarmup && hwSessionFrames <= 2u) {
                if (lastMs.lumaMean < 0.025f && gLastSceneLuma > 0.05f) dropColdFrame = true;
            }
            if (isSwitchWarmup && hwSessionFrames <= 4u) {
                static uint32_t sSwLumaLogs = 0u;
                if (++sSwLumaLogs <= 4u) {
                    camLog("SW-LUMA cam=%u p%d f=%llu luma=%.3f prev=%.3f exp=%u ag=%u -> %s",
                           cid, myPipe, static_cast<unsigned long long>(hwSessionFrames),
                           lastMs.lumaMean, gLastSceneLuma,
                           gIsp[myPipe].state3A().curExp, gIsp[myPipe].state3A().curAgain,
                           dropColdFrame ? "SKIP-COLD" : "EMIT");
                }
            }
            if (dropColdFrame) continue;

            CMTime pts = kCMTimeInvalid;
            uint64_t mySyncSeq = 0;
            if (curIsMaster) {
                pts = CMClockGetTime(CMClockGetHostTimeClock());
                if (cid != 1u) {
                    pthread_mutex_lock(&gSyncClockLock);
                    if (CMTIME_IS_VALID(gLastMasterPts) && CMTimeCompare(pts, gLastMasterPts) <= 0) {
                        pts = CMTimeAdd(gLastMasterPts, CMTimeMake(1, 1000));
                    }
                    gLastMasterPts = pts;
                    gSyncClockPts  = pts;
                    gSyncClockCam  = static_cast<int>(cid);
                    mySyncSeq = ++gSyncClockSeq;
                    pthread_cond_broadcast(&gSyncClockCond);
                    pthread_mutex_unlock(&gSyncClockLock);
                }
            } else {
                /* Companion Dual-IFE stream: ALWAYS emit synchronized PrimaryScaler frames in Photo/Preview
                 * (boot139bt4 0ms seamless pipeline handoff + full-res 2352x1764 TELE-REG v5 with immediate
                 * re-render!); ONLY suppress companion emit during active Video recording when !slaveAllow! */
                bool gotTick = false;
                const bool allowCompanionEmit = slaveAllow || !gFCoordRecActive.load(std::memory_order_acquire);
                if (allowCompanionEmit) {
                    pthread_mutex_lock(&gSyncClockLock);
                    if (gSyncClockSeq != lastSyncSeq && gSyncClockCam >= 0 && gSyncClockCam != 1 && CMTIME_IS_VALID(gSyncClockPts)) {
                        lastSyncSeq = gSyncClockSeq;
                        mySyncSeq   = gSyncClockSeq;
                        pts         = gSyncClockPts;
                        gotTick     = true;
                    }
                    pthread_mutex_unlock(&gSyncClockLock);
                }
                const bool wantBgReg = ((cid == 3u && (teleRegPasses < 3 || (hwSessionFrames % 3u) == 0u)) ||
                                        ((cid == 0u || cid == 2u) && (hwSessionFrames <= 5u || (hwSessionFrames % 3u) == 0u)));
                if (!gotTick && !wantBgReg) {
                    continue;
                }
                if (!gotTick) {
                    /* Run Dual-IFE background optical registration on scratch buffer without emitting */
                    pts = kCMTimeInvalid;
                }
            }

            const auto s3Snap = gIsp[myPipe].state3A();
            const int64_t ptsNs = (CMTIME_IS_VALID(pts) && pts.timescale > 0)
                                      ? ((pts.value * 1000000000LL) / pts.timescale)
                                      : static_cast<int64_t>(fm.timestampMach);
            NSDictionary *ptsDict = CMTIME_IS_VALID(pts)
                                        ? CFBridgingRelease(CMTimeCopyAsDictionary(pts, kCFAllocatorDefault))
                                        : @{};
            const double baseFllD = (s3Snap.baseFll > 0u) ? static_cast<double>(s3Snap.baseFll) : 2776.0;
            const double expSec = (fm.expLines > 0u) ? (static_cast<double>(fm.expLines) / (baseFllD * 30.0)) : 0.033;
            const float wbR = s3Snap.wbR;
            const float wbB = s3Snap.wbB;
            const uint16_t awbRQ12 = static_cast<uint16_t>(fminf(fmaxf(wbR * 4096.0f, 1024.0f), 32768.0f));
            const uint16_t awbBQ12 = static_cast<uint16_t>(fminf(fmaxf(wbB * 4096.0f, 1024.0f), 32768.0f));
            const uint32_t cctVal  = static_cast<uint32_t>(fminf(fmaxf(s3Snap.cct, 2200.0f), 10000.0f));
            NSMutableDictionary *metaDict = [NSMutableDictionary dictionaryWithDictionary:@{
                kMetaPort: kPortType,
                kOrigPtsKey: ptsDict ?: @{},
                @"SensorIDString": @(kCamSpecs[cid].sensorIdStr),
                kMetaExp: @(expSec),
                kMetaAgc: @(256),
                kMetaIspDG: @(256),
                kMetaSnsDG: @(256),
                kMetaIspExp: @(1.0f),
                kMetaIsoB: @(100.0f),
                kMetaExpB: @(0.0),
                kMetaConvG: @(1),
                kMetaCurFps: @(30.0f),
                kMetaSnr: @(35.0f),
                kMetaAeTgt: @(128),
                kMetaAeAvg: @(128),
                kMetaAeLim: @NO,
                kMetaAeStb: @YES,
                kMetaAeLock: @NO,
                kMetaAwbStb: @YES,
                kMetaAwbLck: @NO,
                kMetaAwbR: @(awbRQ12),
                kMetaAwbG: @(4096),
                kMetaAwbB: @(awbBQ12),
                kMetaAwbCR: @(awbRQ12),
                kMetaAwbCG: @(4096),
                kMetaAwbCB: @(awbBQ12),
                kMetaCct: @(cctVal),
                kMetaAfStb: @(!afScanning),
                kMetaAfLock: @(afLockedFlag),
                kMetaAfStat: @(afStat), /* 3=Scanning, 4=Focused */
                kMetaFocMth: @(0),
                kMetaFocDst: @(200.0f),
                kMetaCurFoc: @(afCurDac),
                kMetaLogFoc: @(afNormPos),
                kMetaLux: @(500),
                kMetaZoom: @(zoom),
                kMetaTs: @(ptsNs),
                kIsPrimKey: @(curIsMaster),
                kIsMastKey: @(curIsMaster),
                kSyncIdKey: @(mySyncSeq),
                kMetaCrop: @{ @"X": @0, @"Y": @0, @"Width": @(fm.width), @"Height": @(fm.height) },
            }];
            if (cid != 1u && curIsMaster) {
                /* Populate SynchronizedStreamsSlaveMetadataByPortType so BWFrameStatisticsByPortType has
                 * valid PTS & exposure/focus stats for ALL 3 back ports simultaneously (unlocks Still + 3x). */
                static const uint32_t kBackCids[3] = { 0u, 2u, 3u };
                NSMutableDictionary *slaveMap = [NSMutableDictionary dictionaryWithCapacity:2];
                for (uint32_t sc : kBackCids) {
                    if (sc == cid) continue;
                    NSString *sPort = kPortByCid[sc];
                    slaveMap[sPort] = @{
                        kMetaPort: sPort,
                        kOrigPtsKey: ptsDict ?: @{},
                        @"SensorIDString": @(kCamSpecs[sc].sensorIdStr),
                        kMetaExp: @(expSec),
                        kMetaAgc: @(256),
                        kMetaIspDG: @(256),
                        kMetaSnsDG: @(256),
                        kMetaIspExp: @(1.0f),
                        kMetaIsoB: @(100.0f),
                        kMetaExpB: @(0.0),
                        kMetaConvG: @(1),
                        kMetaCurFps: @(30.0f),
                        kMetaSnr: @(35.0f),
                        kMetaAeTgt: @(128),
                        kMetaAeAvg: @(128),
                        kMetaAeLim: @NO,
                        kMetaAeStb: @YES,
                        kMetaAeLock: @NO,
                        kMetaAwbStb: @YES,
                        kMetaAwbLck: @NO,
                        kMetaAwbR: @(awbRQ12),
                        kMetaAwbG: @(4096),
                        kMetaAwbB: @(awbBQ12),
                        kMetaAwbCR: @(awbRQ12),
                        kMetaAwbCG: @(4096),
                        kMetaAwbCB: @(awbBQ12),
                        kMetaCct: @(cctVal),
                        kMetaAfStb: @YES,
                        kMetaAfLock: @NO,
                        kMetaAfStat: @(4),
                        kMetaFocMth: @(0),
                        kMetaFocDst: @(200.0f),
                        kMetaCurFoc: @(500),
                        kMetaLogFoc: @(0.5f),
                        kMetaLux: @(500),
                        kMetaZoom: @(1.0f),
                        kMetaTs: @(ptsNs),
                        kIsPrimKey: @NO,
                        kIsMastKey: @NO,
                        kSyncIdKey: @(mySyncSeq),
                    };
                }
                metaDict[kSlaveMetaKey] = slaveMap;
            }
            NSDictionary *stillReqUnwrapped = stillReqCopy;
            if (doStill && stillReqCopy) {
                id subForPort = stillReqCopy[kPortType];
                if ([subForPort isKindOfClass:[NSDictionary class]]) {
                    stillReqUnwrapped = (NSDictionary *)subForPort;
                }
                id sid = stillReqUnwrapped[@"SettingsID"] ?: stillReqUnwrapped[@"StillImageCaptureSettingsID"]
                      ?: stillReqCopy[@"SettingsID"] ?: stillReqCopy[@"StillImageCaptureSettingsID"];
                if (sid) metaDict[@"SettingsID"] = sid;
            }

            pthread_mutex_lock(&st->lock);
            if (st->lastMetaDict) CFRelease(st->lastMetaDict);
            st->lastMetaDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)metaDict));
            pthread_mutex_unlock(&st->lock);

            /* Iterate ONLY explicitly enabled streaming YUV handler output IDs (doStill handles StillImage & StillImageRaw) */
            NSMutableArray *targets = [NSMutableArray array];
            for (NSString *outId in handlersCopy) {
                if ([outId isEqualToString:@"Raw"] || [outId isEqualToString:@"StillImageRaw"] ||
                    [outId isEqualToString:@"Depth"] || [outId isEqualToString:@"PointCloud"] ||
                    [outId isEqualToString:@"Metadata"] ||
                    [outId isEqualToString:kOutStill] || [outId containsString:@"StillImage"]) {
                    continue;
                }
                if (![enabledCopy[outId] boolValue]) continue;
                if (!curIsMaster && ![outId isEqualToString:kOutPrim]) continue;
                [targets addObject:outId];
            }
            if (!curIsMaster && !CMTIME_IS_VALID(pts)) {
                /* Scale-exact, aspect-matched Dual-IFE background optical registration:
                 *  - ALWAYS frozen during zoom ramps (gRampFreezeUntilSec) so transient zoom scaling
                 *    never corrupts shift right before lens handoff!
                 *  - ALWAYS uses rotateDeg=0, mirrorX=0 to match landscape gLastLiveY.
                 *  - Damped EMA + step clamp + physical Xiaomi 14 lens-module envelope prevents wild hops! */
                const bool rampFrozen = (CFAbsoluteTimeGetCurrent() < gRampFreezeUntilSec.load(std::memory_order_acquire));
                uint32_t liveW = 0u, liveH = 0u;
                int liveCam = -1;
                float liveRawZ = 1.0f;
                pthread_mutex_lock(&gLastLiveLock);
                liveW = gLastLiveW; liveH = gLastLiveH; liveCam = gLastLiveCam; liveRawZ = gLastLiveRawZoom;
                pthread_mutex_unlock(&gLastLiveLock);
                const uint32_t rw = 640u;
                uint32_t rh = (liveW >= 256u && liveH >= 192u) ? ((rw * liveH / liveW) & ~1u) : 480u;
                if (rh < 320u) rh = 320u; else if (rh > 640u) rh = 640u;

                if (!rampFrozen && cid == 3u && liveCam == 0 && rawPtr && hwSessionFrames >= 2u &&
                    (teleRegPasses < 3 || (hwSessionFrames % 3u) == 0u)) {
                    static thread_local std::vector<uint8_t> sRegY, sRegUV;
                    sRegY.resize(static_cast<size_t>(rw) * rh);
                    sRegUV.resize(static_cast<size_t>(rw) * (rh / 2u));
                    HoujiIsp::RenderOpts rro = {};
                    rro.dstW = rw; rro.dstH = rh;
                    rro.rotateDeg = 0; rro.mirrorX = 0;
                    rro.zoom   = zoom * camOpticalCrop(3u);
                    rro.shiftX = gTeleShiftX.load(std::memory_order_acquire);
                    rro.shiftY = gTeleShiftY.load(std::memory_order_acquire);
                    const float usedSx = rro.shiftX, usedSy = rro.shiftY;
                    pthread_mutex_lock(&gMetalRenderLock);
                    const bool okR = gIsp[myPipe].renderNv12(fm, rawPtr, rro, sRegY.data(), rw, sRegUV.data(), rw);
                    pthread_mutex_unlock(&gMetalRenderLock);
                    if (okR) {
                        float dxOut = 0.0f, dyOut = 0.0f, bNcc = 0.0f, zNcc = 0.0f;
                        float relSc = 1.0f, wZ = 1.0f, scMult = 1.0f, scNcc = 0.0f;
                        bool regOk = false, scAdjusted = false;
                        pthread_mutex_lock(&gLastLiveLock);
                        if (gLastLiveCam == 0 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                            fabsf(gLastLiveRawZoom - liveRawZ) < 0.02f &&
                            gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            wZ = gLastLiveRawZoom;
                            relSc = (zoom * camBaseZoomForReg(3)) / fmaxf(wZ * camBaseZoomForReg(0), 0.1f);
                            regOk = estimateOpticalShiftNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            sRegY.data(), rw, rh, rw, dxOut, dyOut, &bNcc, &zNcc);
                            /* Calibrate optical scale ONLY once shift is already centered (|d|<0.015, high NCC)! */
                            if (regOk && !gScaleCalTeleDone.load(std::memory_order_acquire) &&
                                teleRegPasses >= 1 && bNcc >= 0.60f &&
                                fabsf(dxOut) < 0.015f && fabsf(dyOut) < 0.015f) {
                                if (estimateOpticalScaleNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            sRegY.data(), rw, rh, rw, scMult, scNcc) && scNcc >= 0.58f) {
                                    gScaleCalTeleDone.store(true, std::memory_order_release);
                                    if (fabsf(scMult - 1.0f) > 0.015f) {
                                        const float curC = gDynCropTele.load(std::memory_order_acquire);
                                        const float newC = fminf(fmaxf(curC / scMult, 1.34f), 1.52f);
                                        gDynCropTele.store(newC, std::memory_order_release);
                                        scAdjusted = true;
                                    }
                                    camLog("OPT-CAL Wide->Tele(BG) scale=%.3f ncc=%.3f crop=%.3f (adj=%d)",
                                           scMult, scNcc, gDynCropTele.load(std::memory_order_acquire), scAdjusted ? 1 : 0);
                                }
                            }
                        }
                        pthread_mutex_unlock(&gLastLiveLock);
                        const float minNcc = (teleRegPasses == 0 && zNcc < 0.35f) ? 0.56f : 0.52f;
                        if (regOk && !scAdjusted && bNcc >= minNcc) {
                            const float effZ = fmaxf(rro.zoom, 1.0f);
                            const float maxSh = fmaxf(0.5f * (1.0f - 1.0f / effZ), 0.01f);
                            float dSx = dxOut / effZ;
                            float dSy = dyOut / effZ;
                            if (teleRegPasses >= 1) {
                                dSx = fminf(fmaxf(dSx, -0.014f), 0.014f) * 0.65f;
                                dSy = fminf(fmaxf(dSy, -0.014f), 0.014f) * 0.65f;
                            }
                            const float sx = fminf(fmaxf(usedSx + dSx, -maxSh), maxSh);
                            const float sy = fminf(fmaxf(usedSy + dSy, -maxSh), maxSh);
                            gTeleShiftX.store(sx, std::memory_order_release);
                            gTeleShiftY.store(sy, std::memory_order_release);
                            gLastValidTeleShiftX.store(sx, std::memory_order_release);
                            gLastValidTeleShiftY.store(sy, std::memory_order_release);
                            teleRegPasses++;
                            static uint32_t sPreRegLogs = 0u;
                            if (++sPreRegLogs <= 6u) {
                                camLog("TELE-REG v5 BG #%u p=%d ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) sh=(%+.4f,%+.4f) crop=%.3f",
                                       sPreRegLogs, teleRegPasses, bNcc, zNcc, dxOut, dyOut, sx, sy,
                                       gDynCropTele.load(std::memory_order_acquire));
                            }
                        }
                    }
                } else if (!rampFrozen && ((cid == 0u && liveCam == 2) || (cid == 2u && liveCam == 0)) &&
                           rawPtr && hwSessionFrames >= 2u && fabsf(zoom - 1.0f) < 0.05f &&
                           (hwSessionFrames <= 5u || (hwSessionFrames % 3u) == 0u)) {
                    static thread_local std::vector<uint8_t> sUwRegY, sUwRegUV;
                    sUwRegY.resize(static_cast<size_t>(rw) * rh);
                    sUwRegUV.resize(static_cast<size_t>(rw) * (rh / 2u));
                    HoujiIsp::RenderOpts uro = {};
                    uro.dstW = rw; uro.dstH = rh;
                    uro.rotateDeg = 0; uro.mirrorX = 0;
                    uro.zoom   = zoom * camOpticalCrop(cid);
                    uro.shiftX = (cid == 2u) ? gUwShiftX.load(std::memory_order_acquire) : 0.0f;
                    uro.shiftY = (cid == 2u) ? gUwShiftY.load(std::memory_order_acquire) : 0.0f;
                    pthread_mutex_lock(&gMetalRenderLock);
                    const bool okU = gIsp[myPipe].renderNv12(fm, rawPtr, uro, sUwRegY.data(), rw, sUwRegUV.data(), rw);
                    pthread_mutex_unlock(&gMetalRenderLock);
                    if (okU) {
                        pthread_mutex_lock(&gLastLiveLock);
                        if (cid == 0u && gLastLiveCam == 2 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                            fabsf(gLastLiveRawZoom - 1.0f) < 0.05f && fabsf(gLastLiveRawZoom - liveRawZ) < 0.02f &&
                            gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            const float relSc = (zoom * camBaseZoomForReg(0)) / fmaxf(gLastLiveRawZoom * camBaseZoomForReg(2), 0.1f);
                            float dxU = 0.0f, dyU = 0.0f, uNcc = 0.0f, uZ0 = 0.0f;
                            if (estimateOpticalShiftNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                        sUwRegY.data(), rw, rh, rw, dxU, dyU, &uNcc, &uZ0) && uNcc >= 0.54f) {
                                float scMult = 1.0f, scNcc = 0.0f;
                                if (!gScaleCalUwDone.load(std::memory_order_acquire) && uwRegPasses >= 2 &&
                                    uNcc >= 0.60f && fabsf(dxU) < 0.012f && fabsf(dyU) < 0.012f &&
                                    estimateOpticalScaleNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            sUwRegY.data(), rw, rh, rw, scMult, scNcc) && scNcc >= 0.60f) {
                                    gScaleCalUwDone.store(true, std::memory_order_release);
                                    const float curC = gDynCropUw.load(std::memory_order_acquire);
                                    const float newC = fminf(fmaxf(curC * scMult, 1.15f), 1.26f);
                                    gDynCropUw.store(newC, std::memory_order_release);
                                    camLog("OPT-CAL UW->Wide(BG) scale=%.3f ncc=%.3f uwCrop=%.3f->%.3f", scMult, scNcc, curC, newC);
                                }
                                const float uwC = gDynCropUw.load(std::memory_order_acquire);
                                const float uwMax = fmaxf(0.5f * (1.0f - 1.0f / uwC), 0.01f);
                                float dUx = -dxU / (relSc * uwC);
                                float dUy = -dyU / (relSc * uwC);
                                if (uwRegPasses >= 1) {
                                    dUx = fminf(fmaxf(dUx, -0.010f), 0.010f) * 0.60f;
                                    dUy = fminf(fmaxf(dUy, -0.010f), 0.010f) * 0.60f;
                                } else {
                                    dUx = fminf(fmaxf(dUx, -0.030f), 0.030f);
                                    dUy = fminf(fmaxf(dUy, -0.030f), 0.030f);
                                }
                                const float loX = fmaxf(-uwMax, -0.065f), hiX = fminf(uwMax, 0.005f);
                                const float loY = fmaxf(-uwMax, -0.075f), hiY = fminf(uwMax, 0.025f);
                                const float nUx = fminf(fmaxf(gUwShiftX.load(std::memory_order_acquire) + dUx, loX), hiX);
                                const float nUy = fminf(fmaxf(gUwShiftY.load(std::memory_order_acquire) + dUy, loY), hiY);
                                gUwShiftX.store(nUx, std::memory_order_release);
                                gUwShiftY.store(nUy, std::memory_order_release);
                                uwRegPasses++;
                                static uint32_t sUwBg0Logs = 0u;
                                if (++sUwBg0Logs <= 6u) {
                                    camLog("UW-REG(0<-2) BG #%u ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) uwSh=(%+.4f,%+.4f) crop=%.3f",
                                           sUwBg0Logs, uNcc, uZ0, dxU, dyU, nUx, nUy, uwC);
                                }
                            }
                        } else if (cid == 2u && gLastLiveCam == 0 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                                   fabsf(gLastLiveRawZoom - 1.0f) < 0.05f && fabsf(gLastLiveRawZoom - liveRawZ) < 0.02f &&
                                   gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            const float relSc = (gLastLiveRawZoom * camBaseZoomForReg(0)) / fmaxf(zoom * camBaseZoomForReg(2), 0.1f);
                            float dxU = 0.0f, dyU = 0.0f, uNcc = 0.0f, uZ0 = 0.0f;
                            if (estimateOpticalShiftNcc(sUwRegY.data(), rw, rh, relSc,
                                                        gLastLiveY.data(), gLastLiveW, gLastLiveH, gLastLiveW, dxU, dyU, &uNcc, &uZ0) && uNcc >= 0.54f) {
                                float scMult = 1.0f, scNcc = 0.0f;
                                if (!gScaleCalUwDone.load(std::memory_order_acquire) && uwRegPasses >= 2 &&
                                    uNcc >= 0.60f && fabsf(dxU) < 0.012f && fabsf(dyU) < 0.012f &&
                                    estimateOpticalScaleNcc(sUwRegY.data(), rw, rh, relSc,
                                                            gLastLiveY.data(), gLastLiveW, gLastLiveH, gLastLiveW, scMult, scNcc) && scNcc >= 0.60f) {
                                    gScaleCalUwDone.store(true, std::memory_order_release);
                                    const float curC = gDynCropUw.load(std::memory_order_acquire);
                                    const float newC = fminf(fmaxf(curC * scMult, 1.15f), 1.26f);
                                    gDynCropUw.store(newC, std::memory_order_release);
                                    camLog("OPT-CAL UW->Wide(BG 2<-0) scale=%.3f ncc=%.3f uwCrop=%.3f->%.3f", scMult, scNcc, curC, newC);
                                }
                                const float uwC = gDynCropUw.load(std::memory_order_acquire);
                                const float uwMax = fmaxf(0.5f * (1.0f - 1.0f / uwC), 0.01f);
                                float dUx = -dxU / (relSc * uwC);
                                float dUy = -dyU / (relSc * uwC);
                                if (uwRegPasses >= 1) {
                                    dUx = fminf(fmaxf(dUx, -0.010f), 0.010f) * 0.60f;
                                    dUy = fminf(fmaxf(dUy, -0.010f), 0.010f) * 0.60f;
                                } else {
                                    dUx = fminf(fmaxf(dUx, -0.030f), 0.030f);
                                    dUy = fminf(fmaxf(dUy, -0.030f), 0.030f);
                                }
                                const float loX = fmaxf(-uwMax, -0.065f), hiX = fminf(uwMax, 0.005f);
                                const float loY = fmaxf(-uwMax, -0.075f), hiY = fminf(uwMax, 0.025f);
                                const float nUx = fminf(fmaxf(uro.shiftX + dUx, loX), hiX);
                                const float nUy = fminf(fmaxf(uro.shiftY + dUy, loY), hiY);
                                gUwShiftX.store(nUx, std::memory_order_release);
                                gUwShiftY.store(nUy, std::memory_order_release);
                                uwRegPasses++;
                                static uint32_t sUwBg2Logs = 0u;
                                if (++sUwBg2Logs <= 4u) {
                                    camLog("UW-REG(2<-0) BG #%u ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) uwSh=(%+.4f,%+.4f) crop=%.3f",
                                           sUwBg2Logs, uNcc, uZ0, dxU, dyU, nUx, nUy, uwC);
                                }
                            }
                        }
                        pthread_mutex_unlock(&gLastLiveLock);
                    }
                }
                continue;
            }

            if (targets.count == 0u) {
                static uint32_t sEmptyLog = 0u;
                if (++sEmptyLog <= 4u) {
                    camLog("stream[%u] acquire ok seq=%llu but targets=0 (handlers=%s enabled=%s)",
                           cid, static_cast<unsigned long long>(fm.sequence),
                           [[handlersCopy allKeys] componentsJoinedByString:@","].UTF8String,
                           [[enabledCopy description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
                }
            }
            for (NSString *outId in targets) {
                id hEntry = handlersCopy[outId];
                if (![hEntry isKindOfClass:[NSDictionary class]]) continue;
                id blk = ((NSDictionary *)hEntry)[kPbHandler];
                if (!blk || blk == (id)[NSNull null]) continue;

                NSDictionary *cfg = configsCopy[outId];
                uint32_t ow = [cfg[kCfgW] unsignedIntValue];
                uint32_t oh = [cfg[kCfgH] unsignedIntValue];
                if (!ow || !oh) { ow = 1440u; oh = 1080u; }
                const OSType pfmt = [cfg[kCfgFmt] unsignedIntValue];
                const bool vidRange = (pfmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                                       pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
                const bool is10Bit  = (pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                                       pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

                CVPixelBufferRef pb = nullptr;
                bool hasPool = false;
                id poolObj = cfg[kCfgPool];
                if (poolObj && poolObj != (id)[NSNull null] &&
                    CFGetTypeID((__bridge CFTypeRef)poolObj) == CVPixelBufferPoolGetTypeID()) {
                    hasPool = true;
                    const bool isStillOut = [outId isEqualToString:kOutStill] || [outId containsString:@"StillImage"];
                    const CVReturn pr = isStillOut
                        ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, (__bridge CVPixelBufferPoolRef)poolObj, &pb)
                        : CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
                              kCFAllocatorDefault, (__bridge CVPixelBufferPoolRef)poolObj,
                              (__bridge CFDictionaryRef)kMasterPoolAux, &pb);
                    if (pb) {
                        ow = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
                        oh = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
                    } else {
                        static uint32_t sMainPoolFull[4] = {};
                        if (++sMainPoolFull[cid] == 1u) {
                            camLog("stream[%u] out=%s pool capped@48 (rc=%d), dropping cleanly", cid, outId.UTF8String, (int)pr);
                        }
                    }
                }
                if (!pb && !hasPool) pb = createNv12PixelBuffer(ow, oh, vidRange, is10Bit ? pfmt : 0);
                if (!pb) continue;

                const OSType actualFmt = CVPixelBufferGetPixelFormatType(pb);
                const bool out10Bit = (actualFmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                                       actualFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

                HoujiIsp::RenderOpts ro = {};
                ro.dstW = ow;
                ro.dstH = oh;
                ro.videoRange = vidRange;
                ro.highQuality = [outId isEqualToString:kOutStill];
                ro.bt601 = useBt601;
                ro.p3ColorSpace = useP3;
                ro.zoom = zoom * camOpticalCrop(cid);
                if (cid == 3u) {
                    ro.shiftX = gTeleShiftX.load(std::memory_order_acquire);
                    ro.shiftY = gTeleShiftY.load(std::memory_order_acquire);
                } else if (cid == 0u) {
                    ro.shiftX = gWideShiftX.load(std::memory_order_acquire);
                    ro.shiftY = gWideShiftY.load(std::memory_order_acquire);
                } else if (cid == 2u) {
                    ro.shiftX = gUwShiftX.load(std::memory_order_acquire);
                    ro.shiftY = gUwShiftY.load(std::memory_order_acquire);
                }
                /* CMCapture requests landscape sensor-space buffers (ow >= oh) and rotates in preview/EXIF.
                 * Xiaomi 14 Front OV32B40 is mounted 180 deg opposite to D73 Front -> rotate 180 deg. */
                if (ow >= oh) {
                    ro.rotateDeg = (cid == 1u) ? 180 : 0;
                    ro.mirrorX = 0;
                }

                const double tIsp0 = CFAbsoluteTimeGetCurrent();
                bool rendered = false;
                CVPixelBufferLockBaseAddress(pb, 0);
                if (!out10Bit) {
                    uint8_t *yPtr  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                    uint8_t *uvPtr = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                    const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                    const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                    pthread_mutex_lock(&gMetalRenderLock);
                    auto &isp = gIsp[myPipe];
                    float savedDg = isp.state3A().digitalGain;
                    bool eqApplied = false;
                    if (curIsMaster && cid != 1u && hwSessionFrames <= 4u &&
                        gLastSceneLuma > 0.05f && lastMs.lumaMean > 0.015f) {
                        const float ratio = gLastSceneLuma / lastMs.lumaMean;
                        if (ratio < 0.85f || ratio > 1.18f) {
                            const float blend = (hwSessionFrames <= 2u) ? 0.85f : ((hwSessionFrames == 3u) ? 0.50f : 0.25f);
                            const float eq = 1.0f + (fminf(fmaxf(ratio, 0.35f), 2.4f) - 1.0f) * blend;
                            isp.state3AMut().digitalGain = savedDg * eq;
                            eqApplied = true;
                        }
                    }
                    const float usedShiftX = ro.shiftX;
                    const float usedShiftY = ro.shiftY;
                    rendered = isp.renderNv12(fm, rawPtr, ro, yPtr, ySt, uvPtr, uvSt);

                    /* OPT-CAL v5 (Continuous Dual-IFE Companion Tracking):
                     *   - Tracks live subject distance & OIS prism position continuously every 3 frames while
                     *     Tele is in Dual-IFE companion mode (against live Wide ONLY, NEVER blurry 5.36x UW!),
                     *     so at the exact millisecond 1x->3.2x hands off (even after 100+ frames!), d=(0.000,0.000)!
                     *   - Also continuously tracks UW<->Wide alignment whenever both stream concurrently! */
                    const bool mainRampFrozen = (CFAbsoluteTimeGetCurrent() < gRampFreezeUntilSec.load(std::memory_order_acquire));
                    const bool runTeleTrack = (rendered && cid == 3u && [outId isEqualToString:kOutPrim] && yPtr && ySt >= ow &&
                                               ((!curIsMaster && !mainRampFrozen && (teleRegPasses < 3 || (hwSessionFrames % 3u) == 0u)) ||
                                                (curIsMaster && teleRegPasses == 0 && hwSessionFrames <= 3u)));
                    if (runTeleTrack) {
                        float dxOut = 0.0f, dyOut = 0.0f, bNcc = 0.0f, zNcc = 0.0f;
                        float relSc = 1.0f, wZ = 1.0f, scMult = 1.0f, scNcc = 0.0f;
                        bool regOk = false, scAdjusted = false;
                        pthread_mutex_lock(&gLastLiveLock);
                        if (gLastLiveCam == 0 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                            gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            wZ = gLastLiveRawZoom;
                            relSc = (zoom * camBaseZoomForReg(3)) / fmaxf(wZ * camBaseZoomForReg(0), 0.1f);
                            regOk = estimateOpticalShiftNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            yPtr, ow, oh, ySt, dxOut, dyOut, &bNcc, &zNcc);
                            if (regOk && !gScaleCalTeleDone.load(std::memory_order_acquire) &&
                                teleRegPasses >= 1 && bNcc >= 0.58f &&
                                fabsf(dxOut) < 0.015f && fabsf(dyOut) < 0.015f) {
                                if (estimateOpticalScaleNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            yPtr, ow, oh, ySt, scMult, scNcc) && scNcc >= 0.55f) {
                                    gScaleCalTeleDone.store(true, std::memory_order_release);
                                    if (fabsf(scMult - 1.0f) > 0.015f) {
                                        const float curC = gDynCropTele.load(std::memory_order_acquire);
                                        const float newC = fminf(fmaxf(curC / scMult, 1.32f), 1.54f);
                                        gDynCropTele.store(newC, std::memory_order_release);
                                        ro.zoom = zoom * newC;
                                        scAdjusted = true;
                                    }
                                    camLog("OPT-CAL Wide->Tele scale=%.3f ncc=%.3f crop=%.3f (adj=%d)",
                                           scMult, scNcc, gDynCropTele.load(std::memory_order_acquire), scAdjusted ? 1 : 0);
                                }
                            }
                        }
                        pthread_mutex_unlock(&gLastLiveLock);
                        if (scAdjusted) {
                            isp.renderNv12(fm, rawPtr, ro, yPtr, ySt, uvPtr, uvSt);
                        } else if (regOk && bNcc >= 0.50f) {
                            const float effZ = fmaxf(ro.zoom, 1.0f);
                            const float maxSh = fmaxf(0.5f * (1.0f - 1.0f / effZ), 0.01f);
                            const float sx = fminf(fmaxf(usedShiftX + dxOut / effZ, -maxSh), maxSh);
                            const float sy = fminf(fmaxf(usedShiftY + dyOut / effZ, -maxSh), maxSh);
                            gTeleShiftX.store(sx, std::memory_order_release);
                            gTeleShiftY.store(sy, std::memory_order_release);
                            gLastValidTeleShiftX.store(sx, std::memory_order_release);
                            gLastValidTeleShiftY.store(sy, std::memory_order_release);
                            teleRegPasses++;
                            static uint32_t sRegLogs = 0u;
                            if (++sRegLogs <= 6u && (teleRegPasses <= 3 || fabsf(dxOut) > 0.012f || fabsf(dyOut) > 0.012f)) {
                                camLog("TELE-REG v5 #%u p=%d ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) sh=(%+.4f,%+.4f) crop=%.3f",
                                       sRegLogs, teleRegPasses, bNcc, zNcc, dxOut, dyOut, sx, sy,
                                       gDynCropTele.load(std::memory_order_acquire));
                            }
                            if (fabsf(sx - usedShiftX) > 0.002f || fabsf(sy - usedShiftY) > 0.002f) {
                                ro.shiftX = sx;
                                ro.shiftY = sy;
                                isp.renderNv12(fm, rawPtr, ro, yPtr, ySt, uvPtr, uvSt);
                            }
                        }
                    } else if (rendered && (cid == 0u || cid == 2u) && !curIsMaster && !mainRampFrozen &&
                               fabsf(zoom - 1.0f) < 0.05f &&
                               (hwSessionFrames <= 5u || (hwSessionFrames % 3u) == 0u) &&
                               [outId isEqualToString:kOutPrim] && yPtr && ySt >= ow) {
                        /* Symmetric continuous UW (0.6x) <-> Wide (1x) alignment: ramp-frozen, damped,
                         * bounded to Xiaomi 14 physical lens-axis envelope with floor uwCrop >= 1.15! */
                        bool rerenderUw = false;
                        float newUx = gUwShiftX.load(std::memory_order_acquire);
                        float newUy = gUwShiftY.load(std::memory_order_acquire);
                        pthread_mutex_lock(&gLastLiveLock);
                        if (cid == 0u && gLastLiveCam == 2 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                            fabsf(gLastLiveRawZoom - 1.0f) < 0.05f &&
                            gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            const float relSc = (zoom * camBaseZoomForReg(0)) / fmaxf(gLastLiveRawZoom * camBaseZoomForReg(2), 0.1f);
                            float dxU = 0.0f, dyU = 0.0f, uNcc = 0.0f, uZ0 = 0.0f;
                            if (estimateOpticalShiftNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                        yPtr, ow, oh, ySt, dxU, dyU, &uNcc, &uZ0) && uNcc >= 0.54f) {
                                float scMult = 1.0f, scNcc = 0.0f;
                                if (!gScaleCalUwDone.load(std::memory_order_acquire) && uwRegPasses >= 2 &&
                                    uNcc >= 0.60f && fabsf(dxU) < 0.012f && fabsf(dyU) < 0.012f &&
                                    estimateOpticalScaleNcc(gLastLiveY.data(), gLastLiveW, gLastLiveH, relSc,
                                                            yPtr, ow, oh, ySt, scMult, scNcc) && scNcc >= 0.60f) {
                                    gScaleCalUwDone.store(true, std::memory_order_release);
                                    const float curC = gDynCropUw.load(std::memory_order_acquire);
                                    const float newC = fminf(fmaxf(curC * scMult, 1.15f), 1.26f);
                                    gDynCropUw.store(newC, std::memory_order_release);
                                    camLog("OPT-CAL UW->Wide scale=%.3f ncc=%.3f uwCrop=%.3f->%.3f", scMult, scNcc, curC, newC);
                                }
                                const float uwC = gDynCropUw.load(std::memory_order_acquire);
                                const float uwMax = fmaxf(0.5f * (1.0f - 1.0f / uwC), 0.01f);
                                float dUx = -dxU / (relSc * uwC);
                                float dUy = -dyU / (relSc * uwC);
                                if (uwRegPasses >= 1) {
                                    dUx = fminf(fmaxf(dUx, -0.010f), 0.010f) * 0.60f;
                                    dUy = fminf(fmaxf(dUy, -0.010f), 0.010f) * 0.60f;
                                } else {
                                    dUx = fminf(fmaxf(dUx, -0.030f), 0.030f);
                                    dUy = fminf(fmaxf(dUy, -0.030f), 0.030f);
                                }
                                const float loX = fmaxf(-uwMax, -0.065f), hiX = fminf(uwMax, 0.005f);
                                const float loY = fmaxf(-uwMax, -0.075f), hiY = fminf(uwMax, 0.025f);
                                newUx = fminf(fmaxf(newUx + dUx, loX), hiX);
                                newUy = fminf(fmaxf(newUy + dUy, loY), hiY);
                                gUwShiftX.store(newUx, std::memory_order_release);
                                gUwShiftY.store(newUy, std::memory_order_release);
                                uwRegPasses++;
                                static uint32_t sUwLogs = 0u;
                                if (++sUwLogs <= 6u) {
                                    camLog("UW-REG(0<-2) #%u ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) uwSh=(%+.4f,%+.4f) crop=%.3f",
                                           sUwLogs, uNcc, uZ0, dxU, dyU, newUx, newUy, uwC);
                                }
                            }
                        } else if (cid == 2u && gLastLiveCam == 0 && gLastLiveW >= 256u && gLastLiveH >= 192u &&
                                   fabsf(gLastLiveRawZoom - 1.0f) < 0.05f &&
                                   gLastLiveY.size() >= static_cast<size_t>(gLastLiveW) * gLastLiveH) {
                            const float relSc = (gLastLiveRawZoom * camBaseZoomForReg(0)) / fmaxf(zoom * camBaseZoomForReg(2), 0.1f);
                            float dxU = 0.0f, dyU = 0.0f, uNcc = 0.0f, uZ0 = 0.0f;
                            if (estimateOpticalShiftNcc(yPtr, ow, oh, relSc,
                                                        gLastLiveY.data(), gLastLiveW, gLastLiveH, gLastLiveW, dxU, dyU, &uNcc, &uZ0) && uNcc >= 0.54f) {
                                float scMult = 1.0f, scNcc = 0.0f;
                                if (!gScaleCalUwDone.load(std::memory_order_acquire) && uwRegPasses >= 2 &&
                                    uNcc >= 0.60f && fabsf(dxU) < 0.012f && fabsf(dyU) < 0.012f &&
                                    estimateOpticalScaleNcc(yPtr, ow, oh, relSc,
                                                            gLastLiveY.data(), gLastLiveW, gLastLiveH, gLastLiveW, scMult, scNcc) && scNcc >= 0.60f) {
                                    gScaleCalUwDone.store(true, std::memory_order_release);
                                    const float curC = gDynCropUw.load(std::memory_order_acquire);
                                    const float newC = fminf(fmaxf(curC * scMult, 1.15f), 1.26f);
                                    gDynCropUw.store(newC, std::memory_order_release);
                                    camLog("OPT-CAL UW->Wide(2<-0) scale=%.3f ncc=%.3f uwCrop=%.3f->%.3f", scMult, scNcc, curC, newC);
                                }
                                const float uwC = gDynCropUw.load(std::memory_order_acquire);
                                const float uwMax = fmaxf(0.5f * (1.0f - 1.0f / uwC), 0.01f);
                                float dUx = -dxU / (relSc * uwC);
                                float dUy = -dyU / (relSc * uwC);
                                if (uwRegPasses >= 1) {
                                    dUx = fminf(fmaxf(dUx, -0.010f), 0.010f) * 0.60f;
                                    dUy = fminf(fmaxf(dUy, -0.010f), 0.010f) * 0.60f;
                                } else {
                                    dUx = fminf(fmaxf(dUx, -0.030f), 0.030f);
                                    dUy = fminf(fmaxf(dUy, -0.030f), 0.030f);
                                }
                                const float loX = fmaxf(-uwMax, -0.065f), hiX = fminf(uwMax, 0.005f);
                                const float loY = fmaxf(-uwMax, -0.075f), hiY = fminf(uwMax, 0.025f);
                                newUx = fminf(fmaxf(usedShiftX + dUx, loX), hiX);
                                newUy = fminf(fmaxf(usedShiftY + dUy, loY), hiY);
                                gUwShiftX.store(newUx, std::memory_order_release);
                                gUwShiftY.store(newUy, std::memory_order_release);
                                uwRegPasses++;
                                if (fabsf(newUx - usedShiftX) > 0.002f || fabsf(newUy - usedShiftY) > 0.002f) rerenderUw = true;
                                static uint32_t sUw2Logs = 0u;
                                if (++sUw2Logs <= 4u) {
                                    camLog("UW-REG(2<-0) #%u ncc=%.3f(z0=%.3f) d=(%+.3f,%+.3f) uwSh=(%+.4f,%+.4f) crop=%.3f",
                                           sUw2Logs, uNcc, uZ0, dxU, dyU, newUx, newUy, uwC);
                                }
                            }
                        }
                        pthread_mutex_unlock(&gLastLiveLock);
                        if (rerenderUw) {
                            ro.shiftX = newUx;
                            ro.shiftY = newUy;
                            isp.renderNv12(fm, rawPtr, ro, yPtr, ySt, uvPtr, uvSt);
                        }
                    }
                    if (eqApplied) isp.state3AMut().digitalGain = savedDg;
                    pthread_mutex_unlock(&gMetalRenderLock);
                    if (rendered) {
                        /* Silky 2-frame scale-matched optical dissolve on zoom-UP handoff (0.6x->1x & 1x->3.2x) */
                        if (curIsMaster && fadeFramesLeft > 0u &&
                            [outId isEqualToString:kOutPrim] && yPtr && uvPtr && ySt >= ow && uvSt >= ow &&
                            fadePrevW == ow && fadePrevH == oh &&
                            fadePrevY.size() >= static_cast<size_t>(ow) * oh &&
                            fadePrevUV.size() >= static_cast<size_t>(ow) * (oh / 2u)) {
                            const uint16_t alpha = (fadeFramesLeft >= 2u) ? 140u : 212u; /* 55% -> 83% -> 100% */
                            blendPlaneNeon(yPtr, ySt, fadePrevY.data(), ow, oh, alpha);
                            blendPlaneNeon(uvPtr, uvSt, fadePrevUV.data(), ow, oh / 2u, alpha);
                            fadeFramesLeft--;
                        }
                        padExtendedNv12Rows(pb, ow, oh);
                        if (curIsMaster && cid != 1u && [outId isEqualToString:kOutPrim] && yPtr && uvPtr && ySt >= ow && uvSt >= ow) {
                            if (pthread_mutex_trylock(&gLastLiveLock) == 0) {
                                gLastLiveW = ow; gLastLiveH = oh;
                                gLastLiveCam = static_cast<int>(cid);
                                gLastLiveRawZoom = zoom;
                                gLastLiveY.resize(static_cast<size_t>(ow) * oh);
                                gLastLiveUV.resize(static_cast<size_t>(ow) * (oh / 2u));
                                for (uint32_t r = 0; r < oh; ++r) {
                                    memcpy(gLastLiveY.data() + static_cast<size_t>(r) * ow, yPtr + static_cast<size_t>(r) * ySt, ow);
                                }
                                for (uint32_t r = 0; r < oh / 2u; ++r) {
                                    memcpy(gLastLiveUV.data() + static_cast<size_t>(r) * ow, uvPtr + static_cast<size_t>(r) * uvSt, ow);
                                }
                                pthread_mutex_unlock(&gLastLiveLock);
                            }
                        }
                    }
                } else {
                    /* Render 8-bit NV12 and NEON-widen into 10-bit (MSB-aligned in uint16_t: v8 << 8 | v8) */
                    static thread_local std::vector<uint8_t> sTmpY, sTmpUV;
                    sTmpY.resize(static_cast<size_t>(ow) * oh);
                    sTmpUV.resize(static_cast<size_t>(ow) * (oh / 2u));
                    pthread_mutex_lock(&gMetalRenderLock);
                    rendered = gIsp[myPipe].renderNv12(fm, rawPtr, ro, sTmpY.data(), ow, sTmpUV.data(), ow);
                    pthread_mutex_unlock(&gMetalRenderLock);
                    if (rendered) {
                        uint8_t *yDst  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                        uint8_t *uvDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                        const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                        const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                        if (yDst && uvDst && ySt >= static_cast<size_t>(ow) * 2u && uvSt >= static_cast<size_t>(ow) * 2u) {
                            for (uint32_t r = 0; r < oh; ++r) {
                                widenRow8To10Neon(reinterpret_cast<uint16_t *>(yDst + static_cast<size_t>(r) * ySt),
                                                  sTmpY.data() + static_cast<size_t>(r) * ow, ow);
                            }
                            for (uint32_t r = 0; r < oh / 2u; ++r) {
                                widenRow8To10Neon(reinterpret_cast<uint16_t *>(uvDst + static_cast<size_t>(r) * uvSt),
                                                  sTmpUV.data() + static_cast<size_t>(r) * ow, ow);
                            }
                        }
                    }
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
                if (!rendered) {
                    CFRelease(pb);
                    continue;
                }
                const double tIspMs = (CFAbsoluteTimeGetCurrent() - tIsp0) * 1000.0;

                if (IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb)) {
                    IOSurfaceSetValue(ios, CFSTR("IOSurfaceYCbCrMatrix"),
                                      useBt601 ? CFSTR("ITU_R_601_4") : CFSTR("ITU_R_709_2"));
                }
                CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                                      useP3 ? kCVImageBufferColorPrimaries_P3_D65 : kCVImageBufferColorPrimaries_ITU_R_709_2,
                                      kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                                      useBt601 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                                      kCVAttachmentMode_ShouldPropagate);
                metaDict[@"ValidBufferRect"] = @{ @"X": @0, @"Y": @0, @"Width": @(ow), @"Height": @(oh) };
                CVBufferSetAttachment(pb, (__bridge CFStringRef)kMetaKey,
                                      (__bridge CFDictionaryRef)metaDict, kCVAttachmentMode_ShouldPropagate);

                /* Re-check master ownership after Metal render so an outgoing master never delivers
                 * a stale/out-of-order PTS frame after the new lens has already handed off! */
                if (curIsMaster && cid != 1u && gWantedCam.load(std::memory_order_acquire) != static_cast<int>(cid)) {
                    CFRelease(pb);
                    continue;
                }
                const double tEmit0 = CFAbsoluteTimeGetCurrent();
                PixelBufHandlerBlock fn = (PixelBufHandlerBlock)blk;
                fn(pb, pts);
                const double tEmitMs = (CFAbsoluteTimeGetCurrent() - tEmit0) * 1000.0;
                delivered++;
                activeDelivered++;
                if (activeDelivered == 1 || [outId isEqualToString:kOutStill]) {
                    size_t eL = 0, eR = 0, eT = 0, eB = 0;
                    CVPixelBufferGetExtendedPixels(pb, &eL, &eR, &eT, &eB);
                    IOSurfaceRef iosDbg = CVPixelBufferGetIOSurface(pb);
                    camLog("stream[%u] EMIT out=%s (%ux%u fmt=0x%08x ext=%zu,%zu,%zu,%zu sH=%zu/%zu p3=%d bt601=%d pool=%d) act=%llu seq=%llu mtl=%d dt=(%.1f/%.1f/%.1fms)",
                           cid, outId.UTF8String, ow, oh, static_cast<unsigned>(actualFmt),
                           eL, eR, eT, eB,
                           iosDbg ? IOSurfaceGetHeightOfPlane(iosDbg, 0) : 0u,
                           iosDbg ? IOSurfaceGetHeightOfPlane(iosDbg, 1) : 0u,
                           useP3 ? 1 : 0, useBt601 ? 1 : 0, poolObj ? 1 : 0,
                           static_cast<unsigned long long>(activeDelivered),
                           static_cast<unsigned long long>(fm.sequence), gIsp[myPipe].isMetalActive() ? 1 : 0,
                           tAcqMs, tIspMs, tEmitMs);
                }
                CFRelease(pb);
                if (delivered == 30 || (delivered % 90 == 0)) {
                    /* Sample center 2x2 raw Bayer quad to confirm phase & absolute signal level */
                    const uint32_t cy = (fm.height / 2u) & ~1u;
                    const uint32_t cx = (fm.width / 2u) & ~3u;
                    const uint8_t *r0 = rawPtr + static_cast<size_t>(cy) * fm.lineBytes + (cx >> 2) * 5u;
                    const uint8_t *r1 = rawPtr + static_cast<size_t>(cy + 1u) * fm.lineBytes + (cx >> 2) * 5u;
                    const uint32_t q00 = (static_cast<uint32_t>(r0[0]) << 2) | (r0[4] & 3u);
                    const uint32_t q01 = (static_cast<uint32_t>(r0[1]) << 2) | ((r0[4] >> 2) & 3u);
                    const uint32_t q10 = (static_cast<uint32_t>(r1[0]) << 2) | (r1[4] & 3u);
                    const uint32_t q11 = (static_cast<uint32_t>(r1[1]) << 2) | ((r1[4] >> 2) & 3u);
                    camDbg("stream[%u] STAT d=%llu exp=%u ag=%u dg=%.1f fll=%u q=(%u,%u,%u,%u) lm=%.3f lk=%.3f p99=%.2f gr=(%.2f,%.2f) wb=(%.2f,%.2f) cct=%.0f dt=(%.1f/%.1f/%.1fms)",
                           cid, static_cast<unsigned long long>(delivered),
                           fm.expLines, fm.againReg, gIsp[myPipe].state3A().digitalGain, fm.fll,
                           q00, q01, q10, q11, lastMs.lumaMean, lastMs.lumaKey, lastMs.p99,
                           lastMs.greyRg, lastMs.greyBg, wbR, wbB, gIsp[myPipe].state3A().cct,
                           tAcqMs, tIspMs, tEmitMs);
                }
            }
            if (doStill && curIsMaster) {
                const bool fireFlash = (cid != 1u && st->flashMode == 1);
                if (fireFlash) {
                    houji_torch_set_permille(600u);
                    HoujiCamFrameMeta flashFm = {};
                    if (houji_cam_acquire_pipe(cli, 250u, static_cast<uint32_t>(myPipe), &flashFm)) {
                        const uint8_t *fPtr = houji_cam_slot_ptr(cli, flashFm.slotIdx, nullptr);
                        if (fPtr) { fm = flashFm; rawPtr = fPtr; }
                    }
                }
                /* Handle PreBracketFrameCaptureParams + UnifiedBracketed/TimeMachine/AE/Manual brackets */
                NSDictionary *preBp = [stillReqUnwrapped[kPreBrKey] isKindOfClass:[NSDictionary class]]
                                          ? stillReqUnwrapped[kPreBrKey] : nil;
                NSMutableArray *brFrames = [NSMutableArray array];
                for (NSString *bk in @[ kTmParamsKey, kUbParamsKey, kAeParamsKey, kManParamsKey ]) {
                    id arrObj = stillReqUnwrapped[bk];
                    if ([arrObj isKindOfClass:[NSArray class]] && ((NSArray *)arrObj).count > 0) {
                        [brFrames addObjectsFromArray:(NSArray *)arrObj];
                    }
                }
                id fp0 = brFrames.count > 0 ? brFrames[0] : preBp;
                auto fmtFpEn = [&](id enObj) -> NSString * {
                    if (!enObj) return @"nil";
                    if ([enObj isKindOfClass:[NSNumber class]]) {
                        return [NSString stringWithFormat:@"0x%x", [((NSNumber *)enObj) unsignedIntValue]];
                    }
                    if ([enObj isKindOfClass:[NSDictionary class]]) {
                        NSMutableArray *on = [NSMutableArray array];
                        for (NSString *ek in (NSDictionary *)enObj) {
                            if ([((NSDictionary *)enObj)[ek] boolValue]) [on addObject:ek];
                        }
                        return [on componentsJoinedByString:@","];
                    }
                    if ([enObj isKindOfClass:[NSArray class]]) {
                        return [(NSArray *)enObj componentsJoinedByString:@","];
                    }
                    return [NSString stringWithFormat:@"cls:%s", class_getName([enObj class])];
                };
                NSString *preEnStr = fmtFpEn(preBp ? preBp[kFpEnabledKey] : nil);
                NSString *preKeys  = preBp ? [[preBp allKeys] componentsJoinedByString:@","] : @"nil";
                NSString *fp0EnStr = fmtFpEn([fp0 isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)fp0)[kFpEnabledKey] : nil);
                NSString *fp0Keys  = [fp0 isKindOfClass:[NSDictionary class]]
                                         ? [[((NSDictionary *)fp0) allKeys] componentsJoinedByString:@","]
                                         : @"nil";
                const bool fp0HasRaw = [fp0 isKindOfClass:[NSDictionary class]] && ((NSDictionary *)fp0)[kFpRawBufKey] != nil;
                camLog("stream[%u] SHUTTER pre=%d(en=%s k=%.45s) nBr=%lu(en0=%s rawB=%d)",
                       cid, preBp ? 1 : 0, preEnStr.UTF8String, preKeys.UTF8String,
                       (unsigned long)brFrames.count, fp0EnStr.UTF8String, fp0HasRaw ? 1 : 0);
                camLog("stream[%u] SHUTTER fp0Keys=[%.140s]", cid, fp0Keys.UTF8String);

                id yuvEntry = handlersCopy[kOutStill];
                id yuvBlk = [yuvEntry isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)yuvEntry)[kPbHandler] : nil;
                id rawEntry = handlersCopy[kOutStillRaw];
                id rawBlk = [rawEntry isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)rawEntry)[kPbHandler] : nil;

                uint32_t yuvSent = 0u, rawSent = 0u;
                auto emitOneStill = [&](bool isPre, NSUInteger seq1, NSDictionary *fp, CMTime fPts, bool logDetail) {
                    if (isPre && fp && fp[@"BWAdaptiveBracketingNoPreBracketFrameParams"] != nil) return;
                    id fpEn = fp ? fp[kFpEnabledKey] : nil;
                    const bool hasRawBuf = (fp && fp[kFpRawBufKey] != nil && fp[kFpRawBufKey] != (id)[NSNull null]);
                    bool wantYuv = false, wantRaw = false;
                    if ([fpEn isKindOfClass:[NSNumber class]]) {
                        /* Verified from 22G100 _ubEnabledOutputsForCaptureFlags:
                         *   bit 0 (0x1) = StillImageRaw (SensorRaw / SoftISP)
                         *   bit 1 (0x2) = StillImage (YUV)
                         *   0x3         = Both StillImageRaw & StillImage */
                        const unsigned mask = [((NSNumber *)fpEn) unsignedIntValue];
                        wantRaw = ((mask & 1u) != 0u) || hasRawBuf;
                        wantYuv = ((mask & 2u) != 0u);
                        if (mask != 0u && !wantYuv && !wantRaw) wantYuv = true;
                    } else if ([fpEn isKindOfClass:[NSDictionary class]]) {
                        wantYuv = [((NSDictionary *)fpEn)[kOutStill] boolValue];
                        wantRaw = [((NSDictionary *)fpEn)[kOutStillRaw] boolValue] || hasRawBuf;
                    } else if ([fpEn isKindOfClass:[NSArray class]]) {
                        wantYuv = [(NSArray *)fpEn containsObject:kOutStill];
                        wantRaw = [(NSArray *)fpEn containsObject:kOutStillRaw] || hasRawBuf;
                    } else if (isPre) {
                        /* PreBracketFrameCaptureParams always delivers EV0 on StillImage YUV */
                        wantYuv = true;
                        wantRaw = false;
                    } else {
                        const bool delivStream = (fp && [fp[kFpDelivStrKey] boolValue]);
                        if (!delivStream) {
                            if (hasRawBuf) {
                                wantRaw = true;
                                wantYuv = false;
                            } else {
                                wantYuv = true;
                                wantRaw = false;
                            }
                        }
                    }
                    NSMutableDictionary *bm = [metaDict mutableCopy];
                    NSDictionary *fPtsDict = CFBridgingRelease(CMTimeCopyAsDictionary(fPts, kCFAllocatorDefault));
                    bm[kOrigPtsKey] = fPtsDict ?: @{};
                    const int64_t fPtsNs = (fPts.timescale > 0) ? ((fPts.value * 1000000000LL) / fPts.timescale) : ptsNs;
                    bm[kMetaTs] = @(fPtsNs);
                    if (isPre) {
                        bm[kPreBrMetaKey] = @YES;
                        [bm removeObjectForKey:kBrSeqKey];
                    } else {
                        [bm removeObjectForKey:kPreBrMetaKey];
                        if (seq1 > 0u) bm[kBrSeqKey] = @(seq1);
                        else [bm removeObjectForKey:kBrSeqKey];
                    }

                    if (wantYuv && yuvBlk && yuvBlk != (id)[NSNull null]) {
                        NSDictionary *cfg = configsCopy[kOutStill];
                        uint32_t ow = [cfg[kCfgW] unsignedIntValue] ?: 4032u;
                        uint32_t oh = [cfg[kCfgH] unsignedIntValue] ?: 3024u;
                        const OSType pfmt = [cfg[kCfgFmt] unsignedIntValue];
                        const bool vidRange = (pfmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                                               pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
                        const bool is10Bit  = (pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                                               pfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
                        CVPixelBufferRef pb = nullptr;
                        id poolObj = cfg[kCfgPool];
                        if (poolObj && poolObj != (id)[NSNull null] &&
                            CFGetTypeID((__bridge CFTypeRef)poolObj) == CVPixelBufferPoolGetTypeID()) {
                            CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, (__bridge CVPixelBufferPoolRef)poolObj, &pb);
                        }
                        if (!pb) pb = createNv12PixelBuffer(ow, oh, vidRange, is10Bit ? pfmt : 0);
                        if (pb) {
                            ow = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
                            oh = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
                            const OSType actualFmt = CVPixelBufferGetPixelFormatType(pb);
                            const bool out10Bit = (actualFmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                                                   actualFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
                            const bool renderFull = (!isPre && (seq1 == 0u || seq1 == 1u));
                            if (renderFull) {
                                HoujiIsp::RenderOpts ro = {};
                                ro.dstW = ow; ro.dstH = oh; ro.videoRange = vidRange; ro.highQuality = true; ro.bt601 = useBt601; ro.p3ColorSpace = useP3; ro.zoom = zoom * camOpticalCrop(cid); if (cid == 3u) { ro.shiftX = gTeleShiftX.load(std::memory_order_acquire); ro.shiftY = gTeleShiftY.load(std::memory_order_acquire); } else if (cid == 0u) { ro.shiftX = gWideShiftX.load(std::memory_order_acquire); ro.shiftY = gWideShiftY.load(std::memory_order_acquire); } else if (cid == 2u) { ro.shiftX = gUwShiftX.load(std::memory_order_acquire); ro.shiftY = gUwShiftY.load(std::memory_order_acquire); }
                                if (ow >= oh) { ro.rotateDeg = (cid == 1u) ? 180 : 0; ro.mirrorX = 0; }

                                /* M5 Low-Light Night MFNR: trigger only in genuine dark scenes (>=12x Rear / >=14x Front)
                                 * with fast 2-frame zero-copy fusion so daylight & indoor shutter stays instant. */
                                const uint32_t gUnity = HoujiIsp::camTuning(cid).gainUnity;
                                const float gainX = (gUnity > 0u)
                                    ? (static_cast<float>(gIsp[myPipe].state3A().curAgain) / static_cast<float>(gUnity))
                                    : 1.0f;
                                const float mfnrThresh = (cid == 1u) ? 14.0f : 12.0f;
                                static thread_local std::vector<uint8_t> sMfnrCopy0;
                                const uint8_t *mfnrPtrs[4] = { rawPtr, nullptr, nullptr, nullptr };
                                uint32_t mfnrCount = 1u;
                                if (gainX >= mfnrThresh && gIsp[myPipe].isMetalActive() && fm.frameBytes > 0u && fm.frameBytes <= 32u * 1024u * 1024u) {
                                    sMfnrCopy0.assign(rawPtr, rawPtr + fm.frameBytes);
                                    mfnrPtrs[0] = sMfnrCopy0.data();
                                    HoujiCamFrameMeta bfm = {};
                                    if (cli && houji_cam_acquire_pipe(cli, 100u, static_cast<uint32_t>(myPipe), &bfm) &&
                                        bfm.frameBytes == fm.frameBytes) {
                                        const uint8_t *bp = houji_cam_slot_ptr(cli, bfm.slotIdx, nullptr);
                                        if (bp) mfnrPtrs[mfnrCount++] = bp; /* Frame 2 zero-copy */
                                    }
                                    if (mfnrCount >= 2u) {
                                        camLog("M5-MFNR cam=%u frames=%u gain=%.1fx (%ux%u)", cid, mfnrCount, gainX, ow, oh);
                                    }
                                }

                                CVPixelBufferLockBaseAddress(pb, 0);
                                if (!out10Bit) {
                                    uint8_t *yP = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                    uint8_t *uP = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                                    if (yP && uP) {
                                        pthread_mutex_lock(&gMetalRenderLock);
                                        if (mfnrCount >= 2u) {
                                            gIsp[myPipe].renderNv12Mfnr(fm, mfnrPtrs, mfnrCount, ro, yP, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                                                                        uP, CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
                                        } else {
                                            gIsp[myPipe].renderNv12(fm, rawPtr, ro, yP, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                                                                    uP, CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
                                        }
                                        pthread_mutex_unlock(&gMetalRenderLock);
                                        padExtendedNv12Rows(pb, ow, oh);
                                    }
                                } else {
                                    static thread_local std::vector<uint8_t> sStillY, sStillUV;
                                    sStillY.resize(static_cast<size_t>(ow) * oh);
                                    sStillUV.resize(static_cast<size_t>(ow) * (oh / 2u));
                                    pthread_mutex_lock(&gMetalRenderLock);
                                    if (mfnrCount >= 2u) {
                                        gIsp[myPipe].renderNv12Mfnr(fm, mfnrPtrs, mfnrCount, ro, sStillY.data(), ow, sStillUV.data(), ow);
                                    } else {
                                        gIsp[myPipe].renderNv12(fm, rawPtr, ro, sStillY.data(), ow, sStillUV.data(), ow);
                                    }
                                    pthread_mutex_unlock(&gMetalRenderLock);
                                    uint8_t *yDst  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                    uint8_t *uvDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                                    const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                                    const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                                    if (yDst && uvDst && ySt >= static_cast<size_t>(ow) * 2u && uvSt >= static_cast<size_t>(ow) * 2u) {
                                        for (uint32_t r = 0; r < oh; ++r) {
                                            widenRow8To10Neon(reinterpret_cast<uint16_t *>(yDst + static_cast<size_t>(r) * ySt),
                                                              sStillY.data() + static_cast<size_t>(r) * ow, ow);
                                        }
                                        for (uint32_t r = 0; r < oh / 2u; ++r) {
                                            widenRow8To10Neon(reinterpret_cast<uint16_t *>(uvDst + static_cast<size_t>(r) * uvSt),
                                                              sStillUV.data() + static_cast<size_t>(r) * ow, ow);
                                        }
                                    }
                                }
                                CVPixelBufferUnlockBaseAddress(pb, 0);
                            }
                            bm[@"ValidBufferRect"] = @{ @"X": @0, @"Y": @0, @"Width": @(ow), @"Height": @(oh) };
                            CVBufferSetAttachment(pb, (__bridge CFStringRef)kMetaKey, (__bridge CFDictionaryRef)bm, kCVAttachmentMode_ShouldPropagate);
                            ((PixelBufHandlerBlock)yuvBlk)(pb, fPts);
                            CFRelease(pb);
                            yuvSent++;
                            if (logDetail) {
                                camLog("stream[%u] EMIT StillImage pre=%d seq=%lu (%ux%u fmt=0x%08x)",
                                       cid, isPre ? 1 : 0, (unsigned long)seq1, ow, oh, static_cast<unsigned>(actualFmt));
                            }
                        }
                    }

                    if (wantRaw && rawBlk && rawBlk != (id)[NSNull null]) {
                        CVPixelBufferRef rpb = nullptr;
                        id fpBuf = fp ? fp[kFpRawBufKey] : nil;
                        if (fpBuf && fpBuf != (id)[NSNull null] &&
                            CFGetTypeID((__bridge CFTypeRef)fpBuf) == CVPixelBufferGetTypeID()) {
                            rpb = (CVPixelBufferRef)CFRetain((__bridge CFTypeRef)fpBuf);
                        }
                        if (!rpb) {
                            id rPool = configsCopy[kOutStillRaw][kCfgPool];
                            if (rPool && rPool != (id)[NSNull null] &&
                                CFGetTypeID((__bridge CFTypeRef)rPool) == CVPixelBufferPoolGetTypeID()) {
                                CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, (__bridge CVPixelBufferPoolRef)rPool, &rpb);
                            }
                        }
                        if (rpb) {
                            const uint32_t rw = static_cast<uint32_t>(CVPixelBufferGetWidth(rpb));
                            const uint32_t rh = static_cast<uint32_t>(CVPixelBufferGetHeight(rpb));
                            const OSType rfmt = CVPixelBufferGetPixelFormatType(rpb);
                            const size_t rPl  = CVPixelBufferGetPlaneCount(rpb);
                            const size_t rBpr = CVPixelBufferGetBytesPerRow(rpb);
                            const size_t rSz  = CVPixelBufferGetDataSize(rpb);
                            if (rPl == 0u && (rfmt == kCVPixelFormatType_14Bayer_RGGB || rfmt == kCVPixelFormatType_16VersatileBayer) &&
                                rBpr >= static_cast<size_t>(rw) * 2u) {
                                CVPixelBufferLockBaseAddress(rpb, 0);
                                uint8_t *dstRaw = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(rpb));
                                if (dstRaw) {
                                    const uint32_t copyH = (fm.height < rh) ? fm.height : rh;
                                    const uint32_t copyW = (fm.width < rw) ? fm.width : rw;
                                    for (uint32_t y = 0; y < copyH; ++y) {
                                        const uint8_t *sr = rawPtr + static_cast<size_t>(y) * fm.lineBytes;
                                        uint16_t *dr = reinterpret_cast<uint16_t *>(dstRaw + static_cast<size_t>(y) * rBpr);
                                        for (uint32_t x = 0; x + 3u < copyW; x += 4u) {
                                            const size_t off = (static_cast<size_t>(x) * 5u) >> 2;
                                            const uint8_t lsbs = sr[off + 4u];
                                            dr[x + 0u] = static_cast<uint16_t>(((static_cast<uint32_t>(sr[off + 0u]) << 2) | ((lsbs >> 0) & 3u)) << 4);
                                            dr[x + 1u] = static_cast<uint16_t>(((static_cast<uint32_t>(sr[off + 1u]) << 2) | ((lsbs >> 2) & 3u)) << 4);
                                            dr[x + 2u] = static_cast<uint16_t>(((static_cast<uint32_t>(sr[off + 2u]) << 2) | ((lsbs >> 4) & 3u)) << 4);
                                            dr[x + 3u] = static_cast<uint16_t>(((static_cast<uint32_t>(sr[off + 3u]) << 2) | ((lsbs >> 6) & 3u)) << 4);
                                        }
                                    }
                                }
                                CVPixelBufferUnlockBaseAddress(rpb, 0);
                            }
                            bm[@"ValidBufferRect"] = @{ @"X": @0, @"Y": @0, @"Width": @(rw), @"Height": @(rh) };
                            bm[symStr("kFigCaptureStreamMetadata_StillImageRawValidBufferRect", @"StillImageRawValidBufferRect")] =
                                @{ @"X": @0, @"Y": @0, @"Width": @(rw), @"Height": @(rh) };
                            CVBufferSetAttachment(rpb, (__bridge CFStringRef)kMetaKey, (__bridge CFDictionaryRef)bm, kCVAttachmentMode_ShouldPropagate);
                            ((PixelBufHandlerBlock)rawBlk)(rpb, fPts);
                            CFRelease(rpb);
                            rawSent++;
                            if (logDetail) {
                                camLog("stream[%u] EMIT StillImageRaw pre=%d seq=%lu (%ux%u fmt=0x%08x pl=%zu bpr=%zu sz=%zu)",
                                       cid, isPre ? 1 : 0, (unsigned long)seq1, rw, rh, static_cast<unsigned>(rfmt), rPl, rBpr, rSz);
                            }
                        }
                    }
                };

                int64_t stepMs = 0;
                if (preBp) {
                    emitOneStill(true, 0u, preBp, pts, true);
                    stepMs += 1;
                }
                if (brFrames.count > 0u) {
                    for (NSUInteger bi = 0; bi < brFrames.count; ++bi) {
                        NSDictionary *fp = [brFrames[bi] isKindOfClass:[NSDictionary class]] ? brFrames[bi] : nil;
                        const CMTime bPts = CMTimeAdd(pts, CMTimeMake((stepMs + static_cast<int64_t>(bi)) * 1000000LL, 1000000000));
                        emitOneStill(false, bi + 1u, fp, bPts, (bi == 0u || bi + 1u == brFrames.count));
                    }
                } else if (!preBp) {
                    emitOneStill(false, 0u, nil, pts, true);
                }
                if (fireFlash) {
                    houji_torch_set_permille(static_cast<uint32_t>(fminf(fmaxf(st->torchLevel, 0.0f), 1.0f) * 1000.0f));
                }
                camLog("stream[%u] SHUTTER complete (pre=%d nBr=%lu yuv=%u raw=%u flash=%d)",
                       cid, preBp ? 1 : 0, (unsigned long)brFrames.count, yuvSent, rawSent, fireFlash ? 1 : 0);
                scheduleDcimCheck();
            }
        }
    }

    if (myPipe >= 0) {
        gPipeReady[myPipe].store(false, std::memory_order_release);
        houji_cam_stop_pipe(cli, static_cast<uint32_t>(myPipe));
        pthread_mutex_lock(&gHwLock);
        if (gPipeCam[myPipe] == static_cast<int>(cid)) gPipeCam[myPipe] = -1;
        if (gCamPipe[cid] == myPipe) gCamPipe[cid] = -1;
        pthread_mutex_unlock(&gHwLock);
        myPipe = -1;
    }
    camDbg("stream[%u] worker stopped (delivered=%llu)", cid, static_cast<unsigned long long>(delivered));
    return nullptr;
}

/* ---- FigCaptureStream callbacks ---- */
static OSStatus streamInvalidate(CMBaseObjectRef obj)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    if (!st) return 0;
    st->invalidated = true;
    st->stopFlag = true;
    if (st->threadAlive) {
        pthread_join(st->thread, nullptr);
        st->threadAlive = false;
    }
    return 0;
}

static void streamFinalize(CMBaseObjectRef obj)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    if (!st) return;
    streamInvalidate(obj);
    if (st->propsDict)      CFRelease(st->propsDict);
    if (st->formatsArray)   CFRelease(st->formatsArray);
    if (st->outputConfigs)  CFRelease(st->outputConfigs);
    if (st->outputHandlers) CFRelease(st->outputHandlers);
    if (st->outputsEnabled) CFRelease(st->outputsEnabled);
    if (st->supportedProps) CFRelease(st->supportedProps);
    if (st->stillReqDict)   CFRelease(st->stillReqDict);
    if (st->lastMetaDict)   CFRelease(st->lastMetaDict);
    if (st->loggedUnknowns) CFRelease(st->loggedUnknowns);
    pthread_mutex_destroy(&st->lock);
}

static CFStringRef streamCopyDebugDesc(CMBaseObjectRef obj)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    return CFStringCreateWithFormat(kCFAllocatorDefault, nullptr, CFSTR("HoujiFigCaptureStream[cam=%u]"), st ? st->camId : 99u);
}

static OSStatus streamCopyProperty(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *valueOut)
{
    (void)alloc;
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    if (!st || !key || !valueOut) return -12780;
    NSString *k = (__bridge NSString *)key;
    const CamStreamSpec &sp = kCamSpecs[st->camId];

    id val = nil;
    if ([k isEqualToString:symStr("kFigCaptureProperty_SupportedPropertiesDictionary", @"SupportedPropertiesDictionary")] ||
        [k isEqualToString:@"SupportedProperties"]) {
        val = (__bridge id)st->supportedProps;
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_PortType", @"PortType")]) {
        val = symStr(sp.portTypeSym, @(sp.portTypeFallback));
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_UniqueID", @"UniqueID")]) {
        val = @(sp.uniqueId);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SupportedFormatsArray", @"SupportedFormatsArray")]) {
        val = (__bridge id)st->formatsArray;
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FormatIndex", @"FormatIndex")]) {
        val = @(st->formatIndex);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MinimumFrameRate", @"MinimumFrameRate")]) {
        val = @(st->minFps);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MaximumFrameRate", @"MaximumFrameRate")]) {
        val = @(st->maxFps);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ModuleInfo", @"ModuleInfo")]) {
        const unsigned long sidNum = strtoul(sp.sensorIdStr, nullptr, 16);
        /* Note: 22G100 _FigMotionGetCameraCharacterizationData requires non-zero ModuleFocusID & ModuleActuatorID
         * to select _GetFocalLengthParametersFromArrayUsingModuleInfo (where D73 CameraSetup.plist [0] is wildcard). */
        val = @{
            symStr("kFigCapturePropertyValue_SensorID", @"sensorID"): @(sidNum),
            symStr("kFigCapturePropertyValue_ModuleLensID", @"ModuleLensID"): @1,
            symStr("kFigCapturePropertyValue_ModuleActuatorID", @"ModuleActuatorID"): @1,
            symStr("kFigCapturePropertyValue_ModuleIntegratorID", @"ModuleIntegratorID"): @1,
            symStr("kFigCapturePropertyValue_ModuleFocusID", @"ModuleFocusID"): @1,
            symStr("kFigCapturePropertyValue_ModuleIRFilterID", @"ModuleIRFilterID"): @1,
            symStr("kFigCapturePropertyValue_ModuleSerialNumberString", @"ModuleSerialNumberString"):
                [NSString stringWithFormat:@"HOUJI-CAM-%u", st->camId],
            symStr("kFigCapturePropertyValue_SensorSerialNumberString", @"SensorSerialNumberString"):
                [NSString stringWithFormat:@"HOUJI-SNS-%u", st->camId],
            @"SensorID": @(sidNum),
            @"SensorIDString": @(sp.sensorIdStr),
            @"ModuleIntegrators": @"Xiaomi-Houji",
            @"PortType": symStr(sp.portTypeSym, @(sp.portTypeFallback)),
        };
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SensorRawOutputBufferPoolRequirements", @"SensorRawOutputBufferPoolRequirements")]) {
        const uint32_t d73W = (st->camId == 1u) ? 4032u : 4224u;
        val = buildSensorRawPoolReqs(d73W, 3024u);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SupportedColorSpaces", @"SupportedColorSpaces")]) {
        val = @[ @0, @1 ]; /* sRGB + true Display P3_D65 (exact sRGB->P3 CCM matrix) */
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ColorSpace", @"ColorSpace")]) {
        pthread_mutex_lock(&st->lock);
        val = ((__bridge NSMutableDictionary *)st->propsDict)[k] ?: @0;
        pthread_mutex_unlock(&st->lock);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_YCbCrMatrix", @"YCbCrMatrix")]) {
        pthread_mutex_lock(&st->lock);
        val = ((__bridge NSMutableDictionary *)st->propsDict)[k] ?: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_601_4;
        pthread_mutex_unlock(&st->lock);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputsColorInfo", @"VideoOutputsColorInfo")]) {
        pthread_mutex_lock(&st->lock);
        NSMutableDictionary *pd = (__bridge NSMutableDictionary *)st->propsDict;
        NSMutableDictionary *oc = (__bridge NSMutableDictionary *)st->outputConfigs;
        const int cs = [pd[symStr("kFigCaptureStreamProperty_ColorSpace", @"ColorSpace")] intValue];
        NSString *streamMat = pd[symStr("kFigCaptureStreamProperty_YCbCrMatrix", @"YCbCrMatrix")]
                                  ?: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_601_4;
        NSDictionary *stillCfg = oc[symStr("kFigCaptureStreamVideoOutputID_StillImage", @"StillImage")];
        NSString *stillMatKey = symStr("kFigCaptureStreamStillImageOutputConfigurationKey_YCbCrMatrix", @"YCbCrMatrix");
        NSString *stillMat = ([stillCfg isKindOfClass:[NSDictionary class]] ? stillCfg[stillMatKey] : nil) ?: streamMat;
        pthread_mutex_unlock(&st->lock);
        NSDictionary *streamInfo = buildColorInfoDict(cs, streamMat);
        NSDictionary *stillInfo  = buildColorInfoDict(cs, stillMat);
        val = @{
            symStr("kFigCaptureStreamVideoOutputID_PrimaryScaler", @"PrimaryScaler"): streamInfo,
            symStr("kFigCaptureStreamVideoOutputID_SecondaryScaler", @"SecondaryScaler"): streamInfo,
            symStr("kFigCaptureStreamVideoOutputID_IntermediateTap", @"IntermediateTap"): streamInfo,
            symStr("kFigCaptureStreamVideoOutputID_StillImage", @"StillImage"): stillInfo,
            symStr("kFigCaptureStreamVideoOutputID_StillImageIntermediateTap", @"StillImageIntermediateTap"): stillInfo,
        };
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputGeometricDistortionCorrectedRects", @"VideoOutputGeometricDistortionCorrectedRects")]) {
        NSDictionary *unitRect = @{ @"X": @0.0, @"Y": @0.0, @"Width": @1.0, @"Height": @1.0 };
        val = @{
            symStr("kFigCaptureStreamVideoOutputID_PrimaryScaler", @"PrimaryScaler"): unitRect,
            symStr("kFigCaptureStreamVideoOutputID_SecondaryScaler", @"SecondaryScaler"): unitRect,
            symStr("kFigCaptureStreamVideoOutputID_IntermediateTap", @"IntermediateTap"): unitRect,
            symStr("kFigCaptureStreamVideoOutputID_StillImage", @"StillImage"): unitRect,
            symStr("kFigCaptureStreamVideoOutputID_StillImageIntermediateTap", @"StillImageIntermediateTap"): unitRect,
        };
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FocalLength", @"FocalLength")]) {
        val = @(sp.focalLengthMm);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_LensFNumber", @"LensFNumber")]) {
        val = @(sp.fNumber);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_PixelSize", @"PixelSize")]) {
        val = @(sp.pixelSizeUm);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SensorDimensions", @"SensorDimensions")]) {
        const uint32_t d73W = (st->camId == 1u) ? 4032u : 4224u;
        const uint32_t d73H = 3024u;
        val = @{ @"Width": @(d73W), @"Height": @(d73H) };
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_OpticalCenter", @"OpticalCenter")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_OpticalCenterCalibratedForBackWideFieldOfView", @"OpticalCenterCalibratedForBackWideFieldOfView")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_OpticalCenterCalibratedForNarrowerFieldOfView", @"OpticalCenterCalibratedForNarrowerFieldOfView")]) {
        const float cx = (st->camId == 1u) ? 2016.0f : 2112.0f;
        const float cy = 1512.0f;
        val = @{ @"X": @(cx), @"Y": @(cy) };
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_HasAutoFocusPositionSensor", @"HasAutoFocusPositionSensor")]) {
        val = @(sp.hasAf);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SupportedSphereModes", @"SupportedSphereModes")]) {
        val = @[];
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_CalibratedRotationAngle", @"CalibratedRotationAngle")]) {
        val = @(0.0f);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_CalibrationValidRadiusForFullFieldOfView", @"CalibrationValidRadiusForFullFieldOfView")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_CalibrationValidRadiusForNarrowerFieldOfView", @"CalibrationValidRadiusForNarrowerFieldOfView")]) {
        val = @(1.0f);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_CameraViewMatrix", @"CameraViewMatrix")]) {
        /* 22G100 CMCapture _BWInvertRowMajorViewMatrixData copies [data length] into a 48-byte (3x4 float) stack buffer! */
        static const float kId3x4[12] = { 1,0,0,0, 0,1,0,0, 0,0,1,0 };
        val = [NSData dataWithBytes:kId3x4 length:sizeof(kId3x4)];
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SynchronizedStreamsSlaveConfiguration", @"SynchronizedStreamsSecondaryStreamConfiguration")]) {
        val = @{};
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ZoomFactor", @"ZoomFactor")]) {
        val = @(st->zoomFactor);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_TorchLevel", @"TorchLevel")]) {
        val = @(st->torchLevel);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FlashMode", @"FlashMode")]) {
        val = @(st->flashMode);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_HighCurrentTorchEnabled", @"HighCurrentTorchEnabled")]) {
        val = @NO;
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ExposureBias", @"ExposureBias")]) {
        pthread_mutex_lock(&st->lock);
        val = ((__bridge NSMutableDictionary *)st->propsDict)[k] ?: @0.0f;
        pthread_mutex_unlock(&st->lock);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MinimumFocusDistanceFacingUp", @"MinimumFocusDistanceFacingUp")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_MinimumFocusDistanceFacingDown", @"MinimumFocusDistanceFacingDown")]) {
        val = @(10);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MultipleOutputSupportEnabled", @"MultipleOutputSupportEnabled")]) {
        val = @YES;
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputConfigurations", @"VideoOutputConfigurations")]) {
        pthread_mutex_lock(&st->lock);
        val = [(__bridge NSDictionary *)st->outputConfigs copy];
        pthread_mutex_unlock(&st->lock);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputsEnabled", @"VideoOutputsEnabled")]) {
        pthread_mutex_lock(&st->lock);
        val = [(__bridge NSDictionary *)st->outputsEnabled copy];
        pthread_mutex_unlock(&st->lock);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_Clock", @"Clock")]) {
        CMClockRef clk = CMClockGetHostTimeClock();
        if (clk) CFRetain(clk);
        *reinterpret_cast<CFTypeRef *>(valueOut) = clk;
        return 0;
    } else {
        pthread_mutex_lock(&st->lock);
        val = ((__bridge NSMutableDictionary *)st->propsDict)[k];
        pthread_mutex_unlock(&st->lock);
    }

    if (val) {
        *reinterpret_cast<CFTypeRef *>(valueOut) = CFRetain((__bridge CFTypeRef)val);
        return 0;
    }
    pthread_mutex_lock(&st->lock);
    NSMutableSet *seen = (__bridge NSMutableSet *)st->loggedUnknowns;
    const bool firstLog = (seen && ![seen containsObject:k] && st->unknownPropLogs < 120u);
    if (firstLog) {
        [seen addObject:k];
        st->unknownPropLogs++;
    }
    pthread_mutex_unlock(&st->lock);
    if (firstLog) {
        camLog("stream[%u] CopyProperty UNHANDLED: %s", st->camId, k.UTF8String);
    }
    return -12787; /* kCMBaseObjectError_PropertyNotFound */
}

static OSStatus streamSetProperty(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    if (!st || !key) return -12780;
    NSString *k = (__bridge NSString *)key;
    id v = (__bridge id)value;

    pthread_mutex_lock(&st->lock);
    if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FormatIndex", @"FormatIndex")]) {
        st->formatIndex = [v intValue];
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MinimumFrameRate", @"MinimumFrameRate")]) {
        st->minFps = [v floatValue];
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MaximumFrameRate", @"MaximumFrameRate")]) {
        st->maxFps = [v floatValue];
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_MultipleOutputSupportEnabled", @"MultipleOutputSupportEnabled")]) {
        /* Always enabled */
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ZoomFactor", @"ZoomFactor")]) {
        st->zoomFactor = fmaxf([v floatValue], 1.0f);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputConfigurations", @"VideoOutputConfigurations")]) {
        if ([v isKindOfClass:[NSDictionary class]]) {
            NSMutableDictionary *dstCfgs = (__bridge NSMutableDictionary *)st->outputConfigs;
            for (NSString *ok in (NSDictionary *)v) {
                id oc = ((NSDictionary *)v)[ok];
                if ([oc isKindOfClass:[NSDictionary class]]) {
                    NSDictionary *prev = [dstCfgs[ok] isKindOfClass:[NSDictionary class]] ? dstCfgs[ok] : nil;
                    NSMutableDictionary *merged = prev ? [NSMutableDictionary dictionaryWithDictionary:prev]
                                                       : [NSMutableDictionary dictionary];
                    [merged addEntriesFromDictionary:(NSDictionary *)oc];
                    dstCfgs[ok] = merged;
                } else {
                    dstCfgs[ok] = oc;
                }
            }
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputHandlers", @"VideoOutputHandlers")]) {
        if ([v isKindOfClass:[NSDictionary class]]) {
            [(__bridge NSMutableDictionary *)st->outputHandlers addEntriesFromDictionary:v];
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_VideoOutputsEnabled", @"VideoOutputsEnabled")]) {
        if ([v isKindOfClass:[NSDictionary class]]) {
            [(__bridge NSMutableDictionary *)st->outputsEnabled addEntriesFromDictionary:v];
            NSMutableArray *onList = [NSMutableArray array];
            for (NSString *ok in (NSDictionary *)v) {
                if ([((NSDictionary *)v)[ok] boolValue]) [onList addObject:ok];
            }
            camDbg("stream[%u] OutputsEnabled=[%s]", st->camId, [onList componentsJoinedByString:@","].UTF8String);
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_StillImageCaptureNow", @"StillImageCaptureNow")]) {
        /* When Spatial OverCapture is OFF, BWFigVideoCaptureDevice._captureStillImageNowOnStreamWithOptions:
         * sends StillImageCaptureNow to _captureStream (stream[0]) with SynchronizedStreamsDeliverFromPrimaryStreamOnly=YES
         * even when 0.5x (cam=2) or 3x (cam=3) is the active primary lens. Route directly to the active back camera! */
        const int wc = gWantedCam.load(std::memory_order_acquire);
        HoujiStreamStorage *target = st;
        if (st->camId != 1u && (wc == 0 || wc == 2 || wc == 3) && wc != static_cast<int>(st->camId) && gLiveStreams[wc]) {
            target = gLiveStreams[wc];
        }
        NSDictionary *vCopy = [v isKindOfClass:[NSDictionary class]] ? [(NSDictionary *)v copy] : nil;
        if (target != st) {
            pthread_mutex_unlock(&st->lock);
            pthread_mutex_lock(&target->lock);
            target->stillRequested = true;
            if (target->stillReqDict) { CFRelease(target->stillReqDict); target->stillReqDict = nullptr; }
            if (vCopy) target->stillReqDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)vCopy));
            pthread_mutex_unlock(&target->lock);
            camLog("stream[%u] SHUTTER -> routed to primary cam=%u (keys=%.100s)",
                   st->camId, target->camId,
                   vCopy ? [[vCopy allKeys] componentsJoinedByString:@","].UTF8String : "nil");
            return 0;
        }
        st->stillRequested = true;
        if (st->stillReqDict) { CFRelease(st->stillReqDict); st->stillReqDict = nullptr; }
        if (vCopy) {
            st->stillReqDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)vCopy));
            NSString *ks = [[vCopy allKeys] componentsJoinedByString:@","];
            camLog("stream[%u] SHUTTER keys=[%.130s]", st->camId, ks.UTF8String);
        } else {
            camLog("stream[%u] SHUTTER StillImageCaptureNow!", st->camId);
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_TorchLevel", @"TorchLevel")]) {
        st->torchLevel = [v floatValue];
        camLog("stream[%u] SetProperty TorchLevel=%.2f", st->camId, st->torchLevel);
        if (st->camId == 0u) {
            houji_torch_set_permille(static_cast<uint32_t>(fminf(fmaxf(st->torchLevel, 0.0f), 1.0f) * 1000.0f));
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FlashMode", @"FlashMode")]) {
        st->flashMode = [v intValue];
        camLog("stream[%u] SetProperty FlashMode=%d", st->camId, st->flashMode);
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_ManualFocusNow", @"ManualFocusNow")]) {
        float pos = [v isKindOfClass:[NSNumber class]] ? [v floatValue] : 0.5f;
        st->lensPosition = fminf(fmaxf(pos, 0.0f), 1.0f);
        if (st->camId == 0u || st->camId == 3u) {
            uint32_t dac = 500u;
            pthread_mutex_lock(&gHwLock);
            const int fp = gCamPipe[st->camId];
            HoujiCamClient *fCli = gHwClient;
            pthread_mutex_unlock(&gHwLock);
            if (fp >= 0) {
                pthread_mutex_lock(&gMetalRenderLock);
                gIsp[fp].afMut().setManual(st->lensPosition, dac);
                pthread_mutex_unlock(&gMetalRenderLock);
                if (fCli) houji_cam_set_focus_pipe(fCli, dac, static_cast<uint32_t>(fp));
            }
            camLog("AF[cam=%u] ManualFocus norm=%.2f dac=%u", st->camId, st->lensPosition, dac);
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_FocusWindow", @"FocusWindow")] ||
               [k isEqualToString:@"FocusRegion"] || [k isEqualToString:@"FocusRegionArray"] ||
               [k isEqualToString:@"AutoFocusRegions"] || [k isEqualToString:@"FocusPointOfInterest"]) {
        ((__bridge NSMutableDictionary *)st->propsDict)[k] = v ?: (id)[NSNull null];
        auto parseRoiObj = [&](id obj, float &x0, float &y0, float &x1, float &y1) -> bool {
            if (!obj) return false;
            if ([obj isKindOfClass:[NSArray class]]) {
                NSArray *a = (NSArray *)obj;
                if (a.count == 4 && [a[0] isKindOfClass:[NSNumber class]]) {
                    const float x = [a[0] floatValue], y = [a[1] floatValue];
                    const float w = fmaxf([a[2] floatValue], 0.18f), h = fmaxf([a[3] floatValue], 0.18f);
                    x0 = x; y0 = y; x1 = x + w; y1 = y + h;
                    return true;
                }
                if (a.count >= 1) obj = a[0];
            }
            if ([obj isKindOfClass:[NSDictionary class]]) {
                NSDictionary *rd = (NSDictionary *)obj;
                if (rd[@"X"] && rd[@"Y"] && rd[@"Width"] && rd[@"Height"]) {
                    const float x = [rd[@"X"] floatValue], y = [rd[@"Y"] floatValue];
                    const float w = fmaxf([rd[@"Width"] floatValue], 0.18f), h = fmaxf([rd[@"Height"] floatValue], 0.18f);
                    x0 = x; y0 = y; x1 = x + w; y1 = y + h;
                    return true;
                }
                if (rd[@"X"] && rd[@"Y"]) {
                    const float cx = [rd[@"X"] floatValue], cy = [rd[@"Y"] floatValue];
                    x0 = cx - 0.15f; y0 = cy - 0.15f; x1 = cx + 0.15f; y1 = cy + 0.15f;
                    return true;
                }
            }
            return false;
        };
        float x0 = 0.30f, y0 = 0.30f, x1 = 0.70f, y1 = 0.70f;
        if (parseRoiObj(v, x0, y0, x1, y1)) {
            st->focusRoi[0] = x0; st->focusRoi[1] = y0; st->focusRoi[2] = x1; st->focusRoi[3] = y1;
            st->hasFocusRoi = true;
            camDbg("AF[cam=%u] SetROI(%s)=(%.2f,%.2f..%.2f,%.2f)", st->camId, k.UTF8String, x0, y0, x1, y1);
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_AutoFocusNow", @"AutoFocusNow")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_FocusNow", @"FocusNow")] ||
               [k isEqualToString:symStr("kFigCaptureStreamProperty_ContinuousAutoFocusNow", @"ContinuousAutoFocusNow")]) {
        const bool isCaf = [k isEqualToString:symStr("kFigCaptureStreamProperty_ContinuousAutoFocusNow", @"ContinuousAutoFocusNow")];
        if (st->camId == 0u || st->camId == 3u) {
            float rx0 = 0.30f, ry0 = 0.30f, rx1 = 0.70f, ry1 = 0.70f;
            bool hasRoi = false;
            auto extractRect = [&](id roiObj) -> bool {
                if (!roiObj) return false;
                if ([roiObj isKindOfClass:[NSArray class]]) {
                    NSArray *a = (NSArray *)roiObj;
                    if (a.count == 4 && [a[0] isKindOfClass:[NSNumber class]]) {
                        const float x = [a[0] floatValue], y = [a[1] floatValue];
                        const float w = fmaxf([a[2] floatValue], 0.18f), h = fmaxf([a[3] floatValue], 0.18f);
                        rx0 = x; ry0 = y; rx1 = x + w; ry1 = y + h;
                        return true;
                    }
                    if (a.count >= 1) roiObj = a[0];
                }
                if ([roiObj isKindOfClass:[NSDictionary class]]) {
                    NSDictionary *rd = (NSDictionary *)roiObj;
                    if (rd[@"X"] && rd[@"Y"] && rd[@"Width"] && rd[@"Height"]) {
                        const float x = [rd[@"X"] floatValue], y = [rd[@"Y"] floatValue];
                        const float w = fmaxf([rd[@"Width"] floatValue], 0.18f), h = fmaxf([rd[@"Height"] floatValue], 0.18f);
                        rx0 = x; ry0 = y; rx1 = x + w; ry1 = y + h;
                        return true;
                    }
                    if (rd[@"X"] && rd[@"Y"]) {
                        const float cx = [rd[@"X"] floatValue], cy = [rd[@"Y"] floatValue];
                        rx0 = cx - 0.15f; ry0 = cy - 0.15f; rx1 = cx + 0.15f; ry1 = cy + 0.15f;
                        return true;
                    }
                }
                return false;
            };
            if ([v isKindOfClass:[NSDictionary class]]) {
                NSDictionary *d = (NSDictionary *)v;
                id roiObj = d[@"FocusRegionArray"] ?: d[@"FocusRegion"] ?: d[@"RegionOfInterest"] ?: d[@"FocusWindow"] ?: d[@"FocusPointOfInterest"] ?: d;
                hasRoi = extractRect(roiObj);
            } else if ([v isKindOfClass:[NSArray class]]) {
                hasRoi = extractRect(v);
            }
            if (!hasRoi && st->hasFocusRoi && !isCaf) {
                rx0 = st->focusRoi[0]; ry0 = st->focusRoi[1]; rx1 = st->focusRoi[2]; ry1 = st->focusRoi[3];
                hasRoi = true;
            }
            pthread_mutex_lock(&gHwLock);
            const int fp = gCamPipe[st->camId];
            pthread_mutex_unlock(&gHwLock);
            if (fp >= 0) {
                pthread_mutex_lock(&gMetalRenderLock);
                if (gIsp[fp].af().isEnabled()) {
                    if (hasRoi) gIsp[fp].afMut().setRoi(rx0, ry0, rx1, ry1);
                    else gIsp[fp].afMut().resetRoi();
                    gIsp[fp].afMut().triggerSweep(isCaf);
                }
                pthread_mutex_unlock(&gMetalRenderLock);
            }
            static uint32_t sAfLogN = 0u;
            if (++sAfLogN <= 6u && v && !hasRoi) {
                NSString *vd = [[v description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
                camLog("AF[cam=%u] %s roi=(%.2f,%.2f..%.2f,%.2f) val=%.80s", st->camId, isCaf ? "CAF" : "TAP-AF", rx0, ry0, rx1, ry1, vd.UTF8String);
            } else {
                camLog("AF[cam=%u] %s roi=(%.2f,%.2f..%.2f,%.2f)", st->camId, isCaf ? "CAF" : "TAP-AF", rx0, ry0, rx1, ry1);
            }
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_LockAFNow", @"LockAFNow")]) {
        if (st->camId == 0u || st->camId == 3u) {
            pthread_mutex_lock(&gHwLock);
            const int fp = gCamPipe[st->camId];
            pthread_mutex_unlock(&gHwLock);
            if (fp >= 0) {
                pthread_mutex_lock(&gMetalRenderLock);
                gIsp[fp].afMut().setLocked(true);
                pthread_mutex_unlock(&gMetalRenderLock);
            }
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_SynchronizedStreamsSlaveConfiguration", @"SynchronizedStreamsSecondaryStreamConfiguration")]) {
        if ([v isKindOfClass:[NSDictionary class]]) {
            ((__bridge NSMutableDictionary *)st->propsDict)[k] = v;
            NSString *kStrEn = symStr("kFigCaptureStreamSynchronizedStreamsSlaveConfigurationKey_StreamingOutputsEnabled", @"StreamingOutputsEnabled");
            id se = ((NSDictionary *)v)[kStrEn];
            if (se) {
                const bool en = [se boolValue];
                if (st->slaveStreamingEnabled != en) {
                    st->slaveStreamingEnabled = en;
                    camLog("stream[%u] SlaveConfig StreamingOutputsEnabled=%d", st->camId, en ? 1 : 0);
                }
            }
        }
    } else if (v) {
        ((__bridge NSMutableDictionary *)st->propsDict)[k] = v;
        if ([k containsString:@"Still"] || [k containsString:@"Capture"] || [k containsString:@"TimeMachine"] || [k containsString:@"Bracket"]) {
            camLog("stream[%u] SetProperty(other) %s", st->camId, k.UTF8String);
        }
    }
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static OSStatus streamStart(FigCaptureStreamRef stream)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(stream));
    if (!st || st->invalidated) return -12785;
    camDbg("stream[%u] streamStart() called!", st->camId);
    pthread_mutex_lock(&gHwLock);
    gStreamStarted[st->camId] = true;
    if (st->camId < 4u) gLiveStreams[st->camId] = st;
    const int curW = gWantedCam.load(std::memory_order_acquire);
    if (st->camId == 1u || curW < 0 || curW == 1) {
        gWantedCam.store(static_cast<int>(st->camId), std::memory_order_release);
        wakeSyncWaiters();
    }
    pthread_mutex_unlock(&gHwLock);

    pthread_mutex_lock(&st->lock);
    if (!st->running) {
        st->stopFlag = false;
        st->running = true;
        if (pthread_create(&st->thread, nullptr, streamWorkerMain, st) == 0) {
            st->threadAlive = true;
        } else {
            st->running = false;
            pthread_mutex_unlock(&st->lock);
            return -12780;
        }
    }
    pthread_mutex_unlock(&st->lock);
    if (gCm.getNotifCenter && gCm.postNotif) {
        NSString *n = symStr("kFigCaptureStreamNotification_StreamStarted", @"StreamStarted");
        gCm.postNotif(gCm.getNotifCenter(), (__bridge CFStringRef)n, stream, nullptr);
    }
    return 0;
}

static OSStatus streamStop(FigCaptureStreamRef stream)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(stream));
    if (!st) return 0;
    pthread_mutex_lock(&st->lock);
    const bool wasRunning = st->running;
    st->stopFlag = true;
    const bool alive = st->threadAlive;
    st->threadAlive = false;
    st->running = false;
    pthread_mutex_unlock(&st->lock);
    pthread_mutex_lock(&gSyncClockLock);
    pthread_cond_broadcast(&gSyncClockCond);
    pthread_mutex_unlock(&gSyncClockLock);
    if (wasRunning) {
        camDbg("stream[%u] streamStop() called!", st->camId);
    }
    pthread_mutex_lock(&gHwLock);
    gStreamStarted[st->camId] = false;
    if (st->camId < 4u && gLiveStreams[st->camId] == st) gLiveStreams[st->camId] = nullptr;
    if (gWantedCam.load(std::memory_order_acquire) == static_cast<int>(st->camId)) {
        /* Do not auto-promote another rear stream (cam=0) while tearing down Back Triple
         * (e.g. 0.5x->Front or 3x->Close), avoiding a wasted 350ms 2-frame Wide hardware boot. */
        const int nextWanted = (st->camId != 1u && gStreamStarted[1]) ? 1 : -1;
        gWantedCam.store(nextWanted, std::memory_order_release);
        wakeSyncWaiters();
    }
    pthread_mutex_unlock(&gHwLock);

    if (alive) pthread_join(st->thread, nullptr);
    if (gCm.getNotifCenter && gCm.postNotif) {
        NSString *n = symStr("kFigCaptureStreamNotification_StreamStopped", @"StreamStopped");
        gCm.postNotif(gCm.getNotifCenter(), (__bridge CFStringRef)n, stream, nullptr);
    }
    return 0;
}

static OSStatus streamAddAttachments(FigCaptureStreamRef stream, CMSampleBufferRef sbuf, CFDictionaryRef)
{
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(stream));
    if (!st || !sbuf) return 0;
    NSString *kMetaKey = symStr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", @"MetadataDictionary");
    if (!CMGetAttachment(sbuf, (__bridge CFStringRef)kMetaKey, nullptr)) {
        pthread_mutex_lock(&st->lock);
        CFTypeRef md = st->lastMetaDict ? CFRetain(st->lastMetaDict) : nullptr;
        pthread_mutex_unlock(&st->lock);
        if (md) {
            CMSetAttachment(sbuf, (__bridge CFStringRef)kMetaKey, md, kCMAttachmentMode_ShouldPropagate);
            CFRelease(md);
        }
    }
    return 0;
}
static OSStatus streamEnqueueReaction(FigCaptureStreamRef, CFStringRef) { return 0; }

static const HoujiCMBaseClass kHoujiStreamBaseClass = {
    1u, sizeof(HoujiStreamStorage), nullptr,
    streamInvalidate, streamFinalize, streamCopyDebugDesc, streamCopyProperty, streamSetProperty, nullptr,
    { nullptr, nullptr, nullptr }
};
static const HoujiFigCaptureStreamClass kHoujiStreamClass = {
    3u, streamStart, streamStop, streamAddAttachments, streamEnqueueReaction, { nullptr }
};
static const HoujiFigCaptureStreamVTable kHoujiStreamVTable = {
    0u, &kHoujiStreamBaseClass, &kHoujiStreamClass
};

/* ---- FigCaptureSynchronizedStreamsGroup callbacks ---- */
static OSStatus syncGroupInvalidate(CMBaseObjectRef) { return 0; }
static void syncGroupFinalize(CMBaseObjectRef obj)
{
    HoujiSyncGroupStorage *g = static_cast<HoujiSyncGroupStorage *>(gCm.getStorage(obj));
    if (!g) return;
    if (g->streamsArray)   CFRelease(g->streamsArray);
    if (g->activeStreams)  CFRelease(g->activeStreams);
    if (g->propsDict)      CFRelease(g->propsDict);
    if (g->supportedProps) CFRelease(g->supportedProps);
    if (g->loggedUnknowns) CFRelease(g->loggedUnknowns);
}
static CFStringRef syncGroupDebugDesc(CMBaseObjectRef) { return CFSTR("HoujiFigCaptureSyncGroup"); }
static OSStatus syncGroupCopyProp(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef, void *valueOut)
{
    HoujiSyncGroupStorage *g = static_cast<HoujiSyncGroupStorage *>(gCm.getStorage(obj));
    if (!g || !key || !valueOut) return -12780;
    NSString *k = (__bridge NSString *)key;
    id val = nil;
    if ([k isEqualToString:symStr("kFigCaptureProperty_SupportedPropertiesDictionary", @"SupportedPropertiesDictionary")] ||
        [k isEqualToString:@"SupportedProperties"]) {
        val = (__bridge id)g->supportedProps;
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SupportedStreams", @"SupportedStreams")]) {
        val = (__bridge id)g->streamsArray;
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_ActiveStreams", @"ActiveStreams")]) {
        val = (__bridge id)g->activeStreams;
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationPrimaryStream", @"SynchronizationPrimaryStream")] ||
               [k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationMaster", @"SynchronizationMaster")]) {
        val = (__bridge id)g->masterStream;
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_BaseZoomFactorsByPortType", @"BaseZoomFactorsByPortType")]) {
        val = @{
            symStr("kFigCapturePortType_BackFacingSuperWideCamera", @"PortTypeBackSuperWide"): @1.0f,
            symStr("kFigCapturePortType_BackFacingCamera", @"PortTypeBack"): @(23.0f / 14.0f),
            symStr("kFigCapturePortType_BackFacingTelephotoCamera", @"PortTypeBackTelephoto"): @(75.0f / 14.0f),
        };
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SensorRawOutputBufferPoolRequirements", @"SensorRawOutputBufferPoolRequirements")]) {
        val = buildSensorRawPoolReqs(4224u, 3024u);
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfigurationSupportedKeys", @"MasterConfigurationSupportedKeys")]) {
        val = @[
            symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_Master", @"Master"),
            symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_SlaveConfigurationByPortType", @"SlaveConfigurationByPortType"),
            symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoFocusControlMaster", @"AutoFocusControlMaster"),
            symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoExposureControlMaster", @"AutoExposureControlMaster"),
            symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_AutoWhiteBalanceControlMaster", @"AutoWhiteBalanceControlMaster"),
        ];
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfigurationSupportedKeys", @"PrimaryStreamConfigurationSupportedKeys")]) {
        val = @[
            symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_PrimaryStream", @"PrimaryStream"),
            symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_SecondaryStreamConfigurationByPortType", @"SecondaryStreamConfigurationByPortType"),
            symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoFocusControlStream", @"AutoFocusControlStream"),
            symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoExposureControlStream", @"AutoExposureControlStream"),
            symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_AutoWhiteBalanceControlStream", @"AutoWhiteBalanceControlStream"),
        ];
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfiguration", @"MasterConfiguration")]) {
        val = ((__bridge NSMutableDictionary *)g->propsDict)[k]
           ?: (g->masterStream ? @{ symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_Master", @"Master"): (__bridge id)g->masterStream } : @{});
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfiguration", @"PrimaryStreamConfiguration")]) {
        val = ((__bridge NSMutableDictionary *)g->propsDict)[k]
           ?: (g->masterStream ? @{ symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_PrimaryStream", @"PrimaryStream"): (__bridge id)g->masterStream } : @{});
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_MinimumMasterToSlaveFrameRateRatio", @"MinimumMasterToSlaveFrameRateRatio")] ||
               [k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_MinimumPrimaryToSecondaryFrameRateRatio", @"MinimumPrimaryToSecondaryFrameRateRatio")]) {
        val = ((__bridge NSMutableDictionary *)g->propsDict)[k] ?: @1;
    } else {
        val = ((__bridge NSMutableDictionary *)g->propsDict)[k];
    }
    if (val) {
        *reinterpret_cast<CFTypeRef *>(valueOut) = CFRetain((__bridge CFTypeRef)val);
        return 0;
    }
    camLog("syncGroup CopyProperty UNHANDLED: %s", k.UTF8String);
    return -12787;
}
static OSStatus syncGroupSetProp(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value)
{
    HoujiSyncGroupStorage *g = static_cast<HoujiSyncGroupStorage *>(gCm.getStorage(obj));
    if (!g || !key) return -12780;
    NSString *k = (__bridge NSString *)key;
    if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_ActiveStreams", @"ActiveStreams")] && value) {
        if (g->activeStreams) CFRelease(g->activeStreams);
        g->activeStreams = const_cast<void *>(CFRetain(value));
        NSArray *arr = (__bridge NSArray *)value;
        NSMutableArray *ids = [NSMutableArray array];
        int firstCid = -1;
        const int lastRear = gLastRearCam.load(std::memory_order_acquire);
        bool hasLastRear = false;
        for (id sObj in arr) {
            HoujiStreamStorage *ss = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
            if (ss && ss->camId < 4u) {
                [ids addObject:@(ss->camId)];
                if (firstCid < 0) firstCid = static_cast<int>(ss->camId);
                if (static_cast<int>(ss->camId) == lastRear) hasLastRear = true;
            }
        }
        const int pickCid = hasLastRear ? lastRear : firstCid;
        if (pickCid >= 0) {
            pthread_mutex_lock(&gHwLock);
            const int prevAc = gWantedCam.exchange(pickCid, std::memory_order_acq_rel);
            if (prevAc != pickCid) { if (gHwClient) houji_cam_abort_wait(gHwClient); wakeSyncWaiters(); }
            pthread_mutex_unlock(&gHwLock);
        }
        camLog("syncGroup SetProperty ActiveStreams=[%s] -> gWantedCam=%d",
               [ids componentsJoinedByString:@","].UTF8String, gWantedCam.load(std::memory_order_acquire));
    } else if (([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationPrimaryStream", @"SynchronizationPrimaryStream")] ||
                [k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationMaster", @"SynchronizationMaster")]) && value) {
        g->masterStream = const_cast<void *>(value);
        HoujiStreamStorage *ss = static_cast<HoujiStreamStorage *>(gCm.getStorage(value));
        if (ss && ss->camId < 4u) {
            if (ss->camId != 1u) gLastRearCam.store(static_cast<int>(ss->camId), std::memory_order_release);
            gWantedCam.store(static_cast<int>(ss->camId), std::memory_order_release);
            wakeSyncWaiters();
            camLog("syncGroup SetProperty Master/Primary -> cam=%u", ss->camId);
        }
    } else if (([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfiguration", @"PrimaryStreamConfiguration")] ||
                [k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfiguration", @"MasterConfiguration")]) && value) {
        NSDictionary *cfg = (__bridge NSDictionary *)value;
        if ([cfg isKindOfClass:[NSDictionary class]]) {
            ((__bridge NSMutableDictionary *)g->propsDict)[k] = cfg;
            id pStream = cfg[symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_PrimaryStream", @"PrimaryStream")]
                      ?: cfg[symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_Master", @"Master")];
            if (pStream) {
                g->masterStream = (__bridge void *)pStream;
                HoujiStreamStorage *ss = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)pStream));
                if (ss && ss->camId < 4u) {
                    pthread_mutex_lock(&ss->lock);
                    ss->slaveStreamingEnabled = true;
                    pthread_mutex_unlock(&ss->lock);
                    if (ss->camId != 1u) gLastRearCam.store(static_cast<int>(ss->camId), std::memory_order_release);
                    const int newCid = static_cast<int>(ss->camId);
                    const int prev = gWantedCam.exchange(newCid, std::memory_order_acq_rel);
                    if (prev != newCid) {
                        if (prev >= 0 && prev != 1 && newCid != 1 && gHwCaps.slotCount >= 4u) {
                            /* Keep outgoing rear lens warm-streaming on its IFE-Lite pipe for 2.5s for 0ms toggle back! */
                            gPrewarmExpireSec.store(CFAbsoluteTimeGetCurrent() + 2.5, std::memory_order_release);
                            gPrewarmCam.store(prev, std::memory_order_release);
                            /* Only abort any OTHER stale pipe if newCid isn't already live on a pipe */
                            pthread_mutex_lock(&gHwLock);
                            if (gCamPipe[newCid] < 0 && gHwClient) {
                                for (int p = 0; p < static_cast<int>(HOUJI_CAM_MAX_PIPES); ++p) {
                                    if (gPipeCam[p] >= 0 && gPipeCam[p] != prev && gPipeCam[p] != newCid) {
                                        houji_cam_abort_wait_pipe(gHwClient, static_cast<uint32_t>(p));
                                    }
                                }
                            }
                            pthread_mutex_unlock(&gHwLock);
                        } else {
                            gPrewarmCam.store(-1, std::memory_order_release);
                            if (gHwClient) houji_cam_abort_wait_pipe(gHwClient, 0xffu);
                        }
                        wakeSyncWaiters();
                    }
                    if (prev != static_cast<int>(ss->camId)) {
                        static uint32_t sSgLogs = 0u;
                        if (++sSgLogs <= 8u) camLog("syncGroup Primary/MasterConfig -> cam=%u (was %d)", ss->camId, prev);
                        else camDbg("syncGroup Primary/MasterConfig -> cam=%u (was %d)", ss->camId, prev);
                    }
                }
            }
            /* Apply SlaveConfigurationByPortType StreamingOutputsEnabled so non-selected back cameras pause standby output */
            id slaveMap = cfg[symStr("kFigCaptureSynchronizedStreamsGroupMasterConfigurationKey_SlaveConfigurationByPortType", @"SlaveConfigurationByPortType")]
                       ?: cfg[symStr("kFigCaptureSynchronizedStreamsGroupPrimaryStreamConfigurationKey_SecondaryStreamConfigurationByPortType", @"SecondaryStreamConfigurationByPortType")];
            if ([slaveMap isKindOfClass:[NSDictionary class]]) {
                NSString *kStrEn = symStr("kFigCaptureStreamSynchronizedStreamsSlaveConfigurationKey_StreamingOutputsEnabled", @"StreamingOutputsEnabled");
                NSArray *allS = (__bridge NSArray *)g->streamsArray;
                int enState[4] = { -1, -1, -1, -1 };
                bool anyChanged = false;
                for (id sObj in allS) {
                    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
                    if (!st || st->camId >= 4u) continue;
                    NSString *pt = symStr(kCamSpecs[st->camId].portTypeSym, @(kCamSpecs[st->camId].portTypeFallback));
                    NSDictionary *sc = ((NSDictionary *)slaveMap)[pt];
                    if ([sc isKindOfClass:[NSDictionary class]] && sc[kStrEn] != nil) {
                        const bool en = [sc[kStrEn] boolValue];
                        pthread_mutex_lock(&st->lock);
                        if (st->slaveStreamingEnabled != en) {
                            st->slaveStreamingEnabled = en;
                            anyChanged = true;
                        }
                        pthread_mutex_unlock(&st->lock);
                        enState[st->camId] = en ? 1 : 0;
                    }
                }
                if (anyChanged) {
                    camDbg("syncGroup SlaveConfig: master=%d slaveEn=(0:%d 2:%d 3:%d)",
                           gWantedCam.load(std::memory_order_acquire), enState[0], enState[2], enState[3]);
                }
            }
        }
    } else if ([k isEqualToString:symStr("kFigCaptureStreamProperty_StillImageCaptureNow", @"StillImageCaptureNow")]) {
        NSDictionary *optDict = (value && [(__bridge id)value isKindOfClass:[NSDictionary class]])
                                    ? (__bridge NSDictionary *)value : nil;
        NSString *topKeys = optDict ? [[optDict allKeys] componentsJoinedByString:@","] : @"nil";
        camLog("syncGroup SHUTTER keys=[%.130s]", topKeys.UTF8String);
        bool dispatchedPerPort = false;
        if (optDict) {
            NSArray *allS = (__bridge NSArray *)g->streamsArray;
            for (id sObj in allS) {
                HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
                if (!st || st->camId >= 4u) continue;
                NSString *pt = symStr(kCamSpecs[st->camId].portTypeSym, @(kCamSpecs[st->camId].portTypeFallback));
                id sub = optDict[pt];
                if ([sub isKindOfClass:[NSDictionary class]]) {
                    dispatchedPerPort = true;
                    NSString *subKeys = [[((NSDictionary *)sub) allKeys] componentsJoinedByString:@","];
                    camLog("syncGroup SHUTTER -> cam=%u sub=[%.120s]", st->camId, subKeys.UTF8String);
                    pthread_mutex_lock(&st->lock);
                    st->stillRequested = true;
                    if (st->stillReqDict) { CFRelease(st->stillReqDict); st->stillReqDict = nullptr; }
                    st->stillReqDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)[(NSDictionary *)sub copy]));
                    pthread_mutex_unlock(&st->lock);
                }
            }
        }
        if (!dispatchedPerPort) {
            HoujiStreamStorage *ms = g->masterStream
                                         ? static_cast<HoujiStreamStorage *>(gCm.getStorage(g->masterStream))
                                         : nullptr;
            if (ms) {
                pthread_mutex_lock(&ms->lock);
                ms->stillRequested = true;
                if (ms->stillReqDict) { CFRelease(ms->stillReqDict); ms->stillReqDict = nullptr; }
                if (optDict) ms->stillReqDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)[optDict copy]));
                pthread_mutex_unlock(&ms->lock);
                camLog("syncGroup SHUTTER -> master cam=%u (flat)", ms->camId);
            } else {
                camLog("syncGroup SHUTTER masterStream=nil!");
            }
        }
    } else if ([k isEqualToString:symStr("kFigCaptureSynchronizedStreamsGroupProperty_ZoomFactorByPortTypeAndOutput", @"ZoomFactorByPortTypeAndOutput")] && value) {
        if ([(__bridge id)value isKindOfClass:[NSDictionary class]]) {
            ((__bridge NSMutableDictionary *)g->propsDict)[k] = (__bridge id)value;
            NSDictionary *zMap = (__bridge NSDictionary *)value;
            NSArray *allS = (__bridge NSArray *)g->streamsArray;
            for (id sObj in allS) {
                HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
                if (!st || st->camId >= 4u) continue;
                NSString *pt = symStr(kCamSpecs[st->camId].portTypeSym, @(kCamSpecs[st->camId].portTypeFallback));
                id entry = zMap[pt];
                float zf = 0.0f;
                if ([entry isKindOfClass:[NSNumber class]]) {
                    zf = [entry floatValue];
                } else if ([entry isKindOfClass:[NSDictionary class]]) {
                    id pz = ((NSDictionary *)entry)[symStr("kFigCaptureStreamVideoOutputID_PrimaryScaler", @"PrimaryScaler")]
                         ?: [((NSDictionary *)entry) allValues].firstObject;
                    if ([pz isKindOfClass:[NSNumber class]]) zf = [pz floatValue];
                }
                if (zf >= 1.0f) {
                    pthread_mutex_lock(&st->lock);
                    st->zoomFactor = zf;
                    pthread_mutex_unlock(&st->lock);
                }
            }
        }
    } else if (value) {
        ((__bridge NSMutableDictionary *)g->propsDict)[k] = (__bridge id)value;
    }
    return 0;
}
static OSStatus syncGroupStop(FigCaptureSyncGroupRef) { return 0; }

static const HoujiCMBaseClass kHoujiSyncBaseClass = {
    1u, sizeof(HoujiSyncGroupStorage), nullptr,
    syncGroupInvalidate, syncGroupFinalize, syncGroupDebugDesc, syncGroupCopyProp, syncGroupSetProp, nullptr,
    { nullptr, nullptr, nullptr }
};
static const HoujiFigCaptureSyncGroupClass kHoujiSyncClass = { 1u, syncGroupStop, { nullptr, nullptr } };
static const HoujiFigCaptureSyncGroupVTable kHoujiSyncVTable = { 0u, &kHoujiSyncBaseClass, &kHoujiSyncClass };

/* ---- FigCaptureDevice callbacks ---- */
static OSStatus devInvalidate(CMBaseObjectRef obj)
{
    HoujiDeviceStorage *d = static_cast<HoujiDeviceStorage *>(gCm.getStorage(obj));
    if (!d) return 0;
    d->invalidated = true;
    for (int i = 0; i < 4; ++i) {
        if (d->streams[i]) streamStop(d->streams[i]);
    }
    return 0;
}
static void devFinalize(CMBaseObjectRef obj)
{
    HoujiDeviceStorage *d = static_cast<HoujiDeviceStorage *>(gCm.getStorage(obj));
    if (!d) return;
    devInvalidate(obj);
    for (int i = 0; i < 4; ++i) {
        if (d->streams[i]) CFRelease(d->streams[i]);
    }
    if (d->backSyncGroup)   CFRelease(d->backSyncGroup);
    if (d->streamsArray)    CFRelease(d->streamsArray);
    if (d->syncGroupsArray) CFRelease(d->syncGroupsArray);
    if (d->propsDict)       CFRelease(d->propsDict);
    if (d->supportedProps)  CFRelease(d->supportedProps);
    if (d->loggedUnknowns)  CFRelease(d->loggedUnknowns);
    pthread_mutex_destroy(&d->lock);
}
static CFStringRef devCopyDebugDesc(CMBaseObjectRef) { return CFSTR("HoujiFigCaptureDevice(SM8650-QuadCam)"); }

static OSStatus devCopyProperty(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef, void *valueOut)
{
    HoujiDeviceStorage *d = static_cast<HoujiDeviceStorage *>(gCm.getStorage(obj));
    if (!d || !key || !valueOut) return -12780;
    NSString *k = (__bridge NSString *)key;

    id val = nil;
    if ([k isEqualToString:symStr("kFigCaptureProperty_SupportedPropertiesDictionary", @"SupportedPropertiesDictionary")] ||
        [k isEqualToString:@"SupportedProperties"]) {
        val = (__bridge id)d->supportedProps;
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_StreamArray", @"StreamArray")]) {
        val = (__bridge id)d->streamsArray;
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_SupportedSynchronizedStreamsGroups", @"SupportedSynchronizedStreamsGroups")]) {
        val = (__bridge id)d->syncGroupsArray;
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_SynchronizedStreams", @"SynchronizedStreams")]) {
        val = @[ (__bridge id)d->streams[0], (__bridge id)d->streams[2], (__bridge id)d->streams[3] ];
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_SynchronizedStreamsMaster", @"SynchronizedStreamsMaster")]) {
        val = (__bridge id)d->streams[0];
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_UnitInfo", @"UnitInfo")]) {
        val = @{ @"Model": @"D73AP", @"Platform": @"SM8650" };
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_FirmwareVersion", @"FirmwareVersion")]) {
        val = @"HoujiCamera-1.0";
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_ClientIsActive", @"ClientIsActive")]) {
        val = @YES;
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_TimeOfFlightAssistedAutoFocusEnabled", @"TimeOfFlightAssistedAutoFocusEnabled")]) {
        val = @NO;
    } else if ([k isEqualToString:symStr("kFigCaptureDeviceProperty_Clock", @"Clock")]) {
        CMClockRef clk = CMClockGetHostTimeClock();
        if (clk) CFRetain(clk);
        *reinterpret_cast<CFTypeRef *>(valueOut) = clk;
        return 0;
    } else {
        pthread_mutex_lock(&d->lock);
        val = ((__bridge NSMutableDictionary *)d->propsDict)[k];
        pthread_mutex_unlock(&d->lock);
    }

    if (val) {
        *reinterpret_cast<CFTypeRef *>(valueOut) = CFRetain((__bridge CFTypeRef)val);
        return 0;
    }
    pthread_mutex_lock(&d->lock);
    NSMutableSet *seen = (__bridge NSMutableSet *)d->loggedUnknowns;
    const bool firstLog = (seen && ![seen containsObject:k] && d->unknownPropLogs < 120u);
    if (firstLog) {
        [seen addObject:k];
        d->unknownPropLogs++;
    }
    pthread_mutex_unlock(&d->lock);
    if (firstLog) {
        camLog("device CopyProperty UNHANDLED: %s", k.UTF8String);
    }
    return -12787;
}

static OSStatus devSetProperty(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value)
{
    HoujiDeviceStorage *d = static_cast<HoujiDeviceStorage *>(gCm.getStorage(obj));
    if (!d || !key) return -12780;
    NSString *k = (__bridge NSString *)key;
    pthread_mutex_lock(&d->lock);
    if (value) ((__bridge NSMutableDictionary *)d->propsDict)[k] = (__bridge id)value;
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static OSStatus devCopyIspSession(FigCaptureDeviceRef, int type, CFDictionaryRef, void **outSession)
{
    camLog("device copyIspProcessingSession(type=%d) -> -12782", type);
    if (outSession) *outSession = nullptr;
    return -12782; /* unsupported; let CMCapture use standard pipeline */
}
static OSStatus devRequestControl(FigCaptureDeviceRef, CFArrayRef streams, CFDictionaryRef)
{
    NSArray *arr = (__bridge NSArray *)streams;
    NSMutableArray *ids = [NSMutableArray array];
    for (id sObj in arr) {
        HoujiStreamStorage *ss = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
        if (ss && ss->camId < 4u) [ids addObject:@(ss->camId)];
    }
    camLog("device requestControlOfStreams=[%s]", [ids componentsJoinedByString:@","].UTF8String);
    return 0;
}
static OSStatus devRelinquishControl(FigCaptureDeviceRef, CFArrayRef streams, CFDictionaryRef)
{
    NSArray *arr = (__bridge NSArray *)streams;
    NSMutableArray *ids = [NSMutableArray array];
    for (id sObj in arr) {
        HoujiStreamStorage *ss = static_cast<HoujiStreamStorage *>(gCm.getStorage((__bridge CMBaseObjectRef)sObj));
        if (ss && ss->camId < 4u) [ids addObject:@(ss->camId)];
    }
    camLog("device relinquishControlOfStreams=[%s]", [ids componentsJoinedByString:@","].UTF8String);
    return 0;
}

static const HoujiCMBaseClass kHoujiDevBaseClass = {
    1u, sizeof(HoujiDeviceStorage), nullptr,
    devInvalidate, devFinalize, devCopyDebugDesc, devCopyProperty, devSetProperty, nullptr,
    { nullptr, nullptr, nullptr }
};
static const HoujiFigCaptureDeviceClass kHoujiDevClass = {
    1u, devCopyIspSession, devRequestControl, devRelinquishControl, { nullptr, nullptr }
};
static const HoujiFigCaptureDeviceVTable kHoujiDevVTable = {
    0u, &kHoujiDevBaseClass, &kHoujiDevClass
};

static FigCaptureStreamRef createHoujiStream(CFAllocatorRef alloc, uint32_t camId)
{
    CMBaseObjectRef obj = nullptr;
    const OSStatus err = gCm.derivedCreate(alloc ? alloc : kCFAllocatorDefault,
                                           &kHoujiStreamVTable, gCm.streamClassId(), &obj);
    if (err != 0 || !obj) {
        camLog("createHoujiStream(%u) CMDerivedObjectCreate failed err=%d", camId, (int)err);
        return nullptr;
    }
    HoujiStreamStorage *st = static_cast<HoujiStreamStorage *>(gCm.getStorage(obj));
    memset(st, 0, sizeof(*st));
    st->camId = camId;
    st->selfRef = obj;
    pthread_mutex_init(&st->lock, nullptr);
    st->minFps = 15.0f;
    st->maxFps = 30.0f;
    st->zoomFactor = 1.0f;
    st->lensPosition = 0.5f;
    st->slaveStreamingEnabled = true;
    st->propsDict      = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
    st->outputConfigs  = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
    st->outputHandlers = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
    st->outputsEnabled = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
    st->loggedUnknowns = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableSet set]));
    st->formatsArray   = const_cast<void *>(CFRetain((__bridge CFTypeRef)buildSupportedFormatsForCam(camId)));
    /* CoreMedia SupportedPropertiesDictionary maps each property key -> CFDictionaryRef descriptor (NEVER CFBoolean!). */
    NSDictionary *propDesc = @{};
    st->supportedProps = const_cast<void *>(CFRetain((__bridge CFTypeRef)@{
        symStr("kFigCaptureStreamProperty_PortType", @"PortType"): propDesc,
        symStr("kFigCaptureStreamProperty_UniqueID", @"UniqueID"): propDesc,
        symStr("kFigCaptureStreamProperty_SupportedFormatsArray", @"SupportedFormatsArray"): propDesc,
        symStr("kFigCaptureStreamProperty_FormatIndex", @"FormatIndex"): propDesc,
        symStr("kFigCaptureStreamProperty_MinimumFrameRate", @"MinimumFrameRate"): propDesc,
        symStr("kFigCaptureStreamProperty_MaximumFrameRate", @"MaximumFrameRate"): propDesc,
        symStr("kFigCaptureStreamProperty_ModuleInfo", @"ModuleInfo"): propDesc,
        symStr("kFigCaptureStreamProperty_FocalLength", @"FocalLength"): propDesc,
        symStr("kFigCaptureStreamProperty_LensFNumber", @"LensFNumber"): propDesc,
        symStr("kFigCaptureStreamProperty_PixelSize", @"PixelSize"): propDesc,
        symStr("kFigCaptureStreamProperty_SensorDimensions", @"SensorDimensions"): propDesc,
        symStr("kFigCaptureStreamProperty_OpticalCenter", @"OpticalCenter"): propDesc,
        symStr("kFigCaptureStreamProperty_OpticalCenterCalibratedForBackWideFieldOfView", @"OpticalCenterCalibratedForBackWideFieldOfView"): propDesc,
        symStr("kFigCaptureStreamProperty_OpticalCenterCalibratedForNarrowerFieldOfView", @"OpticalCenterCalibratedForNarrowerFieldOfView"): propDesc,
        symStr("kFigCaptureStreamProperty_CameraViewMatrix", @"CameraViewMatrix"): propDesc,
        symStr("kFigCaptureStreamProperty_CalibratedRotationAngle", @"CalibratedRotationAngle"): propDesc,
        symStr("kFigCaptureStreamProperty_CalibrationValidRadiusForFullFieldOfView", @"CalibrationValidRadiusForFullFieldOfView"): propDesc,
        symStr("kFigCaptureStreamProperty_CalibrationValidRadiusForNarrowerFieldOfView", @"CalibrationValidRadiusForNarrowerFieldOfView"): propDesc,
        symStr("kFigCaptureStreamProperty_SynchronizedStreamsSlaveConfiguration", @"SynchronizedStreamsSecondaryStreamConfiguration"): propDesc,
        symStr("kFigCaptureStreamProperty_SupportedSphereModes", @"SupportedSphereModes"): propDesc,
        symStr("kFigCaptureStreamProperty_MultipleOutputSupportEnabled", @"MultipleOutputSupportEnabled"): propDesc,
        symStr("kFigCaptureStreamProperty_VideoOutputConfigurations", @"VideoOutputConfigurations"): propDesc,
        symStr("kFigCaptureStreamProperty_VideoOutputHandlers", @"VideoOutputHandlers"): propDesc,
        symStr("kFigCaptureStreamProperty_VideoOutputsEnabled", @"VideoOutputsEnabled"): propDesc,
        symStr("kFigCaptureStreamProperty_StillImageCaptureNow", @"StillImageCaptureNow"): propDesc,
        symStr("kFigCaptureStreamProperty_Clock", @"Clock"): propDesc,
        symStr("kFigCaptureStreamProperty_HasAutoFocusPositionSensor", @"HasAutoFocusPositionSensor"): propDesc,
        symStr("kFigCaptureStreamProperty_TorchLevel", @"TorchLevel"): propDesc,
        symStr("kFigCaptureStreamProperty_FlashMode", @"FlashMode"): propDesc,
        symStr("kFigCaptureStreamProperty_HighCurrentTorchEnabled", @"HighCurrentTorchEnabled"): propDesc,
        symStr("kFigCaptureStreamProperty_ZoomFactor", @"ZoomFactor"): propDesc,
        symStr("kFigCaptureStreamProperty_ManualFocusNow", @"ManualFocusNow"): propDesc,
        symStr("kFigCaptureStreamProperty_AutoFocusNow", @"AutoFocusNow"): propDesc,
        symStr("kFigCaptureStreamProperty_AutoAENow", @"AutoAENow"): propDesc,
        symStr("kFigCaptureStreamProperty_VibeMitigationEnabled", @"VibeMitigationEnabled"): propDesc,
        symStr("kFigCaptureStreamProperty_RawBufferCompandingEnabled", @"RawBufferCompandingEnabled"): propDesc,
        symStr("kFigCaptureStreamProperty_NoiseReductionAndSharpeningConfiguration", @"NoiseReductionAndSharpeningConfiguration"): propDesc,
        symStr("kFigCaptureStreamProperty_DecouplePrimaryScalerFromStreaming", @"DecouplePrimaryScalerFromStreaming"): propDesc,
        symStr("kFigCaptureStreamProperty_DecoupleBackEndFromStreaming", @"DecoupleBackEndFromStreaming"): propDesc,
        symStr("kFigCaptureStreamProperty_ExclusivelyForSecureProcessing", @"ExclusivelyForSecureProcessing"): propDesc,
        symStr("kFigCaptureStreamProperty_SensorRawOutputBufferPoolRequirements", @"SensorRawOutputBufferPoolRequirements"): propDesc,
        symStr("kFigCaptureStreamProperty_SensorRawOutputBufferPool", @"SensorRawOutputBufferPool"): propDesc,
        symStr("kFigCaptureStreamProperty_SensorRawOutputRetainedBufferCount", @"SensorRawOutputRetainedBufferCount"): propDesc,
        symStr("kFigCaptureStreamProperty_VideoOutputGeometricDistortionCorrectedRects", @"VideoOutputGeometricDistortionCorrectedRects"): propDesc,
        symStr("kFigCaptureStreamProperty_SupportedColorSpaces", @"SupportedColorSpaces"): propDesc,
        symStr("kFigCaptureStreamProperty_ColorSpace", @"ColorSpace"): propDesc,
        symStr("kFigCaptureStreamProperty_YCbCrMatrix", @"YCbCrMatrix"): propDesc,
        symStr("kFigCaptureStreamProperty_VideoOutputsColorInfo", @"VideoOutputsColorInfo"): propDesc,
        symStr("kFigCaptureStreamProperty_LockAENow", @"LockAENow"): propDesc,
        symStr("kFigCaptureStreamProperty_UnlockAENow", @"UnlockAENow"): propDesc,
        symStr("kFigCaptureStreamProperty_LockAFNow", @"LockAFNow"): propDesc,
        symStr("kFigCaptureStreamProperty_LockAWBNow", @"LockAWBNow"): propDesc,
        symStr("kFigCaptureStreamProperty_UnlockAWBNow", @"UnlockAWBNow"): propDesc,
        symStr("kFigCaptureStreamProperty_ExposureBias", @"ExposureBias"): propDesc,
        symStr("kFigCaptureStreamProperty_ContinuousAutoFocusNow", @"ContinuousAutoFocusNow"): propDesc,
        symStr("kFigCaptureStreamProperty_FocusNow", @"FocusNow"): propDesc,
        symStr("kFigCaptureStreamProperty_MinimumFocusDistanceFacingUp", @"MinimumFocusDistanceFacingUp"): propDesc,
        symStr("kFigCaptureStreamProperty_MinimumFocusDistanceFacingDown", @"MinimumFocusDistanceFacingDown"): propDesc,
    }));
    return obj;
}

/* ---- Default FigCaptureDevice creator passed to BWFigCaptureDeviceVendor ---- */
static OSStatus houjiFigCaptureDeviceCreate(CFAllocatorRef alloc, CFTypeRef opts, FigCaptureDeviceRef *outDevice)
{
    (void)opts;
    camLog("houjiFigCaptureDeviceCreate() invoked!");
    if (!outDevice || !initCmApi()) return -12780;

    /* Lazily verify IOService connection (stays 0mW idle until streamStart!) */
    pthread_mutex_lock(&gHwLock);
    ensureHwClientLocked();
    pthread_mutex_unlock(&gHwLock);

    CMBaseObjectRef dev = nullptr;
    const OSStatus err = gCm.derivedCreate(alloc ? alloc : kCFAllocatorDefault,
                                           &kHoujiDevVTable, gCm.devClassId(), &dev);
    if (err != 0 || !dev) {
        camLog("houjiFigCaptureDeviceCreate CMDerivedObjectCreate failed err=%d", (int)err);
        return err ? err : -12780;
    }

    HoujiDeviceStorage *d = static_cast<HoujiDeviceStorage *>(gCm.getStorage(dev));
    memset(d, 0, sizeof(*d));
    pthread_mutex_init(&d->lock, nullptr);
    d->propsDict = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
    d->loggedUnknowns = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableSet set]));

    NSMutableArray *streamArr = [NSMutableArray array];
    for (uint32_t i = 0; i < 4u; ++i) {
        d->streams[i] = createHoujiStream(alloc, i);
        if (d->streams[i]) [streamArr addObject:(__bridge id)d->streams[i]];
    }
    d->streamsArray = const_cast<void *>(CFRetain((__bridge CFTypeRef)streamArr));

    NSMutableArray *syncArr = [NSMutableArray array];
    if (gCm.syncClassId && d->streams[0] && d->streams[2] && d->streams[3]) {
        CMBaseObjectRef grp = nullptr;
        if (gCm.derivedCreate(alloc ? alloc : kCFAllocatorDefault,
                              &kHoujiSyncVTable, gCm.syncClassId(), &grp) == 0 && grp) {
            HoujiSyncGroupStorage *gs = static_cast<HoujiSyncGroupStorage *>(gCm.getStorage(grp));
            memset(gs, 0, sizeof(*gs));
            NSArray *back3 = @[ (__bridge id)d->streams[0], (__bridge id)d->streams[2], (__bridge id)d->streams[3] ];
            gs->streamsArray   = const_cast<void *>(CFRetain((__bridge CFTypeRef)back3));
            gs->activeStreams  = const_cast<void *>(CFRetain((__bridge CFTypeRef)@[ (__bridge id)d->streams[0] ]));
            gs->masterStream   = const_cast<void *>(d->streams[0]);
            gs->propsDict      = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableDictionary dictionary]));
            gs->loggedUnknowns = const_cast<void *>(CFRetain((__bridge CFTypeRef)[NSMutableSet set]));
            NSDictionary *propDesc = @{};
            gs->supportedProps = const_cast<void *>(CFRetain((__bridge CFTypeRef)@{
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SupportedStreams", @"SupportedStreams"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_ActiveStreams", @"ActiveStreams"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationPrimaryStream", @"SynchronizationPrimaryStream"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SynchronizationMaster", @"SynchronizationMaster"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_BaseZoomFactorsByPortType", @"BaseZoomFactorsByPortType"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SensorRawOutputBufferPoolRequirements", @"SensorRawOutputBufferPoolRequirements"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SensorRawOutputBufferPool", @"SensorRawOutputBufferPool"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_SensorRawOutputRetainedBufferCount", @"SensorRawOutputRetainedBufferCount"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfiguration", @"PrimaryStreamConfiguration"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfiguration", @"MasterConfiguration"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_PrimaryStreamConfigurationSupportedKeys", @"PrimaryStreamConfigurationSupportedKeys"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_MasterConfigurationSupportedKeys", @"MasterConfigurationSupportedKeys"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_MinimumMasterToSlaveFrameRateRatio", @"MinimumMasterToSlaveFrameRateRatio"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_MinimumPrimaryToSecondaryFrameRateRatio", @"MinimumPrimaryToSecondaryFrameRateRatio"): propDesc,
                symStr("kFigCaptureSynchronizedStreamsGroupProperty_ZoomFactorByPortTypeAndOutput", @"ZoomFactorByPortTypeAndOutput"): propDesc,
                symStr("kFigCaptureStreamProperty_StillImageCaptureNow", @"StillImageCaptureNow"): propDesc,
            }));
            d->backSyncGroup = grp;
            [syncArr addObject:(__bridge id)grp];
        }
    }
    d->syncGroupsArray = const_cast<void *>(CFRetain((__bridge CFTypeRef)syncArr));
    NSDictionary *devPropDesc = @{};
    d->supportedProps = const_cast<void *>(CFRetain((__bridge CFTypeRef)@{
        symStr("kFigCaptureDeviceProperty_StreamArray", @"StreamArray"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_SupportedSynchronizedStreamsGroups", @"SupportedSynchronizedStreamsGroups"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_SynchronizedStreams", @"SynchronizedStreams"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_SynchronizedStreamsMaster", @"SynchronizedStreamsMaster"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_Clock", @"Clock"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_UnitInfo", @"UnitInfo"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_FirmwareVersion", @"FirmwareVersion"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_ClientIsActive", @"ClientIsActive"): devPropDesc,
        symStr("kFigCaptureDeviceProperty_TimeOfFlightAssistedAutoFocusEnabled", @"TimeOfFlightAssistedAutoFocusEnabled"): devPropDesc,
    }));

    *outDevice = dev;
    camLog("houjiFigCaptureDeviceCreate() SUCCESS: dev=%p streams=%lu syncGroups=%lu",
           dev, (unsigned long)streamArr.count, (unsigned long)syncArr.count);
    return 0;
}

/* ---- Diagnostic 4-camera Adreno 750 Metal Compute ISP JPEG snapshot verifier (houji-cam=6) ---- */
static bool saveNv12AsJpeg(const char *path, uint32_t w, uint32_t h,
                           const uint8_t *yPlane, size_t yStride,
                           const uint8_t *uvPlane, size_t uvStride)
{
    uint8_t *rgba = static_cast<uint8_t *>(malloc(static_cast<size_t>(w) * h * 4u));
    if (!rgba) return false;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *yr = yPlane + y * yStride;
        const uint8_t *ur = uvPlane + (y >> 1) * uvStride;
        uint8_t *dst = rgba + static_cast<size_t>(y) * w * 4u;
        for (uint32_t x = 0; x < w; ++x) {
            const float Y  = static_cast<float>(yr[x]);
            const float Cb = static_cast<float>(ur[(x & ~1u) + 0u]) - 128.0f;
            const float Cr = static_cast<float>(ur[(x & ~1u) + 1u]) - 128.0f;
            const float r = Y + 1.5748f * Cr;
            const float g = Y - 0.1873f * Cb - 0.4681f * Cr;
            const float b = Y + 1.8556f * Cb;
            dst[x * 4u + 0u] = static_cast<uint8_t>(fminf(fmaxf(r, 0.0f), 255.0f));
            dst[x * 4u + 1u] = static_cast<uint8_t>(fminf(fmaxf(g, 0.0f), 255.0f));
            dst[x * 4u + 2u] = static_cast<uint8_t>(fminf(fmaxf(b, 0.0f), 255.0f));
            dst[x * 4u + 3u] = 255u;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba, w, h, 8, w * 4u, cs,
                                             kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big);
    CGImageRef img = ctx ? CGBitmapContextCreateImage(ctx) : nullptr;
    bool ok = false;
    if (img) {
        NSURL *url = [NSURL fileURLWithPath:@(path)];
        CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.jpeg"), 1, nullptr);
        if (dest) {
            NSDictionary *opts = @{ (id)kCGImageDestinationLossyCompressionQuality: @0.92f };
            CGImageDestinationAddImage(dest, img, (__bridge CFDictionaryRef)opts);
            ok = CGImageDestinationFinalize(dest);
            CFRelease(dest);
        }
        CGImageRelease(img);
    }
    if (ctx) CGContextRelease(ctx);
    if (cs) CGColorSpaceRelease(cs);
    free(rgba);
    return ok;
}

static void *snapAllFourThread(void *)
{
    sleep(6); /* Let cameracaptured finish Mach service registration first */
    camLog("SNAP-4CAM: starting Adreno 750 Metal Compute ISP 4-camera live snapshot verification...");

    static const char *kNames[4] = { "wide", "front", "ultra", "tele" };
    static const uint32_t kOrder[4] = { 0u, 2u, 3u, 1u };

    pthread_mutex_lock(&gHwLock);
    HoujiCamClient *cli = ensureHwClientLocked();
    if (!cli) {
        pthread_mutex_unlock(&gHwLock);
        return nullptr;
    }

    mach_timebase_info_data_t tb = {};
    mach_timebase_info(&tb);

    unsigned saved = 0u;
    for (uint32_t cid : kOrder) {
        if (gPipeCam[0] >= 0 || gPipeCam[1] >= 0) break; /* Don't interrupt an active user Camera.app stream */
        HoujiCamCalib calib = {};
        const bool calOk = houji_cam_read_calib(cli, cid, &calib);

        uint32_t w = 0, h = 0, lb = 0, fb = 0;
        if (!houji_cam_start(cli, cid, 0u, &w, &h, &lb, &fb)) {
            camLog("SNAP-4CAM [%s]: start FAILED", kNames[cid]);
            continue;
        }
        const uint32_t fll = (cid < gHwCaps.camCount && gHwCaps.cams[cid].modeCount > 0u)
                                 ? gHwCaps.cams[cid].modes[0].frameLenLines : 2776u;
        gIsp[0].configure(cid, fll, &calib);

        /* Focus Wide & Tele to hyperfocal/mid distance from unit EEPROM */
        if (cid == 0u && calib.afMid) houji_cam_set_focus(cli, calib.afMid);
        if (cid == 3u && calib.afInf) houji_cam_set_focus(cli, calib.afInf);

        /* Converge AE + Planckian AWB over 18 frames */
        HoujiCamFrameMeta fm = {};
        const uint8_t *rawPtr = nullptr;
        HoujiIsp::MeterStats lastMs = {};
        double meterMs = 0.0;
        for (int f = 0; f < 18; ++f) {
            if (!houji_cam_acquire(cli, 1000u, &fm)) break;
            rawPtr = houji_cam_slot_ptr(cli, fm.slotIdx, nullptr);
            if (!rawPtr) break;
            const uint64_t t0 = mach_absolute_time();
            if (gIsp[0].meter(fm, rawPtr, lastMs)) {
                const uint64_t t1 = mach_absolute_time();
                meterMs = static_cast<double>(t1 - t0) * tb.numer / tb.denom / 1e6;
                uint32_t ne = 0, na = 0, nd = 0, nf = 0;
                if (gIsp[0].step3A(lastMs, ne, na, nd, nf)) {
                    houji_cam_set_exposure(cli, ne, na, nd, nf);
                }
            }
        }

        if (rawPtr) {
            /* Sample center-row RAW10 min/mean/max for sensor health verification (stay inside active raw bytes) */
            const uint32_t rawLineB = (w * 10u) / 8u;
            uint32_t rMin = 1023u, rMax = 0u, rSum = 0u, rCnt = 0u;
            const uint8_t *midRow = rawPtr + static_cast<size_t>(h / 2u) * lb;
            for (uint32_t g = 0; g + 5u <= rawLineB && rCnt < 256u; g += 20u) {
                const uint32_t p0 = (static_cast<uint32_t>(midRow[g]) << 2) | (midRow[g + 4u] & 3u);
                if (p0 < rMin) rMin = p0;
                if (p0 > rMax) rMax = p0;
                rSum += p0;
                rCnt++;
            }
            const uint32_t rMean = rCnt ? (rSum / rCnt) : 0u;

            const uint32_t outW = 1440u, outH = 1920u; /* Portrait 3:4 full-quality Malvar-He-Cutler */
            CVPixelBufferRef pb = createNv12PixelBuffer(outW, outH, false);
            if (pb) {
                CVPixelBufferLockBaseAddress(pb, 0);
                uint8_t *yPtr  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                uint8_t *uvPtr = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

                HoujiIsp::RenderOpts ro = {};
                ro.dstW = outW; ro.dstH = outH; ro.highQuality = true;
                const uint64_t t0 = mach_absolute_time();
                const bool rOk = gIsp[0].renderNv12(fm, rawPtr, ro, yPtr, ySt, uvPtr, uvSt);
                const uint64_t t1 = mach_absolute_time();
                const double renderMs = static_cast<double>(t1 - t0) * tb.numer / tb.denom / 1e6;

                char outPath[192];
                snprintf(outPath, sizeof(outPath), "/private/var/mobile/Media/DCIM/100APPLE/HOUJI_CAM_%s.jpg", kNames[cid]);
                [[NSFileManager defaultManager] createDirectoryAtPath:@"/private/var/mobile/Media/DCIM/100APPLE"
                                          withIntermediateDirectories:YES attributes:nil error:nil];
                bool jOk = rOk && saveNv12AsJpeg(outPath, outW, outH, yPtr, ySt, uvPtr, uvSt);
                if (!jOk) {
                    snprintf(outPath, sizeof(outPath), "%s/houji_cam_%s.jpg", NSTemporaryDirectory().UTF8String, kNames[cid]);
                    jOk = rOk && saveNv12AsJpeg(outPath, outW, outH, yPtr, ySt, uvPtr, uvSt);
                }
                unsigned long long jBytes = 0;
                if (jOk) {
                    NSDictionary *attr = [[NSFileManager defaultManager] attributesOfItemAtPath:@(outPath) error:nil];
                    jBytes = [attr[NSFileSize] unsignedLongLongValue];
                }
                /* Sample rendered center Y/Cb/Cr to confirm vivid, non-clipped output */
                const uint32_t cy = outH / 2u, cx = outW / 2u;
                const uint32_t cY  = yPtr[cy * ySt + cx];
                const uint32_t cCb = uvPtr[(cy >> 1) * uvSt + (cx & ~1u) + 0u];
                const uint32_t cCr = uvPtr[(cy >> 1) * uvSt + (cx & ~1u) + 1u];
                CVPixelBufferUnlockBaseAddress(pb, 0);
                CFRelease(pb);
                if (jOk) saved++;
                camLog("SNAP-4CAM [%s] (%ux%u->%ux%u) mtl=%d cal=%d raw=[%u,%u,%u] exp=%u ag=%u key=%.3f wb=(%.2f,%.2f) cct=%.0f yuv=(%u,%u,%u) m=%.1fms isp=%.1fms jpg=%d(%lluB)",
                       kNames[cid], w, h, outW, outH, gIsp[0].isMetalActive() ? 1 : 0, calOk ? 1 : 0,
                       rMin, rMean, rMax, fm.expLines, fm.againReg, lastMs.lumaKey,
                       gIsp[0].state3A().wbR, gIsp[0].state3A().wbB, gIsp[0].state3A().cct,
                       cY, cCb, cCr, meterMs, renderMs, jOk ? 1 : 0, jBytes);
            }
        }
        houji_cam_stop(cli);
    }

    pthread_mutex_unlock(&gHwLock);
    camLog("SNAP-4CAM SUMMARY: saved=%u/4 metal=%d", saved, gIsp[0].isMetalActive() ? 1 : 0);
    return nullptr;
}

/* ---- Swizzle BWFigCaptureDeviceVendor to inject houjiFigCaptureDeviceCreate ---- */
using VendorCreateImp = id (*)(id, SEL, void *);
static VendorCreateImp gOrigSharedVendor = nullptr;

static id swizzledSharedVendor(id self, SEL _cmd, void *createFn)
{
    static uint32_t sVendorCalls = 0u;
    if (++sVendorCalls <= 2u) {
        camLog("BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:%p -> injecting houjiFigCaptureDeviceCreate! (hit #%u)", createFn, sVendorCalls);
    }
    if (!createFn) {
        createFn = reinterpret_cast<void *>(&houjiFigCaptureDeviceCreate);
    }
    return gOrigSharedVendor(self, _cmd, createFn);
}

static void installVendorHook()
{
    dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY | RTLD_GLOBAL);
    Class cls = objc_getClass("BWFigCaptureDeviceVendor");
    if (!cls) {
        camLog("WARNING: BWFigCaptureDeviceVendor class not found");
        return;
    }
    SEL sel = sel_registerName("sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:");
    Method m = class_getClassMethod(cls, sel);
    if (!m) {
        camLog("WARNING: sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction: method not found");
        return;
    }
    gOrigSharedVendor = reinterpret_cast<VendorCreateImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSharedVendor)));
    camLog("Hooked +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] (orig=%p)", (void *)gOrigSharedVendor);
}

/* ---- cameracaptured-only Metal render PSO fallback for Apple private YCbCr formats (500..580, e.g. mtlFmt=543 in VideoStabilizationV2) ---- */
using NewRenderPsoImp = NS_RETURNS_RETAINED id (*)(id, SEL, MTLRenderPipelineDescriptor *, NSError **);
using NewRenderPsoOptImp = NS_RETURNS_RETAINED id (*)(id, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption, id *, NSError **);
static NewRenderPsoImp    gOrigNewRenderPso = nullptr;
static NewRenderPsoOptImp gOrigNewRenderPsoOpt = nullptr;

static MTLRenderPipelineDescriptor *cloneRemapPrivateYcbcrDesc(MTLRenderPipelineDescriptor *desc)
{
    if (!desc) return nil;
    bool needRemap = false;
    for (NSUInteger i = 0; i < 8u; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (!ca) continue;
        const NSUInteger pf = static_cast<NSUInteger>(ca.pixelFormat);
        if (pf >= 500u && pf <= 580u) { needRemap = true; break; }
    }
    if (!needRemap) return nil;
    MTLRenderPipelineDescriptor *copyDesc = [desc copy];
    for (NSUInteger i = 0; i < 8u; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = copyDesc.colorAttachments[i];
        if (!ca) continue;
        const NSUInteger pf = static_cast<NSUInteger>(ca.pixelFormat);
        if (pf >= 500u && pf <= 580u) {
            ca.pixelFormat = (pf == 550u || pf == 551u) ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatRGBA16Float;
        }
    }
    return copyDesc;
}

static NS_RETURNS_RETAINED id swizzledNewRenderPso(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, NSError **error)
{
    id res = gOrigNewRenderPso ? gOrigNewRenderPso(self, _cmd, desc, error) : nil;
    if (res) return res;
    MTLRenderPipelineDescriptor *remapped = cloneRemapPrivateYcbcrDesc(desc);
    if (!remapped) return nil;
    if (error) *error = nil;
    res = gOrigNewRenderPso(self, _cmd, remapped, error);
    static uint32_t sRemapLogs = 0u;
    if (++sRemapLogs <= 4u) {
        camDbg("Metal render PSO YCbCr remap -> %s", res ? "OK" : "FAIL");
    }
    return res;
}

static NS_RETURNS_RETAINED id swizzledNewRenderPsoOpt(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc,
                                                      MTLPipelineOption opts, id *refl, NSError **error)
{
    id res = gOrigNewRenderPsoOpt ? gOrigNewRenderPsoOpt(self, _cmd, desc, opts, refl, error) : nil;
    if (res) return res;
    MTLRenderPipelineDescriptor *remapped = cloneRemapPrivateYcbcrDesc(desc);
    if (!remapped) return nil;
    if (error) *error = nil;
    return gOrigNewRenderPsoOpt(self, _cmd, remapped, opts, refl, error);
}

static void installCameracapturedMetalVisHook()
{
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return;
    Class cls = object_getClass(dev);
    Method m1 = class_getInstanceMethod(cls, @selector(newRenderPipelineStateWithDescriptor:error:));
    if (m1 && !gOrigNewRenderPso) {
        gOrigNewRenderPso = reinterpret_cast<NewRenderPsoImp>(method_setImplementation(m1, reinterpret_cast<IMP>(swizzledNewRenderPso)));
    }
    Method m2 = class_getInstanceMethod(cls, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:));
    if (m2 && !gOrigNewRenderPsoOpt) {
        gOrigNewRenderPsoOpt = reinterpret_cast<NewRenderPsoOptImp>(method_setImplementation(m2, reinterpret_cast<IMP>(swizzledNewRenderPsoOpt)));
    }
    camLog("Hooked [%s newRenderPipelineStateWithDescriptor:] for VIS YCbCr formats", class_getName(cls));
}

/* ---- Clean-room FigM2MController NEON/vImage SIMD scaler hook for CMImaging / VideoStabilizationV2 ---- */
static uint32_t gM2mCalls = 0, gM2mFastCopy = 0, gM2mVimg = 0, gM2mSw = 0;

static void scalePlaneFast(const uint8_t *src, size_t srcStride, uint32_t srcW, uint32_t srcH,
                           double sx0, double sy0, double sw, double sh,
                           uint8_t *dst, size_t dstStride, uint32_t dstW, uint32_t dstH,
                           double dx0, double dy0, double dw, double dh, uint32_t bppBytes)
{
    if (!src || !dst || !srcW || !srcH || !dstW || !dstH || dw <= 0.0 || dh <= 0.0 || sw <= 0.0 || sh <= 0.0) return;
    int isx = static_cast<int>(sx0 + 0.5); if (isx < 0) isx = 0;
    int isy = static_cast<int>(sy0 + 0.5); if (isy < 0) isy = 0;
    int isw = static_cast<int>(sw + 0.5);  if (isx + isw > static_cast<int>(srcW)) isw = static_cast<int>(srcW) - isx;
    int ish = static_cast<int>(sh + 0.5);  if (isy + ish > static_cast<int>(srcH)) ish = static_cast<int>(srcH) - isy;
    int idx = static_cast<int>(dx0 + 0.5); if (idx < 0) idx = 0;
    int idy = static_cast<int>(dy0 + 0.5); if (idy < 0) idy = 0;
    int idw = static_cast<int>(dw + 0.5);  if (idx + idw > static_cast<int>(dstW)) idw = static_cast<int>(dstW) - idx;
    int idh = static_cast<int>(dh + 0.5);  if (idy + idh > static_cast<int>(dstH)) idh = static_cast<int>(dstH) - idy;
    if (isw <= 0 || ish <= 0 || idw <= 0 || idh <= 0) return;

    const uint8_t *sBase = src + static_cast<size_t>(isy) * srcStride + static_cast<size_t>(isx) * bppBytes;
    uint8_t *dBase       = dst + static_cast<size_t>(idy) * dstStride + static_cast<size_t>(idx) * bppBytes;

    /* Fast path 1: 1:1 copy */
    if (isw == idw && ish == idh) {
        const size_t rowBytes = static_cast<size_t>(idw) * bppBytes;
        for (int r = 0; r < idh; ++r) {
            memcpy(dBase + static_cast<size_t>(r) * dstStride,
                   sBase + static_cast<size_t>(r) * srcStride, rowBytes);
        }
        gM2mFastCopy++;
        return;
    }

    /* Fast path 2: Apple Accelerate vImage arm64 NEON SIMD scaler */
    vImage_Buffer vbSrc = { const_cast<uint8_t *>(sBase), static_cast<vImagePixelCount>(ish),
                            static_cast<vImagePixelCount>(isw), srcStride };
    vImage_Buffer vbDst = { dBase, static_cast<vImagePixelCount>(idh),
                            static_cast<vImagePixelCount>(idw), dstStride };
    vImage_Error ve = kvImageNoError;
    if (bppBytes == 1u) {
        ve = vImageScale_Planar8(&vbSrc, &vbDst, nullptr, kvImageNoFlags);
    } else if (bppBytes == 2u) {
        ve = vImageScale_CbCr8(&vbSrc, &vbDst, nullptr, kvImageNoFlags);
    } else if (bppBytes == 4u) {
        ve = vImageScale_ARGB8888(&vbSrc, &vbDst, nullptr, kvImageNoFlags);
    } else {
        ve = kvImageUnsupportedConversion;
    }
    if (ve == kvImageNoError) {
        gM2mVimg++;
        return;
    }

    /* Fallback: integer nearest-neighbor (fast, never stalls CPU) */
    gM2mSw++;
    for (int y = 0; y < idh; ++y) {
        const int sy = (y * ish) / idh;
        const uint8_t *sr = sBase + static_cast<size_t>(sy) * srcStride;
        uint8_t *dr = dBase + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < idw; ++x) {
            const int sx = (x * isw) / idw;
            memcpy(dr + static_cast<size_t>(x) * bppBytes,
                   sr + static_cast<size_t>(sx) * bppBytes, bppBytes);
        }
    }
}

static NS_RETURNS_RETAINED id houjiM2mInit(__attribute__((ns_consumed)) id self, SEL _cmd)
{
    (void)_cmd;
    if (!self) return nil;
    uint8_t *raw = reinterpret_cast<uint8_t *>((__bridge void *)self);
    uint32_t *caps = reinterpret_cast<uint32_t *>(raw + 0x08);
    caps[0] = 4u; caps[1] = 4u; caps[2] = 16u; caps[3] = 16u; caps[4] = 256u; caps[5] = 256u;
    double *up = reinterpret_cast<double *>(raw + 0x20);
    double *dn = reinterpret_cast<double *>(raw + 0x30);
    up[0] = 16.0; up[1] = 16.0;
    dn[0] = 16.0; dn[1] = 16.0;
    *reinterpret_cast<void **>(raw + 0x40) = nullptr;
    raw[0x48] = 1u; /* _supportsSymmetricScaling */
    raw[0x4c] = 0u; /* _useCustomCoeff */
    *reinterpret_cast<CFMutableDictionaryRef *>(raw + 0x50) =
        CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    static uint32_t sM2mInitLogs = 0u;
    if (++sM2mInitLogs <= 4u) {
        camDbg("FigM2MController init -> clean-room SW scaler ready (#%u)", sM2mInitLogs);
    }
    return self;
}

static int houjiM2mQueryCaps(id, SEL) { return 0; }
static int houjiM2mSetCustomFilter(id, SEL, int, int, unsigned, unsigned, unsigned, unsigned, float, float) { return 0; }
static int houjiM2mCopyHistogram(id, SEL, void *buf)
{
    if (buf) memset(buf, 0, 96u);
    return 0;
}

static int houjiM2mTransform(id, SEL, CVPixelBufferRef src, CGRect srcRect,
                             CVPixelBufferRef dst, CGRect dstRect, uint32_t symXform, bool sync)
{
    (void)symXform; (void)sync;
    if (!src || !dst) return -1;
    CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(dst, 0);
    const size_t sPlanes = CVPixelBufferGetPlaneCount(src);
    const size_t dPlanes = CVPixelBufferGetPlaneCount(dst);
    const uint32_t sW = static_cast<uint32_t>(CVPixelBufferGetWidth(src));
    const uint32_t sH = static_cast<uint32_t>(CVPixelBufferGetHeight(src));
    const uint32_t dW = static_cast<uint32_t>(CVPixelBufferGetWidth(dst));
    const uint32_t dH = static_cast<uint32_t>(CVPixelBufferGetHeight(dst));
    if (CGRectIsEmpty(srcRect)) srcRect = CGRectMake(0, 0, sW, sH);
    if (CGRectIsEmpty(dstRect)) dstRect = CGRectMake(0, 0, dW, dH);

    if (sPlanes >= 2u && dPlanes >= 2u) {
        const uint8_t *sY = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(src, 0));
        const uint8_t *sU = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(src, 1));
        uint8_t *dY = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dst, 0));
        uint8_t *dU = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dst, 1));
        const size_t sYs = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
        const size_t sUs = CVPixelBufferGetBytesPerRowOfPlane(src, 1);
        const size_t dYs = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
        const size_t dUs = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);
        const uint32_t sUw = static_cast<uint32_t>(CVPixelBufferGetWidthOfPlane(src, 1));
        const uint32_t sUh = static_cast<uint32_t>(CVPixelBufferGetHeightOfPlane(src, 1));
        const uint32_t dUw = static_cast<uint32_t>(CVPixelBufferGetWidthOfPlane(dst, 1));
        const uint32_t dUh = static_cast<uint32_t>(CVPixelBufferGetHeightOfPlane(dst, 1));
        const uint32_t yBpp = (sYs >= sW * 2u && dYs >= dW * 2u) ? 2u : 1u;
        const uint32_t uBpp = (sUs >= sUw * 4u && dUs >= dUw * 4u) ? 4u : 2u;
        if (yBpp == 1u && (dstRect.origin.x > 0.5 || dstRect.origin.y > 0.5 ||
                           dstRect.origin.x + dstRect.size.width + 0.5 < dW ||
                           dstRect.origin.y + dstRect.size.height + 0.5 < dH)) {
            clearFullNv12Black(dst, dH);
        }
        scalePlaneFast(sY, sYs, sW, sH, srcRect.origin.x, srcRect.origin.y, srcRect.size.width, srcRect.size.height,
                       dY, dYs, dW, dH, dstRect.origin.x, dstRect.origin.y, dstRect.size.width, dstRect.size.height, yBpp);
        scalePlaneFast(sU, sUs, sUw, sUh, srcRect.origin.x * 0.5, srcRect.origin.y * 0.5,
                       srcRect.size.width * 0.5, srcRect.size.height * 0.5,
                       dU, dUs, dUw, dUh, dstRect.origin.x * 0.5, dstRect.origin.y * 0.5,
                       dstRect.size.width * 0.5, dstRect.size.height * 0.5, uBpp);
        if (yBpp == 1u) padExtendedNv12Rows(dst, dW, dH);
    } else if (sPlanes == 0u && dPlanes == 0u) {
        const uint8_t *sP = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(src));
        uint8_t *dP = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(dst));
        const size_t sSt = CVPixelBufferGetBytesPerRow(src);
        const size_t dSt = CVPixelBufferGetBytesPerRow(dst);
        const uint32_t bpp = (sSt >= sW * 4u && dSt >= dW * 4u) ? 4u : 1u;
        scalePlaneFast(sP, sSt, sW, sH, srcRect.origin.x, srcRect.origin.y, srcRect.size.width, srcRect.size.height,
                       dP, dSt, dW, dH, dstRect.origin.x, dstRect.origin.y, dstRect.size.width, dstRect.size.height, bpp);
    }
    CVPixelBufferUnlockBaseAddress(dst, 0);
    CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    const uint32_t n = ++gM2mCalls;
    if (n == 1u || (n % 300u) == 0u) {
        camLog("M2M_SIMD calls=%u last=%ux%u->%ux%u (copy=%u vimg=%u sw=%u)",
               n, sW, sH, dW, dH, gM2mFastCopy, gM2mVimg, gM2mSw);
    }
    return 0;
}

static void installFigM2MControllerHook()
{
    dlopen("/System/Library/PrivateFrameworks/CMImaging.framework/CMImaging", RTLD_LAZY | RTLD_GLOBAL);
    Class cls = objc_getClass("FigM2MController");
    if (!cls) return;
    Method mInit = class_getInstanceMethod(cls, @selector(init));
    Method mCap  = class_getInstanceMethod(cls, sel_registerName("queryCapabilities"));
    Method mFilt = class_getInstanceMethod(cls, sel_registerName("setCustomFilter:alignment:sourceWidth:sourceHeight:destinationWidth:destinationHeight:luma_param:chroma_param:"));
    Method mHist = class_getInstanceMethod(cls, sel_registerName("copyHistogram:"));
    Method mXfm  = class_getInstanceMethod(cls, sel_registerName("_transform:srcRect:dst:dstRect:symmetricTransform:sync_m2m:"));
    if (mInit) method_setImplementation(mInit, reinterpret_cast<IMP>(houjiM2mInit));
    if (mCap)  method_setImplementation(mCap,  reinterpret_cast<IMP>(houjiM2mQueryCaps));
    if (mFilt) method_setImplementation(mFilt, reinterpret_cast<IMP>(houjiM2mSetCustomFilter));
    if (mHist) method_setImplementation(mHist, reinterpret_cast<IMP>(houjiM2mCopyHistogram));
    if (mXfm)  method_setImplementation(mXfm,  reinterpret_cast<IMP>(houjiM2mTransform));
    camLog("Hooked FigM2MController (init=%d cap=%d xfm=%d)", mInit ? 1 : 0, mCap ? 1 : 0, mXfm ? 1 : 0);
}

/* ---- BWGraph / BWNodeConnection format resolution diagnostic hook ---- */
using ResolveConnImp = BOOL (*)(id, SEL);
static ResolveConnImp gOrigResolveConn = nullptr;

static BOOL swizzledResolveCommonBufferFormat(id self, SEL _cmd)
{
    const BOOL ok = gOrigResolveConn ? gOrigResolveConn(self, _cmd) : NO;
    if (!ok) {
        static uint32_t sFailLogs = 0u;
        if (++sFailLogs <= 12u) {
            id outObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
            id inObj  = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("input"));
            id outNode = outObj ? ((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("node")) : nil;
            id inNode  = inObj  ? ((id (*)(id, SEL))objc_msgSend)(inObj,  sel_registerName("node")) : nil;
            id outReq  = outObj ? ((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("formatRequirements")) : nil;
            id inReq   = inObj  ? ((id (*)(id, SEL))objc_msgSend)(inObj,  sel_registerName("formatRequirements")) : nil;
            id outKeys = outObj ? ((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("specifiedAttachedMediaKeys")) : nil;
            id inKeys  = inObj  ? ((id (*)(id, SEL))objc_msgSend)(inObj,  sel_registerName("specifiedAttachedMediaKeys")) : nil;
            NSString *oDesc = [[outReq description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"nil";
            NSString *iDesc = [[inReq description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"nil";
            camLog("BWGraph RESOLVE FAIL #%u: %s -> %s keys=(%s vs %s)", sFailLogs,
                   outNode ? class_getName(object_getClass(outNode)) : "nil",
                   inNode  ? class_getName(object_getClass(inNode))  : "nil",
                   outKeys ? [[outKeys description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String : "nil",
                   inKeys  ? [[inKeys description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String : "nil");
            camLog("  outReq=%.380s", oDesc.UTF8String);
            camLog("  inReq=%.380s",  iDesc.UTF8String);
        }
    }
    return ok;
}

using BringUpImp = int (*)(id, SEL);
static BringUpImp gOrigBringUp = nullptr;

static int swizzledBringStreamUpToDate(id self, SEL _cmd)
{
    const int rc = gOrigBringUp ? gOrigBringUp(self, _cmd) : 0;
    if (rc != 0) {
        camLog("BWMultiStreamCameraSourceNode _bringStreamUpToDate -> rc=%d", rc);
    }
    return rc;
}

using NodeRenderImp = void (*)(id, SEL, CMSampleBufferRef, id);
using NodeErrImp    = void (*)(id, SEL, id, id);
static NodeErrImp    gOrigNodeErr       = nullptr;
static NodeRenderImp gOrigPhotRender    = nullptr;
static NodeRenderImp gOrigSinkRender    = nullptr;
static NodeErrImp    gOrigSinkErr       = nullptr;
static NodeRenderImp gOrigInfRender     = nullptr;
static NodeRenderImp gOrigStillScRender = nullptr;

static void swizzledMeteorRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    (void)_cmd; (void)inp;
    if (!sbuf) return;
    id outObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
    if (outObj) {
        if (!((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("liveFormat"))) {
            ((void (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("makeConfiguredFormatLive"));
        }
        ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(outObj, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}

static void swizzledInfRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    /* Bypass heavy Vision/Espresso/Metal segmentation inference on 12MP StillImage frames whose output
     * BWPhotonicEngineNode discards anyway; keep smaller preview frames (face/QR) untouched. */
    CVImageBufferRef ib = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : nullptr;
    if (ib && CVPixelBufferGetWidth(ib) >= 3000u) {
        id outObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
        if (outObj) {
            if (!((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("liveFormat"))) {
                ((void (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("makeConfiguredFormatLive"));
            }
            ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(outObj, sel_registerName("emitSampleBuffer:"), sbuf);
            return;
        }
    }
    if (gOrigInfRender) gOrigInfRender(self, _cmd, sbuf, inp);
}

static inline bool isBiPlanarYuv10Fmt(OSType f)
{
    return f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
           f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
}
static inline bool isBiPlanarYuv8Fmt(OSType f)
{
    return f == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
           f == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

/* 6-thread NEON 1:1 crop + fixed-point 2D bilinear scaler (xf20/420f -> 420f) replacing
 * Apple's 2.8-3.5s single-core CPU VTPixelTransferSession inside BWStillImageScalerNode. */
static void fastCropScaleYuvTo420f(CVPixelBufferRef srcPB, CGRect cropPx, CVPixelBufferRef dstPB)
{
    const OSType sFmt = CVPixelBufferGetPixelFormatType(srcPB);
    const bool s10 = isBiPlanarYuv10Fmt(sFmt);
    const uint32_t sW = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPB));
    const uint32_t sH = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPB));
    const uint32_t dW = static_cast<uint32_t>(CVPixelBufferGetWidth(dstPB));
    const uint32_t dH = static_cast<uint32_t>(CVPixelBufferGetHeight(dstPB));
    const double sx0 = cropPx.origin.x, sy0 = cropPx.origin.y;
    const double sw  = cropPx.size.width, sh = cropPx.size.height;

    CVPixelBufferLockBaseAddress(srcPB, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(dstPB, 0);
    const uint8_t *sY = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPB, 0));
    const uint8_t *sU = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPB, 1));
    const size_t sYs  = CVPixelBufferGetBytesPerRowOfPlane(srcPB, 0);
    const size_t sUs  = CVPixelBufferGetBytesPerRowOfPlane(srcPB, 1);
    uint8_t *dY       = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPB, 0));
    uint8_t *dU       = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPB, 1));
    const size_t dYs  = CVPixelBufferGetBytesPerRowOfPlane(dstPB, 0);
    const size_t dUs  = CVPixelBufferGetBytesPerRowOfPlane(dstPB, 1);

    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    constexpr size_t kStripes = 6u;

    const bool is1to1 = (fabs(sw - static_cast<double>(dW)) < 1.5 && fabs(sh - static_cast<double>(dH)) < 1.5);
    if (is1to1) {
        int ix0 = static_cast<int>(llround(sx0)) & ~1;
        int iy0 = static_cast<int>(llround(sy0)) & ~1;
        if (ix0 < 0) ix0 = 0;
        if (iy0 < 0) iy0 = 0;
        if (static_cast<uint32_t>(ix0) + dW > sW) ix0 = (sW >= dW) ? static_cast<int>((sW - dW) & ~1u) : 0;
        if (static_cast<uint32_t>(iy0) + dH > sH) iy0 = (sH >= dH) ? static_cast<int>((sH - dH) & ~1u) : 0;
        const uint32_t ux0 = static_cast<uint32_t>(ix0);
        const uint32_t uy0 = static_cast<uint32_t>(iy0);
        const uint32_t dH2 = dH >> 1;
        const uint32_t uy0_2 = uy0 >> 1;

        dispatch_apply(kStripes, q, ^(size_t t) {
            const uint32_t yStart = static_cast<uint32_t>((static_cast<uint64_t>(t) * dH) / kStripes);
            const uint32_t yEnd   = static_cast<uint32_t>((static_cast<uint64_t>(t + 1u) * dH) / kStripes);
            for (uint32_t y = yStart; y < yEnd; ++y) {
                uint8_t *dst = dY + static_cast<size_t>(y) * dYs;
                if (s10) {
                    const uint16_t *src = reinterpret_cast<const uint16_t *>(sY + static_cast<size_t>(uy0 + y) * sYs) + ux0;
                    uint32_t x = 0;
                    for (; x + 16u <= dW; x += 16u) {
                        uint8x8_t lo = vshrn_n_u16(vld1q_u16(src + x), 8);
                        uint8x8_t hi = vshrn_n_u16(vld1q_u16(src + x + 8u), 8);
                        vst1q_u8(dst + x, vcombine_u8(lo, hi));
                    }
                    for (; x < dW; ++x) dst[x] = static_cast<uint8_t>(src[x] >> 8);
                } else {
                    memcpy(dst, sY + static_cast<size_t>(uy0 + y) * sYs + ux0, dW);
                }
            }
            const uint32_t uStart = static_cast<uint32_t>((static_cast<uint64_t>(t) * dH2) / kStripes);
            const uint32_t uEnd   = static_cast<uint32_t>((static_cast<uint64_t>(t + 1u) * dH2) / kStripes);
            for (uint32_t y = uStart; y < uEnd; ++y) {
                uint8_t *dst = dU + static_cast<size_t>(y) * dUs;
                if (s10) {
                    const uint16_t *src = reinterpret_cast<const uint16_t *>(sU + static_cast<size_t>(uy0_2 + y) * sUs) + ux0;
                    uint32_t x = 0;
                    for (; x + 16u <= dW; x += 16u) {
                        uint8x8_t lo = vshrn_n_u16(vld1q_u16(src + x), 8);
                        uint8x8_t hi = vshrn_n_u16(vld1q_u16(src + x + 8u), 8);
                        vst1q_u8(dst + x, vcombine_u8(lo, hi));
                    }
                    for (; x < dW; ++x) dst[x] = static_cast<uint8_t>(src[x] >> 8);
                } else {
                    memcpy(dst, sU + static_cast<size_t>(uy0_2 + y) * sUs + ux0, dW);
                }
            }
        });
    } else {
        /* Fast register-stepped 16.16 fixed-point 2D bilinear (zero LUT loads) for 2x/digital zoom */
        const uint32_t sW2 = sW >> 1, sH2 = sH >> 1, dW2 = dW >> 1, dH2 = dH >> 1;
        const int64_t stepX  = static_cast<int64_t>(llround((sw / static_cast<double>(dW)) * 65536.0));
        const int64_t startX = static_cast<int64_t>(llround((sx0 + 0.5 * sw / static_cast<double>(dW) - 0.5) * 65536.0));
        const int64_t maxX   = static_cast<int64_t>(sW - 2u) << 16;
        const int64_t stepU  = static_cast<int64_t>(llround(((sw * 0.5) / static_cast<double>(dW2)) * 65536.0));
        const int64_t startU = static_cast<int64_t>(llround((sx0 * 0.5 + 0.5 * (sw * 0.5) / static_cast<double>(dW2) - 0.5) * 65536.0));
        const int64_t maxU   = static_cast<int64_t>(sW2 - 2u) << 16;
        const double sy0_2 = sy0 * 0.5, sh_2 = sh * 0.5;

        dispatch_apply(kStripes, q, ^(size_t t) {
            const uint32_t yStart = static_cast<uint32_t>((static_cast<uint64_t>(t) * dH) / kStripes);
            const uint32_t yEnd   = static_cast<uint32_t>((static_cast<uint64_t>(t + 1u) * dH) / kStripes);
            for (uint32_t y = yStart; y < yEnd; ++y) {
                double fy = sy0 + (static_cast<double>(y) + 0.5) * sh / static_cast<double>(dH) - 0.5;
                if (fy < 0.0) fy = 0.0;
                if (fy > static_cast<double>(sH - 1u)) fy = static_cast<double>(sH - 1u);
                const uint32_t iy0 = static_cast<uint32_t>(fy);
                const uint32_t iy1 = (iy0 + 1u < sH) ? (iy0 + 1u) : iy0;
                const uint32_t wy  = static_cast<uint32_t>((fy - static_cast<double>(iy0)) * 256.0 + 0.5);
                const uint32_t wy0 = 256u - wy;
                uint8_t *dst = dY + static_cast<size_t>(y) * dYs;
                int64_t fx = startX;
                if (s10) {
                    const uint16_t *r0 = reinterpret_cast<const uint16_t *>(sY + static_cast<size_t>(iy0) * sYs);
                    const uint16_t *r1 = reinterpret_cast<const uint16_t *>(sY + static_cast<size_t>(iy1) * sYs);
                    for (uint32_t x = 0; x < dW; ++x, fx += stepX) {
                        const int64_t cfx = (fx < 0) ? 0 : ((fx > maxX) ? maxX : fx);
                        const uint32_t ix = static_cast<uint32_t>(cfx >> 16);
                        const uint32_t wx = static_cast<uint32_t>((cfx >> 8) & 0xff);
                        const uint32_t wx0 = 256u - wx;
                        const uint32_t top = ((r0[ix] >> 8) * wx0 + (r0[ix + 1u] >> 8) * wx) >> 8;
                        const uint32_t bot = ((r1[ix] >> 8) * wx0 + (r1[ix + 1u] >> 8) * wx) >> 8;
                        dst[x] = static_cast<uint8_t>((top * wy0 + bot * wy + 128u) >> 8);
                    }
                } else {
                    const uint8_t *r0 = sY + static_cast<size_t>(iy0) * sYs;
                    const uint8_t *r1 = sY + static_cast<size_t>(iy1) * sYs;
                    for (uint32_t x = 0; x < dW; ++x, fx += stepX) {
                        const int64_t cfx = (fx < 0) ? 0 : ((fx > maxX) ? maxX : fx);
                        const uint32_t ix = static_cast<uint32_t>(cfx >> 16);
                        const uint32_t wx = static_cast<uint32_t>((cfx >> 8) & 0xff);
                        const uint32_t wx0 = 256u - wx;
                        const uint32_t top = (r0[ix] * wx0 + r0[ix + 1u] * wx) >> 8;
                        const uint32_t bot = (r1[ix] * wx0 + r1[ix + 1u] * wx) >> 8;
                        dst[x] = static_cast<uint8_t>((top * wy0 + bot * wy + 128u) >> 8);
                    }
                }
            }
            const uint32_t uStart = static_cast<uint32_t>((static_cast<uint64_t>(t) * dH2) / kStripes);
            const uint32_t uEnd   = static_cast<uint32_t>((static_cast<uint64_t>(t + 1u) * dH2) / kStripes);
            for (uint32_t y = uStart; y < uEnd; ++y) {
                double fy = sy0_2 + (static_cast<double>(y) + 0.5) * sh_2 / static_cast<double>(dH2) - 0.5;
                if (fy < 0.0) fy = 0.0;
                if (fy > static_cast<double>(sH2 - 1u)) fy = static_cast<double>(sH2 - 1u);
                const uint32_t iy0 = static_cast<uint32_t>(fy);
                const uint32_t iy1 = (iy0 + 1u < sH2) ? (iy0 + 1u) : iy0;
                const uint32_t wy  = static_cast<uint32_t>((fy - static_cast<double>(iy0)) * 256.0 + 0.5);
                const uint32_t wy0 = 256u - wy;
                uint8_t *dst = dU + static_cast<size_t>(y) * dUs;
                int64_t fx = startU;
                if (s10) {
                    const uint16_t *r0 = reinterpret_cast<const uint16_t *>(sU + static_cast<size_t>(iy0) * sUs);
                    const uint16_t *r1 = reinterpret_cast<const uint16_t *>(sU + static_cast<size_t>(iy1) * sUs);
                    for (uint32_t x = 0; x < dW2; ++x, fx += stepU) {
                        const int64_t cfx = (fx < 0) ? 0 : ((fx > maxU) ? maxU : fx);
                        const uint32_t a = static_cast<uint32_t>(cfx >> 16) * 2u;
                        const uint32_t wx = static_cast<uint32_t>((cfx >> 8) & 0xff);
                        const uint32_t wx0 = 256u - wx;
                        const uint32_t tu = ((r0[a] >> 8) * wx0 + (r0[a + 2u] >> 8) * wx) >> 8;
                        const uint32_t bu = ((r1[a] >> 8) * wx0 + (r1[a + 2u] >> 8) * wx) >> 8;
                        const uint32_t tv = ((r0[a + 1u] >> 8) * wx0 + (r0[a + 3u] >> 8) * wx) >> 8;
                        const uint32_t bv = ((r1[a + 1u] >> 8) * wx0 + (r1[a + 3u] >> 8) * wx) >> 8;
                        dst[x * 2u]      = static_cast<uint8_t>((tu * wy0 + bu * wy + 128u) >> 8);
                        dst[x * 2u + 1u] = static_cast<uint8_t>((tv * wy0 + bv * wy + 128u) >> 8);
                    }
                } else {
                    const uint8_t *r0 = sU + static_cast<size_t>(iy0) * sUs;
                    const uint8_t *r1 = sU + static_cast<size_t>(iy1) * sUs;
                    for (uint32_t x = 0; x < dW2; ++x, fx += stepU) {
                        const int64_t cfx = (fx < 0) ? 0 : ((fx > maxU) ? maxU : fx);
                        const uint32_t a = static_cast<uint32_t>(cfx >> 16) * 2u;
                        const uint32_t wx = static_cast<uint32_t>((cfx >> 8) & 0xff);
                        const uint32_t wx0 = 256u - wx;
                        const uint32_t tu = (r0[a] * wx0 + r0[a + 2u] * wx) >> 8;
                        const uint32_t bu = (r1[a] * wx0 + r1[a + 2u] * wx) >> 8;
                        const uint32_t tv = (r0[a + 1u] * wx0 + r0[a + 3u] * wx) >> 8;
                        const uint32_t bv = (r1[a + 1u] * wx0 + r1[a + 3u] * wx) >> 8;
                        dst[x * 2u]      = static_cast<uint8_t>((tu * wy0 + bu * wy + 128u) >> 8);
                        dst[x * 2u + 1u] = static_cast<uint8_t>((tv * wy0 + bv * wy + 128u) >> 8);
                    }
                }
            }
        });
    }

    padExtendedNv12Rows(dstPB, dW, dH);
    CVPixelBufferUnlockBaseAddress(dstPB, 0);
    CVPixelBufferUnlockBaseAddress(srcPB, kCVPixelBufferLock_ReadOnly);
    CVBufferPropagateAttachments(srcPB, dstPB);
}

using BwCopySbufNewPbFn = OSStatus (*)(CMSampleBufferRef, CVPixelBufferRef, CMVideoFormatDescriptionRef *, CMSampleBufferRef *);
using FigMetaUpdCropFn  = void (*)(NSMutableDictionary *, CMVideoDimensions, CMVideoDimensions, CGRect, CGRect);
using FigMetaUpdDimsFn  = void (*)(NSMutableDictionary *, CMVideoDimensions, CMVideoDimensions);
using FigMetaPrevCropFn = void (*)(NSMutableDictionary *);

static void swizzledStillScRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    const double t0 = CFAbsoluteTimeGetCurrent();
    CVPixelBufferRef srcPB = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : nullptr;
    const OSType sFmt = srcPB ? CVPixelBufferGetPixelFormatType(srcPB) : 0;
    if (srcPB && (isBiPlanarYuv10Fmt(sFmt) || isBiPlanarYuv8Fmt(sFmt))) {
        const uint32_t sW = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPB));
        const uint32_t sH = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPB));
        NSString *kMetaKey = symStr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", @"MetadataDictionary");
        NSString *kStillSettingsKey = symStr("kBWNodeSampleBufferAttachmentKey_StillSettings", @"StillSettings");
        NSString *kCropKey = symStr("kFigCaptureStreamMetadata_FinalCropRect", @"FinalCropRect");
        NSDictionary *meta = (__bridge NSDictionary *)CMGetAttachment(sbuf, (__bridge CFStringRef)kMetaKey, nullptr);
        id settings = (__bridge id)CMGetAttachment(sbuf, (__bridge CFStringRef)kStillSettingsKey, nullptr);
        id req = (settings && [settings respondsToSelector:sel_registerName("requestedSettings")])
                     ? ((id (*)(id, SEL))objc_msgSend)(settings, sel_registerName("requestedSettings")) : nil;
        uint32_t dW = 0, dH = 0;
        if (req && [req respondsToSelector:sel_registerName("outputWidth")] &&
                   [req respondsToSelector:sel_registerName("outputHeight")]) {
            dW = static_cast<uint32_t>(((unsigned long (*)(id, SEL))objc_msgSend)(req, sel_registerName("outputWidth")));
            dH = static_cast<uint32_t>(((unsigned long (*)(id, SEL))objc_msgSend)(req, sel_registerName("outputHeight")));
        }
        if (!dW || !dH) {
            if ([self respondsToSelector:sel_registerName("resizedOutputDimensions")]) {
                CMVideoDimensions rdim = ((CMVideoDimensions (*)(id, SEL))objc_msgSend)(self, sel_registerName("resizedOutputDimensions"));
                if (rdim.width > 0 && rdim.height > 0) {
                    dW = static_cast<uint32_t>(rdim.width);
                    dH = static_cast<uint32_t>(rdim.height);
                }
            }
        }
        if (!dW || !dH) { dW = sW; dH = sH; }
        if (sW > sH && dW < dH) std::swap(dW, dH);
        dW &= ~1u; dH &= ~1u;

        CGRect normCrop = CGRectMake(0.0, 0.0, 1.0, 1.0);
        id crObj = [meta isKindOfClass:[NSDictionary class]] ? meta[kCropKey] : nil;
        if ([crObj isKindOfClass:[NSDictionary class]]) {
            CGRect tmp = CGRectZero;
            if (CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)crObj, &tmp) &&
                tmp.size.width > 0.01 && tmp.size.height > 0.01 &&
                tmp.size.width <= 1.001 && tmp.size.height <= 1.001) {
                normCrop = tmp;
            }
        }

        const bool hasCrop = (normCrop.origin.x > 0.0005 || normCrop.origin.y > 0.0005 ||
                              normCrop.size.width < 0.9995 || normCrop.size.height < 0.9995);
        const bool needResize = (dW != sW || dH != sH);
        if (hasCrop || needResize) {
            double sx0 = normCrop.origin.x * static_cast<double>(sW);
            double sy0 = normCrop.origin.y * static_cast<double>(sH);
            double sw  = normCrop.size.width * static_cast<double>(sW);
            double sh  = normCrop.size.height * static_cast<double>(sH);
            if (sx0 < 0.0) sx0 = 0.0;
            if (sy0 < 0.0) sy0 = 0.0;
            if (sx0 + sw > static_cast<double>(sW)) sw = static_cast<double>(sW) - sx0;
            if (sy0 + sh > static_cast<double>(sH)) sh = static_cast<double>(sH) - sy0;
            const double dAspect = static_cast<double>(dW) / static_cast<double>(dH);
            const double sAspect = sw / sh;
            if (sAspect > dAspect * 1.002) {
                const double newSw = sh * dAspect;
                sx0 += (sw - newSw) * 0.5;
                sw = newSw;
            } else if (sAspect < dAspect * 0.998) {
                const double newSh = sw / dAspect;
                sy0 += (sh - newSh) * 0.5;
                sh = newSh;
            }

            static BwCopySbufNewPbFn sCopyWithPb = reinterpret_cast<BwCopySbufNewPbFn>(
                dlsym(RTLD_DEFAULT, "BWCMSampleBufferCreateCopyWithNewPixelBuffer"));
            static FigMetaUpdCropFn sUpdCrop = reinterpret_cast<FigMetaUpdCropFn>(
                dlsym(RTLD_DEFAULT, "FigCaptureMetadataUtilitiesUpdateMetadataForStillImageCrop"));
            static FigMetaUpdDimsFn sUpdDims = reinterpret_cast<FigMetaUpdDimsFn>(
                dlsym(RTLD_DEFAULT, "FigCaptureMetadataUtilitiesUpdateMetadataForNewFinalDimensions"));
            static FigMetaPrevCropFn sPrevCrop = reinterpret_cast<FigMetaPrevCropFn>(
                dlsym(RTLD_DEFAULT, "FigCaptureMetadataUtilitiesPreventFurtherCropping"));

            id outObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
            if (sCopyWithPb && outObj) {
                CVPixelBufferRef dstPB = nullptr;
                NSDictionary *attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
                CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, dW, dH,
                                                  kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                                  (__bridge CFDictionaryRef)attrs, &dstPB);
                if (cr == kCVReturnSuccess && dstPB) {
                    const CGRect cropPx = CGRectMake(sx0, sy0, sw, sh);
                    fastCropScaleYuvTo420f(srcPB, cropPx, dstPB);
                    CMVideoFormatDescriptionRef fmtDesc = nullptr;
                    CMSampleBufferRef outSbuf = nullptr;
                    OSStatus cSt = sCopyWithPb(sbuf, dstPB, &fmtDesc, &outSbuf);
                    if (fmtDesc) CFRelease(fmtDesc);
                    CVPixelBufferRelease(dstPB);
                    if (cSt == 0 && outSbuf) {
                        NSMutableDictionary *mMeta = [meta isKindOfClass:[NSDictionary class]]
                                                         ? [meta mutableCopy]
                                                         : [NSMutableDictionary dictionary];
                        const CMVideoDimensions inDims  = { static_cast<int32_t>(sW), static_cast<int32_t>(sH) };
                        const CMVideoDimensions outDims = { static_cast<int32_t>(dW), static_cast<int32_t>(dH) };
                        if (sUpdCrop) sUpdCrop(mMeta, inDims, outDims, cropPx, CGRectNull);
                        if (sUpdDims) sUpdDims(mMeta, inDims, outDims);
                        if (sPrevCrop) sPrevCrop(mMeta);
                        else [mMeta removeObjectForKey:kCropKey];
                        CMSetAttachment(outSbuf, (__bridge CFStringRef)kMetaKey,
                                        (__bridge CFDictionaryRef)mMeta, kCMAttachmentMode_ShouldPropagate);
                        const double dtMs = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
                        camLog("StillImageScaler FAST %ux%u(0x%08x) crop=(%.0f,%.0f %.0fx%.0f)->%ux%u(420f) dt=%.1fms",
                               sW, sH, (unsigned)sFmt, sx0, sy0, sw, sh, dW, dH, dtMs);
                        ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(
                            outObj, sel_registerName("emitSampleBuffer:"), outSbuf);
                        CFRelease(outSbuf);
                        return;
                    }
                    if (outSbuf) CFRelease(outSbuf);
                }
            }
        }
    }
    if (gOrigStillScRender) gOrigStillScRender(self, _cmd, sbuf, inp);
    const double dtMs = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    if (dtMs >= 15.0) {
        camLog("PIPE-DIAG: StillImageScaler dt=%.1fms", dtMs);
    }
}

static void swizzledNodeErr(id self, SEL _cmd, id errObj, id inp)
{
    int code = errObj ? ((int (*)(id, SEL))objc_msgSend)(errObj, sel_registerName("errorCode")) : 0;
    camLog("PIPE-DIAG: %s.handleNodeError code=%d",
           self ? class_getName(object_getClass(self)) : "nil", code);
    if (gOrigNodeErr) gOrigNodeErr(self, _cmd, errObj, inp);
}
static void swizzledPhotRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    (void)_cmd; (void)inp;
    if (!sbuf) return;
    /* Route our Adreno 750 Metal Compute ISP StillImage frame cleanly past Apple H15 proprietary NRF shaders
     * straight into BWStillImageScalerNode -> BWMeteorHeadroomNode -> BWPhotoEncoderNode -> StillImageSink -> DCIM. */
    NSString *kMetaKey = symStr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", @"MetadataDictionary");
    NSString *kPreBrMeta = symStr("kFigCaptureStreamMetadata_PreBracketingFrame", @"PreBracketingFrame");
    NSString *kBrSeqKey  = symStr("kFigCaptureStreamMetadata_BracketedCaptureSequenceNumber", @"BracketedCaptureSequenceNumber");
    NSDictionary *meta = (__bridge NSDictionary *)CMGetAttachment(sbuf, (__bridge CFStringRef)kMetaKey, nullptr);
    const bool isPre = [meta isKindOfClass:[NSDictionary class]] && [meta[kPreBrMeta] boolValue];
    const int brSeq  = ([meta isKindOfClass:[NSDictionary class]] && meta[kBrSeqKey]) ? [meta[kBrSeqKey] intValue] : 0;
    CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sbuf);
    if (isPre || brSeq > 1) {
        camLog("PIPE-DIAG: PhotonicEngine.skip pre=%d seq=%d", isPre ? 1 : 0, brSeq);
        return;
    }
    id outObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
    if (outObj) {
        id lf = ((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("liveFormat"));
        if (!lf) {
            ((void (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("makeConfiguredFormatLive"));
        }
        camLog("PIPE-DIAG: PhotonicEngine.PASSTHROUGH emit seq=%d (%lux%lu)", brSeq,
               ib ? (unsigned long)CVPixelBufferGetWidth(ib) : 0ul,
               ib ? (unsigned long)CVPixelBufferGetHeight(ib) : 0ul);
        ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(outObj, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}
static void swizzledSinkRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    camLog("PIPE-DIAG: StillImageSink.render sbuf=%d!", sbuf ? 1 : 0);
    if (gOrigSinkRender) gOrigSinkRender(self, _cmd, sbuf, inp);
}
static void swizzledSinkErr(id self, SEL _cmd, id errObj, id inp)
{
    int code = errObj ? ((int (*)(id, SEL))objc_msgSend)(errObj, sel_registerName("errorCode")) : 0;
    camLog("PIPE-DIAG: StillImageSink.handleNodeError code=%d", code);
    if (gOrigSinkErr) gOrigSinkErr(self, _cmd, errObj, inp);
}

/* ---- Disable Apple H15 proprietary SoftISP ('bvc8' compressed raw) so StillImage uses our Adreno 750 Metal Compute ISP YUV pipeline ---- */
using BoolGetterImp = BOOL (*)(id, SEL);
using BoolSetterImp = void (*)(id, SEL, BOOL);
static BoolSetterImp gOrigDevSetSoftIsp = nullptr;
static BoolSetterImp gOrigDevSetRawOut  = nullptr;
static BoolSetterImp gOrigSrcSetSoftIsp = nullptr;
static BoolSetterImp gOrigPipeSetSoftIsp = nullptr;

static BOOL houjiReturnNo(id, SEL) { return NO; }
static void houjiDevSetSoftIsp(id self, SEL _cmd, BOOL)
{
    if (gOrigDevSetSoftIsp) gOrigDevSetSoftIsp(self, _cmd, NO);
}
static void houjiDevSetRawOut(id self, SEL _cmd, BOOL)
{
    if (gOrigDevSetRawOut) gOrigDevSetRawOut(self, _cmd, NO);
}
static void houjiSrcSetSoftIsp(id self, SEL _cmd, BOOL)
{
    if (gOrigSrcSetSoftIsp) gOrigSrcSetSoftIsp(self, _cmd, NO);
}
static void houjiPipeSetSoftIsp(id self, SEL _cmd, BOOL)
{
    if (gOrigPipeSetSoftIsp) gOrigPipeSetSoftIsp(self, _cmd, NO);
}

static void installDisableSoftIspHooks()
{
    int n = 0;
    if (Class c = objc_getClass("FigCaptureSourceVideoFormat")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("configureForSoftISPSupport"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(houjiReturnNo));
            n++;
        }
    }
    if (Class c = objc_getClass("FigCapturePhotonicEngineSinkPipelineConfiguration")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("setSoftISPSupported:"))) {
            gOrigPipeSetSoftIsp = reinterpret_cast<BoolSetterImp>(method_setImplementation(m, reinterpret_cast<IMP>(houjiPipeSetSoftIsp)));
            n++;
        }
    }
    if (Class c = objc_getClass("BWFigVideoCaptureDevice")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("setSoftISPEnabled:"))) {
            gOrigDevSetSoftIsp = reinterpret_cast<BoolSetterImp>(method_setImplementation(m, reinterpret_cast<IMP>(houjiDevSetSoftIsp)));
            n++;
        }
        if (Method m = class_getInstanceMethod(c, sel_registerName("setSensorRawStillImageOutputsEnabled:"))) {
            gOrigDevSetRawOut = reinterpret_cast<BoolSetterImp>(method_setImplementation(m, reinterpret_cast<IMP>(houjiDevSetRawOut)));
            n++;
        }
    }
    if (Class c = objc_getClass("BWMultiStreamCameraSourceNodeConfiguration")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("setConfigureForSoftISPSupport:"))) {
            gOrigSrcSetSoftIsp = reinterpret_cast<BoolSetterImp>(method_setImplementation(m, reinterpret_cast<IMP>(houjiSrcSetSoftIsp)));
            n++;
        }
    }
    camLog("Disabled Apple SoftISP bvc8 path (%d/5 hooks) -> routing StillImage via Adreno 750 Metal ISP YUV", n);
}

/* ---- Enable CMPhoto built-in software HEVC/JPEG encoder on SM8650 (no Apple H15 AVE/AppleJPEG HW) ---- */
using CmOpenContImp = int (*)(id, SEL, NSDictionary *, int64_t);
using CmAddMainImp  = int (*)(id, SEL, CVPixelBufferRef, NSDictionary *, NSDictionary *, int64_t *);
using CmAddThumbImp = int (*)(id, SEL, CVPixelBufferRef, NSDictionary *, int64_t);
using CmAddAuxImp   = int (*)(id, SEL, CVPixelBufferRef, int, NSDictionary *, NSDictionary *, int64_t, int64_t *);
using CmAddMetaImp  = int (*)(id, SEL, NSDictionary *, int64_t);
using CmCloseImp    = int (*)(id, SEL);
using CmCloseOutImp = int (*)(id, SEL, IOSurfaceRef *);
static CmOpenContImp gOrigCmOpenCont = nullptr;
static CmAddMainImp  gOrigCmAddMain  = nullptr;
static CmAddThumbImp gOrigCmAddThumb = nullptr;
static CmAddAuxImp   gOrigCmAddAux   = nullptr;
static CmAddMetaImp  gOrigCmAddMeta  = nullptr;
static CmCloseImp    gOrigCmClose    = nullptr;
static CmCloseOutImp gOrigCmCloseOut = nullptr;

static NSMutableDictionary *patchCmPhotoEncodeOpts(NSDictionary *opts)
{
    NSMutableDictionary *m = opts ? [opts mutableCopy] : [NSMutableDictionary dictionary];
    m[symStr("kCMPhotoCompressionOption_EnableSoftwareHEVCEncoder", @"EnableSoftwareHEVCEncoder")] = @YES;
    m[symStr("kCMPhotoCompressionOption_PreferSoftwareCodec", @"PreferSoftwareCodec")] = @YES;
    m[symStr("kCMPhotoCompressionOption_RequireHardwareCodec", @"RequireHardwareCodec")] = @NO;
    m[symStr("kCMPhotoCompressionOption_DisableMSRForTransfer", @"DisableMSRForTransfer")] = @YES;
    m[symStr("kCMPhotoCompressionOption_DisableGPUForTransfer", @"DisableGPUForTransfer")] = @YES;
    m[symStr("kCMPhotoCompressionOption_AllowAsynchronousEncode", @"AllowAsynchronousEncode")] = @NO;
    m[symStr("kCMPhotoCompressionOption_UseCodecSessionPool", @"UseCodecSessionPool")] = @NO;
    m[symStr("kCMPhotoJPEGSoftwareFallback", @"JPEGSoftwareFallback")] = @YES;
    m[symStr("kCMPhotoJPEGSoftwareEncode", @"JPEGSoftwareEncode")] = @YES;
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_Tiling", @"Tiling")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_TiledGrid", @"TiledGrid")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_BitDepth", @"BitDepth")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_PoolCompressedSurfaces", @"PoolCompressedSurfaces")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_IncludeThumbnailWithOptions", @"IncludeThumbnailWithOptions")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_QualityControllerType", @"QualityControllerType")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_QualityControllerParameters", @"QualityControllerParameters")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_Priority", @"Priority")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_ThreadPriority", @"ThreadPriority")];
    [m removeObjectForKey:symStr("kCMPhotoCompressionOption_UseExperimentalMSRAcceleratorForTransfer", @"UseExperimentalMSRAcceleratorForTransfer")];
    return m;
}

static CVPixelBufferRef narrow10BitTo8BitNv12(CVPixelBufferRef src)
{
    if (!src) return nullptr;
    const OSType fmt = CVPixelBufferGetPixelFormatType(src);
    if (fmt != kCVPixelFormatType_420YpCbCr10BiPlanarFullRange &&
        fmt != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
        return nullptr;
    }
    const uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(src));
    const uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(src));
    const bool vidRange = (fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    CVPixelBufferRef dst = createNv12PixelBuffer(w, h, vidRange, 0);
    if (!dst) return nullptr;
    CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(dst, 0);
    const uint8_t *sY  = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(src, 0));
    const uint8_t *sUV = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(src, 1));
    uint8_t *dY        = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dst, 0));
    uint8_t *dUV       = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dst, 1));
    const size_t sYs = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
    const size_t sUs = CVPixelBufferGetBytesPerRowOfPlane(src, 1);
    const size_t dYs = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
    const size_t dUs = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);
    if (sY && sUV && dY && dUV) {
        for (uint32_t r = 0; r < h; ++r) {
            narrowRow10To8Neon(dY + static_cast<size_t>(r) * dYs,
                               reinterpret_cast<const uint16_t *>(sY + static_cast<size_t>(r) * sYs), w);
        }
        for (uint32_t r = 0; r < h / 2u; ++r) {
            narrowRow10To8Neon(dUV + static_cast<size_t>(r) * dUs,
                               reinterpret_cast<const uint16_t *>(sUV + static_cast<size_t>(r) * sUs), w);
        }
    }
    CVPixelBufferUnlockBaseAddress(dst, 0);
    CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    CVBufferPropagateAttachments(src, dst);
    return dst;
}

static int swizzledCmOpenCont(id self, SEL _cmd, NSDictionary *opts, int64_t sid)
{
    /* Force synchronous CMPhoto encoding ([self + 0x24] = _asyncEncoding = 0) for deterministic error reporting. */
    uint8_t *raw = reinterpret_cast<uint8_t *>((__bridge void *)self);
    raw[0x24] = 0u;
    NSMutableDictionary *m = opts ? [opts mutableCopy] : [NSMutableDictionary dictionary];
    m[symStr("kCMPhotoCompressionContainerOption_EnableSoftwareHEVCEncoder", @"EnableSoftwareHEVCEncoder")] = @YES;
    id fmtVal = m[symStr("kCMPhotoCompressionContainerOption_Format", @"Format")];
    const int rc = gOrigCmOpenCont ? gOrigCmOpenCont(self, _cmd, m, sid) : 0;
    if (rc != 0) {
        camLog("CMPHOTO openContainer sid=%lld fmt=%d rc=%d",
               static_cast<long long>(sid),
               [fmtVal isKindOfClass:[NSNumber class]] ? [fmtVal intValue] : -1, rc);
    }
    return rc;
}

static int swizzledCmAddMain(id self, SEL _cmd, CVPixelBufferRef pb, NSDictionary *meta, NSDictionary *opts, int64_t *handleOut)
{
    if (!pb) {
        /* Skip nil prewarm reservation to avoid poisoning software encoder state */
        return gOrigCmAddMain ? gOrigCmAddMain(self, _cmd, pb, meta, opts, handleOut) : 0;
    }
    const double t0 = CFAbsoluteTimeGetCurrent();
    NSMutableDictionary *m = patchCmPhotoEncodeOpts(opts);
    CVPixelBufferRef pb8 = narrow10BitTo8BitNv12(pb);
    const double tN = CFAbsoluteTimeGetCurrent();
    CVPixelBufferRef usePb = pb8 ? pb8 : pb;
    const int rc = gOrigCmAddMain ? gOrigCmAddMain(self, _cmd, usePb, meta, m, handleOut) : 0;
    const double t1 = CFAbsoluteTimeGetCurrent();
    id codec = opts[symStr("kCMPhotoCompressionOption_CodecType", @"CodecType")];
    camLog("CMPHOTO addMain (%lux%lu) codec=0x%x rc=%d narrow=%.1fms enc=%.1fms",
           (unsigned long)CVPixelBufferGetWidth(usePb),
           (unsigned long)CVPixelBufferGetHeight(usePb),
           [codec isKindOfClass:[NSNumber class]] ? [codec unsignedIntValue] : 0u,
           rc, (tN - t0) * 1000.0, (t1 - tN) * 1000.0);
    if (pb8) CFRelease(pb8);
    return rc;
}

static int swizzledCmAddThumb(id self, SEL _cmd, CVPixelBufferRef pb, NSDictionary *opts, int64_t parentHandle)
{
    const double t0 = CFAbsoluteTimeGetCurrent();
    NSMutableDictionary *m = patchCmPhotoEncodeOpts(opts);
    CVPixelBufferRef pb8 = pb ? narrow10BitTo8BitNv12(pb) : nullptr;
    CVPixelBufferRef usePb = pb8 ? pb8 : pb;
    const int rc = gOrigCmAddThumb ? gOrigCmAddThumb(self, _cmd, usePb, m, parentHandle) : 0;
    camLog("CMPHOTO addThumb rc=%d dt=%.1fms", rc, (CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    if (pb8) CFRelease(pb8);
    return rc;
}

static int swizzledCmAddAux(id self, SEL _cmd, CVPixelBufferRef pb, int auxType, NSDictionary *auxMeta,
                            NSDictionary *opts, int64_t parentHandle, int64_t *auxHandleOut)
{
    const double t0 = CFAbsoluteTimeGetCurrent();
    NSMutableDictionary *m = patchCmPhotoEncodeOpts(opts);
    CVPixelBufferRef pb8 = pb ? narrow10BitTo8BitNv12(pb) : nullptr;
    CVPixelBufferRef usePb = pb8 ? pb8 : pb;
    const int rc = gOrigCmAddAux ? gOrigCmAddAux(self, _cmd, usePb, auxType, auxMeta, m, parentHandle, auxHandleOut) : 0;
    camLog("CMPHOTO addAux type=%d rc=%d dt=%.1fms", auxType, rc, (CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    if (pb8) CFRelease(pb8);
    return rc;
}

static int swizzledCmAddMeta(id self, SEL _cmd, NSDictionary *meta, int64_t parentHandle)
{
    const int rc = gOrigCmAddMeta ? gOrigCmAddMeta(self, _cmd, meta, parentHandle) : 0;
    if (rc != 0) camLog("CMPHOTO addMetadata FAIL h=%lld rc=%d", static_cast<long long>(parentHandle), rc);
    return rc;
}

static int swizzledCmClose(id self, SEL _cmd)
{
    const int rc = gOrigCmClose ? gOrigCmClose(self, _cmd) : 0;
    if (rc != 0) camLog("CMPHOTO closeContainer FAIL rc=%d", rc);
    return rc;
}

static int swizzledCmCloseOut(id self, SEL _cmd, IOSurfaceRef *surfOut)
{
    const double t0 = CFAbsoluteTimeGetCurrent();
    const int rc = gOrigCmCloseOut ? gOrigCmCloseOut(self, _cmd, surfOut) : 0;
    const uint64_t sz = ((uint64_t (*)(id, SEL))objc_msgSend)(self, sel_registerName("containerSize"));
    camLog("PHOTO-ENC rc=%d size=%lluB close=%.1fms", rc, static_cast<unsigned long long>(sz),
           (CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    return rc;
}

static void installCmPhotoSoftEncHooks()
{
    dlopen("/System/Library/PrivateFrameworks/CMPhoto.framework/CMPhoto", RTLD_LAZY | RTLD_GLOBAL);
    Class cls = objc_getClass("BWCMPhotoEncoderManager");
    if (!cls) return;
    int n = 0;
    if (Method m = class_getInstanceMethod(cls, sel_registerName("openContainerWithOptions:settingsID:"))) {
        gOrigCmOpenCont = reinterpret_cast<CmOpenContImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmOpenCont))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("addMainImage:metadata:options:imageHandleOut:"))) {
        gOrigCmAddMain = reinterpret_cast<CmAddMainImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmAddMain))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("addThumbnailImage:options:parentImageHandle:"))) {
        gOrigCmAddThumb = reinterpret_cast<CmAddThumbImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmAddThumb))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("addAuxImage:type:auxImageMetadata:options:parentImageHandle:auxImageHandleOut:"))) {
        gOrigCmAddAux = reinterpret_cast<CmAddAuxImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmAddAux))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("addMetadata:parentImageHandle:"))) {
        gOrigCmAddMeta = reinterpret_cast<CmAddMetaImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmAddMeta))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("closeContainer"))) {
        gOrigCmClose = reinterpret_cast<CmCloseImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmClose))); n++;
    }
    if (Method m = class_getInstanceMethod(cls, sel_registerName("closeContainerAndCopySurfaceOut:"))) {
        gOrigCmCloseOut = reinterpret_cast<CmCloseOutImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledCmCloseOut))); n++;
    }
    camLog("Installed CMPhoto software HEIC/JPEG hooks (%d/7)", n);
}

static void installBwGraphDiagHook()
{
    if (Class cls = objc_getClass("BWNodeConnection")) {
        if (Method m = class_getInstanceMethod(cls, sel_registerName("resolveCommonBufferFormat"))) {
            if (!gOrigResolveConn) gOrigResolveConn = reinterpret_cast<ResolveConnImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledResolveCommonBufferFormat)));
        }
    }
    if (Class sCls = objc_getClass("BWMultiStreamCameraSourceNode")) {
        if (Method mb = class_getInstanceMethod(sCls, sel_registerName("_bringStreamUpToDate"))) {
            if (!gOrigBringUp) gOrigBringUp = reinterpret_cast<BringUpImp>(method_setImplementation(mb, reinterpret_cast<IMP>(swizzledBringStreamUpToDate)));
        }
    }
    if (Class bNode = objc_getClass("BWNode")) {
        if (Method m = class_getInstanceMethod(bNode, sel_registerName("handleNodeError:forInput:"))) {
            gOrigNodeErr = reinterpret_cast<NodeErrImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledNodeErr)));
        }
    }
    if (Class pCls = objc_getClass("BWPhotonicEngineNode")) {
        /* Bypass closed-source Apple H15 NRF shader compilation on prepareForCurrentConfigurationToBecomeLive
         * & prewarm using BWNode's base-class lifecycle methods so BWGraph starts in <10ms with 0 sig=5 timeouts. */
        if (Class bNode = objc_getClass("BWNode")) {
            if (Method bm = class_getInstanceMethod(bNode, sel_registerName("prepareForCurrentConfigurationToBecomeLive"))) {
                if (Method pm = class_getInstanceMethod(pCls, sel_registerName("prepareForCurrentConfigurationToBecomeLive"))) {
                    method_setImplementation(pm, method_getImplementation(bm));
                }
            }
            if (Method bm = class_getInstanceMethod(bNode, sel_registerName("handleStillImagePrewarmWithSettings:forInput:"))) {
                if (Method pm = class_getInstanceMethod(pCls, sel_registerName("handleStillImagePrewarmWithSettings:forInput:"))) {
                    method_setImplementation(pm, method_getImplementation(bm));
                }
            }
            if (Method bm = class_getInstanceMethod(bNode, sel_registerName("didReachEndOfDataForInput:"))) {
                if (Method pm = class_getInstanceMethod(pCls, sel_registerName("didReachEndOfDataForInput:"))) {
                    method_setImplementation(pm, method_getImplementation(bm));
                }
            }
        }
        if (Method m = class_getInstanceMethod(pCls, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigPhotRender = reinterpret_cast<NodeRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledPhotRender)));
        }
    }
    if (Class mCls = objc_getClass("BWMeteorHeadroomNode")) {
        if (Class bNode = objc_getClass("BWNode")) {
            for (const char *selName : { "prepareForCurrentConfigurationToBecomeLive",
                                         "handleStillImagePrewarmWithSettings:forInput:",
                                         "didReachEndOfDataForInput:" }) {
                if (Method bm = class_getInstanceMethod(bNode, sel_registerName(selName))) {
                    if (Method mm = class_getInstanceMethod(mCls, sel_registerName(selName))) {
                        method_setImplementation(mm, method_getImplementation(bm));
                    }
                }
            }
        }
        if (Method m = class_getInstanceMethod(mCls, sel_registerName("renderSampleBuffer:forInput:"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(swizzledMeteorRender));
        }
    }
    if (Class iCls = objc_getClass("BWInferenceNode")) {
        if (Class bNode = objc_getClass("BWNode")) {
            if (Method bm = class_getInstanceMethod(bNode, sel_registerName("handleStillImagePrewarmWithSettings:forInput:"))) {
                if (Method im = class_getInstanceMethod(iCls, sel_registerName("handleStillImagePrewarmWithSettings:forInput:"))) {
                    method_setImplementation(im, method_getImplementation(bm));
                }
            }
        }
        if (Method m = class_getInstanceMethod(iCls, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigInfRender = reinterpret_cast<NodeRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledInfRender)));
        }
    }
    if (Class scCls = objc_getClass("BWStillImageScalerNode")) {
        if (Method m = class_getInstanceMethod(scCls, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigStillScRender = reinterpret_cast<NodeRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledStillScRender)));
        }
    }
    if (Class kCls = objc_getClass("BWStillImageSampleBufferSinkNode")) {
        if (Method m = class_getInstanceMethod(kCls, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigSinkRender = reinterpret_cast<NodeRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSinkRender)));
        }
        if (Method m = class_getInstanceMethod(kCls, sel_registerName("handleNodeError:forInput:"))) {
            gOrigSinkErr = reinterpret_cast<NodeErrImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSinkErr)));
        }
    }
    camLog("Installed StillImage PhotonicEngine+Meteor+Inference passthrough + error hooks");
}

/* ---- M4 Video Compression & QuickTime Movie File Sink Hooks (SM8650 Iris33 VPU3.3 H.264 HW Encoder) ---- */
using VidCompInitImp   = id (*)(id, SEL, NSDictionary *, BOOL, BOOL, float, BOOL, int);
using VidCompRenderImp = void (*)(id, SEL, CMSampleBufferRef, id);
using MoviePrepImp     = void (*)(id, SEL);
using MovieRenderImp   = void (*)(id, SEL, CMSampleBufferRef, id);
using MovieEndImp      = void (*)(id, SEL, id);

static VidCompInitImp   gOrigVidCompInit   = nullptr;
static VidCompRenderImp gOrigVidCompRender = nullptr;
static MoviePrepImp     gOrigMoviePrep     = nullptr;
static MovieRenderImp   gOrigMovieRender   = nullptr;
static MovieEndImp      gOrigMovieEnd      = nullptr;

static id swizzledVidCompInit(id self, SEL _cmd, NSDictionary *settings, BOOL overCap, BOOL stereo,
                              float maxFps, BOOL delayedClean, int maxLossy)
{
    NSDictionary *useSettings = settings;
    if ([settings isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *ms = [settings mutableCopy];
        for (NSString *k in [ms allKeys]) {
            id v = ms[k];
            if ([v isKindOfClass:[NSString class]] &&
                ([((NSString *)v) isEqualToString:@"hvc1"] || [((NSString *)v) isEqualToString:@"hev1"])) {
                ms[k] = @"avc1";
            }
        }
        useSettings = ms;
    }
    id ret = gOrigVidCompInit(self, _cmd, useSettings, overCap, stereo, maxFps, delayedClean, maxLossy);
    static uint32_t sVcInit = 0u;
    if (++sVcInit <= 6u) {
        NSString *codec = [useSettings isKindOfClass:[NSDictionary class]] ? useSettings[@"AVVideoCodecKey"] : nil;
        NSDictionary *cp = [useSettings isKindOfClass:[NSDictionary class]] ? useSettings[@"AVVideoCompressionPropertiesKey"] : nil;
        NSString *keysStr = [cp isKindOfClass:[NSDictionary class]] ? [[[cp allKeys] sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","] : @"nil";
        camDbg("VID-COMP init #%u fps=%.0f codec=%s keys=[%s]",
               sVcInit, maxFps, codec ? codec.UTF8String : "nil", keysStr.UTF8String);
    }
    return ret;
}

static void swizzledVidCompRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id input)
{
    static uint32_t sVcRen = 0u;
    const uint32_t n = ++sVcRen;
    gOrigVidCompRender(self, _cmd, sbuf, input);
    if (n == 1u || n == 15u || n == 60u || n == 150u) {
        CVImageBufferRef img = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : nullptr;
        size_t w = img ? CVPixelBufferGetWidth(img) : 0u;
        size_t h = img ? CVPixelBufferGetHeight(img) : 0u;
        OSType pf = img ? CVPixelBufferGetPixelFormatType(img) : 0u;
        camLog("VID-COMP render #%u %zux%zu fmt=0x%08x", n, w, h, (unsigned)pf);
    }
}

static void swizzledMoviePrep(id self, SEL _cmd)
{
    static uint32_t sPrepN = 0u;
    if (++sPrepN <= 4u) camDbg("QT-MOVIE prepareForLive #%u", sPrepN);
    gOrigMoviePrep(self, _cmd);
}

static void swizzledMovieRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id input)
{
    static uint32_t sMovN = 0u;
    const uint32_t n = ++sMovN;
    if (n <= 3u || n == 30u || n == 90u || n == 180u) {
        CMFormatDescriptionRef fd = sbuf ? CMSampleBufferGetFormatDescription(sbuf) : nullptr;
        FourCharCode mt = fd ? CMFormatDescriptionGetMediaType(fd) : 0u;
        FourCharCode st = fd ? CMFormatDescriptionGetMediaSubType(fd) : 0u;
        camLog("QT-MOVIE render #%u media=0x%08x sub=0x%08x len=%zu",
               n, (unsigned)mt, (unsigned)st, sbuf ? CMSampleBufferGetTotalSampleSize(sbuf) : 0u);
    }
    gOrigMovieRender(self, _cmd, sbuf, input);
}

static void swizzledMovieEnd(id self, SEL _cmd, id input)
{
    static uint32_t sEndN = 0u;
    if (++sEndN <= 6u) {
        camDbg("QT-MOVIE didReachEndOfData #%u -> scheduling DCIM_CHECK", sEndN);
        scheduleDcimCheck();
    }
    gOrigMovieEnd(self, _cmd, input);
}

using VidCompLiveImp   = void (*)(id, SEL, int64_t, id, id);
using FCoordStartImp   = int (*)(id, SEL, id, id, float, CMTime, CMTime);
using FCoordStopImp    = void (*)(id, SEL, int, BOOL);
using FCoordCancelImp  = void (*)(id, SEL, id);
using FCoordTermImp    = void (*)(id, SEL, int64_t);
using FCoordRenderImp  = void (*)(id, SEL, CMSampleBufferRef, id);
using FCoordDropImp    = void (*)(id, SEL, id, id);
using SessStartedImp   = void (*)(id, SEL, id, id, int, CMTime);
using SessStoppedImp   = void (*)(id, SEL, id, int, id, int, id, id, id, BOOL);
using AudioPrepRecImp  = void (*)(id, SEL, int, int64_t, BOOL, void (^)(CMTime, int64_t));
using VisRenderImp     = void (*)(id, SEL, CMSampleBufferRef, id);

static VidCompLiveImp   gOrigVidCompLive   = nullptr;
static FCoordStartImp   gOrigFCoordStart   = nullptr;
static FCoordStopImp    gOrigFCoordStop    = nullptr;
static FCoordCancelImp  gOrigFCoordCancel  = nullptr;
static FCoordTermImp    gOrigFCoordTerm    = nullptr;
static FCoordRenderImp  gOrigFCoordRender  = nullptr;
static FCoordDropImp    gOrigFCoordDrop    = nullptr;
static SessStartedImp   gOrigSessStarted   = nullptr;
static SessStoppedImp   gOrigSessStopped   = nullptr;
static AudioPrepRecImp  gOrigAudioPrepRec  = nullptr;
static VisRenderImp     gOrigVisRender     = nullptr;
static uint32_t         gFCoordPostRecLog  = 0u;
static CMTime           gLastVisPts        = kCMTimeInvalid;

static void swizzledVidCompLive(id self, SEL _cmd, int64_t cfgId, id fmt, id inp)
{
    static uint32_t sN = 0u;
    if (++sN <= 6u) {
        NSString *d = fmt ? [[fmt description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] : @"nil";
        camDbg("VID-COMP live #%u cfg=%lld fmt=%.120s", sN, (long long)cfgId, d.UTF8String);
    }
    if (gOrigVidCompLive) gOrigVidCompLive(self, _cmd, cfgId, fmt, inp);
}

static int swizzledFCoordStart(id self, SEL _cmd, id settings, id vidSettings, float maxFps, CMTime stopPts, CMTime startPts)
{
    gFCoordRecActive.store(true, std::memory_order_release);
    gFCoordPostRecLog = 0u;
    gLastVisPts = kCMTimeInvalid;
    int rc = gOrigFCoordStart ? gOrigFCoordStart(self, _cmd, settings, vidSettings, maxFps, stopPts, startPts) : 0;
    NSString *vd = [vidSettings isKindOfClass:[NSDictionary class]]
                       ? [[vidSettings description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "]
                       : @"nil";
    camLog("FCOORD startRec rc=%d fps=%.0f startPts=%.3f(v=%u) stopPts=%.3f(v=%u) vid=%.100s",
           rc, maxFps,
           CMTIME_IS_NUMERIC(startPts) ? CMTimeGetSeconds(startPts) : -1.0, (unsigned)startPts.flags,
           CMTIME_IS_NUMERIC(stopPts) ? CMTimeGetSeconds(stopPts) : -1.0, (unsigned)stopPts.flags,
           vd.UTF8String);
    return rc;
}

static void swizzledFCoordStop(id self, SEL _cmd, int errCode, BOOL waitFlag)
{
    gFCoordRecActive.store(false, std::memory_order_release);
    gLastVisPts = kCMTimeInvalid;
    camLog("FCOORD stopRec err=%d wait=%d", errCode, waitFlag ? 1 : 0);
    if (gOrigFCoordStop) gOrigFCoordStop(self, _cmd, errCode, waitFlag);
    scheduleDcimCheck();
}

static void swizzledAudioPrepRec(id self, SEL _cmd, int ori, int64_t sid, BOOL noInt,
                                 void (^completion)(CMTime, int64_t))
{
    camLog("AUDIO-PREP start ori=%d sid=%lld noInt=%d cb=%p", ori, (long long)sid, noInt ? 1 : 0, (void *)completion);
    void (^copiedCb)(CMTime, int64_t) = completion ? [completion copy] : nil;
    __block int32_t fired = 0;
    void (^wrapped)(CMTime, int64_t) = ^(CMTime pts, int64_t csid) {
        camLog("AUDIO-PREP origCb rawPts=%.3f(v=%u) sid=%lld",
               CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0, (unsigned)pts.flags, (long long)csid);
        if (__sync_bool_compare_and_swap(&fired, 0, 1) && copiedCb) {
            copiedCb(kCMTimeZero, csid);
        }
    };
    if (gOrigAudioPrepRec) {
        gOrigAudioPrepRec(self, _cmd, ori, sid, noInt, wrapped);
    }
    if (copiedCb) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 80LL * NSEC_PER_MSEC),
                       dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (__sync_bool_compare_and_swap(&fired, 0, 1)) {
                camLog("AUDIO-PREP fallback fire kCMTimeZero sid=%lld", (long long)sid);
                copiedCb(kCMTimeZero, sid);
            }
        });
    }
}

static void swizzledFCoordCancel(id self, SEL _cmd, id settings)
{
    camLog("FCOORD cancelStartRec settings=%p", (__bridge void *)settings);
    if (gOrigFCoordCancel) gOrigFCoordCancel(self, _cmd, settings);
}

static void swizzledFCoordTerm(id self, SEL _cmd, int64_t sid)
{
    camLog("FCOORD recTerminated sid=%lld", (long long)sid);
    if (gOrigFCoordTerm) gOrigFCoordTerm(self, _cmd, sid);
}

/* Align CoreAudio/HoujiMic audio PTS onto the exact video PTS timeline arriving at
 * BWFileCoordinatorNode (after BWSynchronizerNode) using a locked integer-sample offset so
 * BWFileCoordinatorNode matches Video and Audio PTS on the first frame without drift/jitter. */
static bool   gHaveVidPts      = false;
static double gLastVidPtsSec   = 0.0;
static double gLastVidHostSec  = 0.0;
static bool   gAudOffsetLocked = false;
static double gAudOffsetSec    = 0.0;

static void swizzledFCoordRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    static uint32_t sVidN = 0u, sAudN = 0u, sOthN = 0u;
    CMFormatDescriptionRef fd = sbuf ? CMSampleBufferGetFormatDescription(sbuf) : nullptr;
    FourCharCode mt = fd ? CMFormatDescriptionGetMediaType(fd) : 0u;
    CMTime pts = sbuf ? CMSampleBufferGetPresentationTimeStamp(sbuf) : kCMTimeInvalid;
    CMSampleBufferRef useBuf = sbuf;
    CMSampleBufferRef ownedBuf = nullptr;

    if (mt == kCMMediaType_Video) {
        const double hostSec = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
        if (CMTIME_IS_NUMERIC(pts)) {
            gLastVidPtsSec  = CMTimeGetSeconds(pts);
            gLastVidHostSec = hostSec;
            gHaveVidPts     = true;
        }
        if (++sVidN <= 3u || sVidN == 60u) {
            CVImageBufferRef img = CMSampleBufferGetImageBuffer(sbuf);
            camLog("FCOORD render VID #%u %zux%zu pts=%.3f host=%.3f", sVidN,
                   img ? CVPixelBufferGetWidth(img) : 0u, img ? CVPixelBufferGetHeight(img) : 0u,
                   CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0, hostSec);
        }
    } else if (mt == kCMMediaType_Audio) {
        const uint32_t an = ++sAudN;
        if (sbuf && CMTIME_IS_NUMERIC(pts) && pts.timescale > 0 && gHaveVidPts) {
            const double audSec    = CMTimeGetSeconds(pts);
            const double hostSec   = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
            const double targetSec = gLastVidPtsSec + (hostSec - gLastVidHostSec);
            if (!gAudOffsetLocked || fabs((audSec + gAudOffsetSec) - targetSec) > 1.5) {
                const double diff = targetSec - audSec;
                gAudOffsetSec = (fabs(diff) > 0.25) ? diff : 0.0;
                gAudOffsetLocked = true;
                camLog("FCOORD align AUD offset=%+.3fs (aud=%.3f targetVid=%.3f host=%.3f ts=%d)",
                       gAudOffsetSec, audSec, targetSec, hostSec, (int)pts.timescale);
            }
            if (fabs(gAudOffsetSec) > 0.25) {
                CMItemCount nTiming = 0;
                if (CMSampleBufferGetSampleTimingInfoArray(sbuf, 0, nullptr, &nTiming) == noErr &&
                    nTiming > 0 && nTiming <= 8) {
                    CMSampleTimingInfo ti[8];
                    if (CMSampleBufferGetSampleTimingInfoArray(sbuf, nTiming, ti, &nTiming) == noErr) {
                        for (CMItemCount i = 0; i < nTiming; ++i) {
                            const int32_t ts = ti[i].presentationTimeStamp.timescale > 0
                                                   ? ti[i].presentationTimeStamp.timescale
                                                   : pts.timescale;
                            const CMTime off = CMTimeMake((int64_t)llround(gAudOffsetSec * (double)ts), ts);
                            ti[i].presentationTimeStamp = CMTimeAdd(ti[i].presentationTimeStamp, off);
                            if (CMTIME_IS_NUMERIC(ti[i].decodeTimeStamp)) {
                                const int32_t dts = ti[i].decodeTimeStamp.timescale > 0
                                                        ? ti[i].decodeTimeStamp.timescale : ts;
                                const CMTime doff = CMTimeMake((int64_t)llround(gAudOffsetSec * (double)dts), dts);
                                ti[i].decodeTimeStamp = CMTimeAdd(ti[i].decodeTimeStamp, doff);
                            }
                        }
                        if (CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sbuf, nTiming, ti, &ownedBuf) == noErr && ownedBuf) {
                            useBuf = ownedBuf;
                        }
                    }
                }
            }
        }
        if (an <= 3u || an == 60u) {
            CMTime newPts = useBuf ? CMSampleBufferGetPresentationTimeStamp(useBuf) : kCMTimeInvalid;
            camLog("FCOORD render AUD #%u raw=%.3f -> aligned=%.3f",
                   an, CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0,
                   CMTIME_IS_NUMERIC(newPts) ? CMTimeGetSeconds(newPts) : -1.0);
        }
    } else {
        if (++sOthN <= 3u) {
            camLog("FCOORD render OTH #%u mt=0x%08x pts=%.3f", sOthN, (unsigned)mt,
                   CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0);
        }
    }
    if (gOrigFCoordRender) gOrigFCoordRender(self, _cmd, useBuf, inp);
    if (gFCoordRecActive.load(std::memory_order_acquire) && ++gFCoordPostRecLog <= 6u) {
        int recSt = -1, seenAud = -1;
        CMTime firstAud = kCMTimeInvalid;
        if (Ivar iv = class_getInstanceVariable([self class], "_recordingState")) {
            recSt = *reinterpret_cast<const int *>(reinterpret_cast<const uint8_t *>((__bridge const void *)self) + ivar_getOffset(iv));
        }
        if (Ivar iv = class_getInstanceVariable([self class], "_haveSeenAudioWhenStarting")) {
            seenAud = *reinterpret_cast<const uint8_t *>(reinterpret_cast<const uint8_t *>((__bridge const void *)self) + ivar_getOffset(iv));
        }
        if (Ivar iv = class_getInstanceVariable([self class], "_firstAudioPTSReadyForRecording")) {
            firstAud = *reinterpret_cast<const CMTime *>(reinterpret_cast<const uint8_t *>((__bridge const void *)self) + ivar_getOffset(iv));
        }
        CMTime curPts = useBuf ? CMSampleBufferGetPresentationTimeStamp(useBuf) : kCMTimeInvalid;
        camLog("FCOORD postRec #%u mt=0x%08x pts=%.3f st=%d seenAud=%d firstAud=%.3f(v=%u)",
               gFCoordPostRecLog, (unsigned)mt,
               CMTIME_IS_NUMERIC(curPts) ? CMTimeGetSeconds(curPts) : -1.0,
               recSt, seenAud,
               CMTIME_IS_NUMERIC(firstAud) ? CMTimeGetSeconds(firstAud) : -1.0, (unsigned)firstAud.flags);
    }
    if (ownedBuf) CFRelease(ownedBuf);
}

static void swizzledFCoordDrop(id self, SEL _cmd, id drop, id inp)
{
    static uint32_t sDropN = 0u;
    if (++sDropN <= 5u) {
        NSString *d = drop ? [[drop description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] : @"nil";
        camLog("FCOORD dropped #%u %.100s", sDropN, d.UTF8String);
    }
    if (gOrigFCoordDrop) gOrigFCoordDrop(self, _cmd, drop, inp);
}

/* Clean-room BWVISNode NEON/vImage bypass: Apple's closed-source H15 FigVideoImageStabilizer
 * processorController cannot run on SM8650 and silently drops overscan video frames (2464x1540).
 * Forward marker buffers (start/stop/flush) natively, and center-crop/scale real video frames
 * directly into BWVISNode's 64B-aligned 1080p 420v output pool for SM8650 Iris33 HW H.264 encoding. */
static void swizzledVisRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    if (!sbuf) return;
    CVPixelBufferRef srcPb = CMSampleBufferGetImageBuffer(sbuf);
    if (!srcPb) {
        if (gOrigVisRender) gOrigVisRender(self, _cmd, sbuf, inp);
        return;
    }

    id out = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
    if (!out) {
        if (gOrigVisRender) gOrigVisRender(self, _cmd, sbuf, inp);
        return;
    }

    id pool = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("livePixelBufferPool"));
    if (!pool) {
        id mp = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("primaryMediaProperties"));
        if (mp) pool = ((id (*)(id, SEL))objc_msgSend)(mp, sel_registerName("livePixelBufferPool"));
    }

    CVPixelBufferRef dstPb = pool
        ? ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer"))
        : nullptr;
    if (!dstPb) {
        int32_t ow = 1920, oh = 1080;
        if (Ivar iv = class_getInstanceVariable([self class], "_outputDimensions")) {
            const int32_t *dims = reinterpret_cast<const int32_t *>(
                reinterpret_cast<const uint8_t *>((__bridge const void *)self) + ivar_getOffset(iv));
            if (dims[0] >= 128 && dims[1] >= 128) { ow = dims[0]; oh = dims[1]; }
        }
        const int32_t extBot = ((oh + 15) & ~15) - oh;
        NSDictionary *attrs = @{
            (NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @64,
            (NSString *)kCVPixelBufferExtendedPixelsBottomKey: @(extBot),
        };
        CVPixelBufferCreate(kCFAllocatorDefault, static_cast<size_t>(ow), static_cast<size_t>(oh),
                            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attrs, &dstPb);
    }
    if (!dstPb) return;

    const uint32_t sW = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPb));
    const uint32_t sH = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPb));
    const uint32_t dW = static_cast<uint32_t>(CVPixelBufferGetWidth(dstPb));
    const uint32_t dH = static_cast<uint32_t>(CVPixelBufferGetHeight(dstPb));
    const OSType sFmt = CVPixelBufferGetPixelFormatType(srcPb);
    const OSType dFmt = CVPixelBufferGetPixelFormatType(dstPb);

    /* Apply CMCapture per-frame FinalCropRect so smooth zoom-in/zoom-out ramps & VIS overscan crop
     * are baked into the 1080p encoded MP4 frames identically to live viewfinder preview! */
    static NSString *sVisMetaKey = nil;
    static NSString *sVisFcrKey  = nil;
    static dispatch_once_t sVisKeysOnce;
    dispatch_once(&sVisKeysOnce, ^{
        sVisMetaKey = symStr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", @"MetadataDictionary");
        sVisFcrKey  = symStr("kFigCaptureSampleBufferMetadata_FinalCropRect", @"FinalCropRect");
    });
    CGRect fcr = CGRectMake(0.0, 0.0, 1.0, 1.0);
    bool hasFcr = false;
    CFDictionaryRef srcMeta = static_cast<CFDictionaryRef>(
        CMGetAttachment(sbuf, (__bridge CFStringRef)sVisMetaKey, nullptr));
    CFTypeRef fcrObj = nullptr;
    if (srcMeta && CFGetTypeID(srcMeta) == CFDictionaryGetTypeID()) {
        fcrObj = CFDictionaryGetValue(srcMeta, (__bridge CFStringRef)sVisFcrKey);
        if (!fcrObj) fcrObj = CFDictionaryGetValue(srcMeta, CFSTR("FinalCropRect"));
    }
    if (!fcrObj) {
        fcrObj = CMGetAttachment(sbuf, (__bridge CFStringRef)sVisFcrKey, nullptr);
    }
    if (fcrObj && CFGetTypeID(fcrObj) == CFDictionaryGetTypeID()) {
        CGRect parsed = CGRectNull;
        if (CGRectMakeWithDictionaryRepresentation(static_cast<CFDictionaryRef>(fcrObj), &parsed) &&
            !CGRectIsNull(parsed) && !CGRectIsEmpty(parsed) &&
            std::isfinite(parsed.origin.x) && std::isfinite(parsed.origin.y) &&
            std::isfinite(parsed.size.width) && std::isfinite(parsed.size.height) &&
            parsed.size.width > 0.02 && parsed.size.width <= 1.001 &&
            parsed.size.height > 0.02 && parsed.size.height <= 1.001) {
            fcr = parsed;
            hasFcr = true;
        }
    }
    const double fx = fmin(fmax(fcr.origin.x, 0.0), 0.96);
    const double fy = fmin(fmax(fcr.origin.y, 0.0), 0.96);
    const double fw = fmin(fmax(fcr.size.width, 0.04), 1.0 - fx);
    const double fh = fmin(fmax(fcr.size.height, 0.04), 1.0 - fy);
    const double rx = fx * static_cast<double>(sW);
    const double ry = fy * static_cast<double>(sH);
    const double rw = fw * static_cast<double>(sW);
    const double rh = fh * static_cast<double>(sH);
    const double dAsp = (dH > 0u) ? (static_cast<double>(dW) / static_cast<double>(dH)) : (16.0 / 9.0);
    const double rAsp = (rh > 1e-3) ? (rw / rh) : dAsp;
    double cropW = rw;
    double cropH = rh;
    if (rAsp > dAsp + 1e-4) cropW = cropH * dAsp;
    else if (dAsp > rAsp + 1e-4) cropH = cropW / dAsp;
    const double cx = fmin(fmax(rx + 0.5 * (rw - cropW), 0.0), static_cast<double>(sW) - cropW);
    const double cy = fmin(fmax(ry + 0.5 * (rh - cropH), 0.0), static_cast<double>(sH) - cropH);
    const CGRect srcRect = CGRectMake(cx, cy, cropW, cropH);
    const CGRect dstRect = CGRectMake(0.0, 0.0, static_cast<double>(dW), static_cast<double>(dH));
    houjiM2mTransform(nil, nullptr, srcPb, srcRect, dstPb, dstRect, 0u, true);

    if (sFmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
        dFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
        CVPixelBufferGetPlaneCount(dstPb) >= 2u) {
        static uint8_t sLutY[256], sLutC[256];
        static dispatch_once_t sOnce;
        dispatch_once(&sOnce, ^{
            for (int i = 0; i < 256; ++i) {
                sLutY[i] = static_cast<uint8_t>(16 + (i * 219 + 127) / 255);
                sLutC[i] = static_cast<uint8_t>(16 + (i * 224 + 127) / 255);
            }
        });
        CVPixelBufferLockBaseAddress(dstPb, 0);
        vImage_Buffer vbY = {
            CVPixelBufferGetBaseAddressOfPlane(dstPb, 0),
            CVPixelBufferGetHeightOfPlane(dstPb, 0),
            CVPixelBufferGetWidthOfPlane(dstPb, 0),
            CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0)
        };
        vImage_Buffer vbC = {
            CVPixelBufferGetBaseAddressOfPlane(dstPb, 1),
            CVPixelBufferGetHeightOfPlane(dstPb, 1),
            CVPixelBufferGetWidthOfPlane(dstPb, 1) * 2u,
            CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1)
        };
        vImageTableLookUp_Planar8(&vbY, &vbY, sLutY, kvImageNoFlags);
        vImageTableLookUp_Planar8(&vbC, &vbC, sLutC, kvImageNoFlags);
        CVPixelBufferUnlockBaseAddress(dstPb, 0);
    }

    if (CFTypeRef att = CVBufferCopyAttachment(dstPb, kCVImageBufferYCbCrMatrixKey, nullptr)) {
        CFRelease(att);
    } else {
        CVBufferSetAttachment(dstPb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(dstPb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(dstPb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    }

    CMSampleTimingInfo ti = kCMTimingInfoInvalid;
    if (CMSampleBufferGetSampleTimingInfo(sbuf, 0, &ti) != noErr) {
        ti.duration = CMSampleBufferGetDuration(sbuf);
        ti.presentationTimeStamp = CMSampleBufferGetPresentationTimeStamp(sbuf);
        ti.decodeTimeStamp = CMSampleBufferGetDecodeTimeStamp(sbuf);
    }
    if (CMTIME_IS_NUMERIC(ti.presentationTimeStamp)) {
        if (CMTIME_IS_NUMERIC(gLastVisPts) && CMTimeCompare(ti.presentationTimeStamp, gLastVisPts) <= 0) {
            CVPixelBufferRelease(dstPb);
            return;
        }
        gLastVisPts = ti.presentationTimeStamp;
    }

    CMVideoFormatDescriptionRef fdesc = nullptr;
    CMSampleBufferRef outSbuf = nullptr;
    if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, dstPb, &fdesc) == noErr && fdesc) {
        if (CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, dstPb, fdesc, &ti, &outSbuf) == noErr && outSbuf) {
            CMPropagateAttachments(sbuf, outSbuf);
            if (hasFcr && srcMeta && CFGetTypeID(srcMeta) == CFDictionaryGetTypeID()) {
                NSMutableDictionary *outMeta = [(__bridge NSDictionary *)srcMeta mutableCopy];
                CFDictionaryRef fullRect = CGRectCreateDictionaryRepresentation(CGRectMake(0.0, 0.0, 1.0, 1.0));
                if (fullRect) {
                    outMeta[sVisFcrKey] = (__bridge id)fullRect;
                    CFRelease(fullRect);
                }
                CMSetAttachment(outSbuf, (__bridge CFStringRef)sVisMetaKey,
                                (__bridge CFDictionaryRef)outMeta, kCMAttachmentMode_ShouldPropagate);
            }
            static uint32_t sVisN = 0u;
            static uint32_t sVisFcrLogs = 0u;
            static double   sVisLastW = -1.0;
            const uint32_t vn = ++sVisN;
            const bool fcrChanged = (sVisLastW < 0.0 || fabs(fw - sVisLastW) >= 0.06);
            if (vn == 1u || vn == 30u || (fcrChanged && ++sVisFcrLogs <= 8u)) {
                sVisLastW = fw;
                camLog("VIS-BYPASS #%u %ux%u->%ux%u fcr=%d(%.3f,%.3f,%.3f,%.3f) src=(%.0f,%.0f,%.0f,%.0f) pts=%.3f",
                       vn, sW, sH, dW, dH, hasFcr ? 1 : 0, fx, fy, fw, fh, cx, cy, cropW, cropH,
                       CMTIME_IS_NUMERIC(ti.presentationTimeStamp) ? CMTimeGetSeconds(ti.presentationTimeStamp) : -1.0);
            }
            ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), outSbuf);
            CFRelease(outSbuf);
        }
        CFRelease(fdesc);
    }
    CVPixelBufferRelease(dstPb);
}

static void swizzledSessStarted(id self, SEL _cmd, id writer, id settings, int idx, CMTime startPts)
{
    int64_t sid = (settings && [settings respondsToSelector:sel_registerName("settingsID")])
                      ? ((int64_t (*)(id, SEL))objc_msgSend)(settings, sel_registerName("settingsID"))
                      : -1;
    camLog("SESS startedRec idx=%d sid=%lld pts=%.3f(v=%u)", idx, (long long)sid,
           CMTIME_IS_NUMERIC(startPts) ? CMTimeGetSeconds(startPts) : -1.0, (unsigned)startPts.flags);
    if (gOrigSessStarted) gOrigSessStarted(self, _cmd, writer, settings, idx, startPts);
}

static void swizzledSessStopped(id self, SEL _cmd, id writer, int idx, id settings, int err,
                                id thumb, id irisInfo, id sidecar, BOOL ok)
{
    camLog("SESS stoppedRec idx=%d err=%d ok=%d", idx, err, ok ? 1 : 0);
    if (gOrigSessStopped) gOrigSessStopped(self, _cmd, writer, idx, settings, err, thumb, irisInfo, sidecar, ok);
    scheduleDcimCheck();
}

static void installVideoEncoderHooks()
{
    dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY);
    int nh = 0;
    if (Class vc = objc_getClass("BWVideoCompressorNode")) {
        SEL s1 = sel_registerName("initWithCompressionSettings:overCaptureEnabled:stereoVideoCompressionEnabled:maxVideoFrameRate:delayedCompressorCleanupEnabled:maxLossyCompressionLevel:");
        if (Method m = class_getInstanceMethod(vc, s1)) {
            gOrigVidCompInit = reinterpret_cast<VidCompInitImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledVidCompInit)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(vc, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigVidCompRender = reinterpret_cast<VidCompRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledVidCompRender)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(vc, sel_registerName("configurationWithID:updatedFormat:didBecomeLiveForInput:"))) {
            gOrigVidCompLive = reinterpret_cast<VidCompLiveImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledVidCompLive)));
            nh++;
        }
    }
    if (Class mf = objc_getClass("BWQuickTimeMovieFileSinkNode")) {
        if (Method m = class_getInstanceMethod(mf, sel_registerName("prepareForCurrentConfigurationToBecomeLive"))) {
            gOrigMoviePrep = reinterpret_cast<MoviePrepImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledMoviePrep)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(mf, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigMovieRender = reinterpret_cast<MovieRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledMovieRender)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(mf, sel_registerName("didReachEndOfDataForInput:"))) {
            gOrigMovieEnd = reinterpret_cast<MovieEndImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledMovieEnd)));
            nh++;
        }
    }
    if (Class fc = objc_getClass("BWFileCoordinatorNode")) {
        if (Method m = class_getInstanceMethod(fc, sel_registerName("startRecordingWithSettings:videoSettings:maxFrameRate:stopAtPTS:startAfterPTS:"))) {
            gOrigFCoordStart = reinterpret_cast<FCoordStartImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordStart)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(fc, sel_registerName("stopRecordingWithErrorCode:setupToAllowWaitingForRecordingToStop:"))) {
            gOrigFCoordStop = reinterpret_cast<FCoordStopImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordStop)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(fc, sel_registerName("cancelStartRecordingWithSettings:"))) {
            gOrigFCoordCancel = reinterpret_cast<FCoordCancelImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordCancel)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(fc, sel_registerName("recordingTerminated:"))) {
            gOrigFCoordTerm = reinterpret_cast<FCoordTermImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordTerm)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(fc, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigFCoordRender = reinterpret_cast<FCoordRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordRender)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(fc, sel_registerName("handleDroppedSample:forInput:"))) {
            gOrigFCoordDrop = reinterpret_cast<FCoordDropImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledFCoordDrop)));
            nh++;
        }
    }
    if (Class cs = objc_getClass("BWFigCaptureSession")) {
        SEL sst = sel_registerName("fileWriter:startedRecordingForSettings:writerPipelineIndex:startPTS:");
        if (Method m = class_getInstanceMethod(cs, sst)) {
            gOrigSessStarted = reinterpret_cast<SessStartedImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSessStarted)));
            nh++;
        }
        SEL ss = sel_registerName("fileWriter:writerPipelineIndex:stoppedRecordingForSettings:withError:thumbnailSurface:irisMovieInfo:debugMetadataSidecarFileURL:recordingSucceeded:");
        if (Method m = class_getInstanceMethod(cs, ss)) {
            gOrigSessStopped = reinterpret_cast<SessStoppedImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSessStopped)));
            nh++;
        }
    }
    if (Class as = objc_getClass("BWAudioSourceNode")) {
        SEL sp = sel_registerName("prepareToStartRecordingWithOrientation:recordingSettingsID:prefersNoInterruptionsByRingtonesAndAlerts:completionHandler:");
        if (Method m = class_getInstanceMethod(as, sp)) {
            gOrigAudioPrepRec = reinterpret_cast<AudioPrepRecImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledAudioPrepRec)));
            nh++;
        }
    }
    if (Class vn = objc_getClass("BWVISNode")) {
        if (Method m = class_getInstanceMethod(vn, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigVisRender = reinterpret_cast<VisRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledVisRender)));
            nh++;
        }
    }
    camLog("Installed M4 VideoCompressor + MovieFileSink + FileCoordinator + AudioPrep + VIS hooks (%d/16)", nh);
}

/* ---- Polish hooks: deterministic zoom-based lens switching, clean Video preview (no SSC gyro jitter),
 *      and zero-green-bar / zero-black-flash preview output sanitization ---- */
using BravoInitImp = void *(*)(void *, SEL, NSDictionary *, id, id, id, BOOL);
using BravoSetFallbacksImp = void (*)(id, SEL, NSArray *);
using BravoRecommendImp = id (*)(id, SEL, id, id, float, BOOL, int, id, id);
using PrevStabRenderImp = void (*)(id, SEL, CMSampleBufferRef, id);
using StitcherPrepImp   = void (*)(id, SEL);
using ImageQueueRenImp  = void (*)(id, SEL, CMSampleBufferRef, id);
using ZoomCmdApplyImp   = void (*)(id, SEL, id, float, float, float, BOOL, int);
using RampTuningImp     = void (*)(id, SEL, float, int, int);
using RampTypeImp       = void (*)(id, SEL, float, int, float, double, int);
using SetZoomImp        = void (*)(id, SEL, float);
using SyncGrpInitImp    = void *(*)(void *, SEL, id, id, BOOL, NSDictionary *, NSDictionary *, int *);
using SetBaseZoomMapImp = void (*)(id, SEL, NSDictionary *);
using SetExifFocalImp   = void (*)(id, SEL, NSDictionary *);

static BravoInitImp         gOrigBravoInit         = nullptr;
static BravoSetFallbacksImp gOrigBravoSetFallbacks = nullptr;
static BravoRecommendImp    gOrigBravoRecommend    = nullptr;
static PrevStabRenderImp    gOrigPrevStabRender    = nullptr;
static StitcherPrepImp      gOrigStitcherPrep      = nullptr;
static ImageQueueRenImp     gOrigImageQueueRen     = nullptr;
static ZoomCmdApplyImp      gOrigZoomCmdApply      = nullptr;
static RampTuningImp        gOrigRampTuning        = nullptr;
static RampTypeImp          gOrigRampType          = nullptr;
static SetZoomImp           gOrigSetZoom           = nullptr;
static SyncGrpInitImp       gOrigSyncGrpInit       = nullptr;
static SetBaseZoomMapImp    gOrigDevSetBaseZoom    = nullptr;
static SetExifFocalImp      gOrigDevSetExifFocal   = nullptr;

static NSDictionary *rewriteHoujiZoomMap(NSDictionary *orig, bool isClientSpace)
{
    if (![orig isKindOfClass:[NSDictionary class]] || orig.count < 2u) return orig;
    NSString *kW  = symStr("kFigCapturePortType_BackFacingCamera",          @"PortTypeBack");
    NSString *kSw = symStr("kFigCapturePortType_BackFacingSuperWideCamera", @"PortTypeBackSuperWide");
    NSString *kT  = symStr("kFigCapturePortType_BackFacingTelephotoCamera", @"PortTypeBackTelephoto");
    const bool hasSw = (orig[kSw] != nil);
    const bool hasW  = (orig[kW]  != nil);
    const bool hasT  = (orig[kT]  != nil);
    if (!hasW && !hasSw && !hasT) return orig;
    NSMutableDictionary *out = [orig mutableCopy];
    if (hasSw) {
        out[kSw] = @(1.0f);
        if (hasW) out[kW] = @(isClientSpace ? (5.0f / 3.0f) : (23.0f / 14.0f));       /* 1.6667 client (0.6x) / 1.6429 optical (23/14) */
        if (hasT) out[kT] = @(isClientSpace ? (16.0f / 3.0f) : (75.0f / 14.0f));      /* 5.3333 client (3.2x) / 5.3571 optical (75/14) */
    } else if (hasW && hasT) {
        out[kW] = @(1.0f);
        out[kT] = @(isClientSpace ? 3.2f : (75.0f / 23.0f));                           /* 3.2 client / 3.2609 optical (75/23) */
    }
    return out;
}

static void *swizzledSyncGrpInit(void *selfRaw, SEL _cmd, id syncGrp, id activeStreams, BOOL readOnly,
                                 NSDictionary *baseZoomOverrides, NSDictionary *clientBaseZooms, int *errOut)
{
    NSDictionary *optMap = rewriteHoujiZoomMap(baseZoomOverrides, false);
    NSDictionary *cliMap = rewriteHoujiZoomMap(clientBaseZooms, true);
    static uint32_t sCalLogs = 0u;
    if ((optMap != baseZoomOverrides || cliMap != clientBaseZooms) && ++sCalLogs <= 3u) {
        camLog("HOUJI-ZOOM-CAL SyncGroup #%u opt=%s cli=%s", sCalLogs,
               [[optMap description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String,
               [[cliMap description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
    }
    return gOrigSyncGrpInit
        ? gOrigSyncGrpInit(selfRaw, _cmd, syncGrp, activeStreams, readOnly, optMap, cliMap, errOut)
        : selfRaw;
}

static void swizzledDevSetBaseZoom(id self, SEL _cmd, NSDictionary *baseMap)
{
    NSDictionary *optMap = rewriteHoujiZoomMap(baseMap, false);
    if (gOrigDevSetBaseZoom) gOrigDevSetBaseZoom(self, _cmd, optMap);
}

static void swizzledDevSetExifFocal(id self, SEL _cmd, NSDictionary *focalMap)
{
    NSDictionary *useMap = focalMap;
    if ([focalMap isKindOfClass:[NSDictionary class]] && focalMap.count >= 2u) {
        /* Map Xiaomi 14 35mm equivalent focal lengths: 0.6x=14mm, 1x=23mm, 2x=46mm, 3.2x=75mm */
        useMap = @{
            @(1.0f):          @(14),
            @(23.0f / 14.0f): @(23),
            @(46.0f / 14.0f): @(46),
            @(75.0f / 14.0f): @(75),
        };
    }
    if (gOrigDevSetExifFocal) gOrigDevSetExifFocal(self, _cmd, useMap);
}

static float fudgedTargetZoom(id dev, float rawZoom)
{
    if (dev && [dev respondsToSelector:sel_registerName("zoomCommandHandler")]) {
        id zch = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("zoomCommandHandler"));
        if (zch && [zch respondsToSelector:sel_registerName("applyFudgeToZoomFactor:")]) {
            return ((float (*)(id, SEL, float))objc_msgSend)(zch, sel_registerName("applyFudgeToZoomFactor:"), rawZoom);
        }
    }
    return rawZoom;
}

static void swizzledRampTuning(id self, SEL _cmd, float targetZoom, int tuning, int cmdId)
{
    const float fz = fudgedTargetZoom(self, targetZoom);
    if (fz >= 0.95f) {
        gZoomTargetFactor.store(fz, std::memory_order_release);
        gZoomRampStartSec.store(CFAbsoluteTimeGetCurrent(), std::memory_order_release);
        gZoomRampActive.store(true, std::memory_order_release);
        requestDualIfePrewarm(camIdForRearZoom(fz), 2.8);
    }
    if (gOrigRampTuning) gOrigRampTuning(self, _cmd, targetZoom, tuning, cmdId);
}

static void swizzledRampType(id self, SEL _cmd, float targetZoom, int rampType, float rate, double duration, int cmdId)
{
    const float fz = fudgedTargetZoom(self, targetZoom);
    if (fz >= 0.95f) {
        gZoomTargetFactor.store(fz, std::memory_order_release);
        gZoomRampStartSec.store(CFAbsoluteTimeGetCurrent(), std::memory_order_release);
        gZoomRampActive.store(true, std::memory_order_release);
        requestDualIfePrewarm(camIdForRearZoom(fz), 2.8);
    }
    if (gOrigRampType) gOrigRampType(self, _cmd, targetZoom, rampType, rate, duration, cmdId);
}

static void swizzledSetZoom(id self, SEL _cmd, float zoomFactor)
{
    gZoomRampActive.store(false, std::memory_order_release);
    if (zoomFactor >= 0.95f) requestDualIfePrewarm(camIdForRearZoom(zoomFactor), 2.5);
    if (gOrigSetZoom) gOrigSetZoom(self, _cmd, zoomFactor);
}

static void swizzledZoomCmdApply(id self, SEL _cmd, id handler, float zoomFactor, float zoomNoFudge,
                                 float targetZoomFactor, BOOL rampComplete, int rampCmdId)
{
    /* Query [handler requestedZoomFactor] (jumps to destination zoom e.g. 5.36 or 1.00 at t=0ms of ramp!) */
    if (rampComplete) {
        gZoomRampActive.store(false, std::memory_order_release);
    } else if (handler && [handler respondsToSelector:sel_registerName("requestedZoomFactor")]) {
        const float reqZ = ((float (*)(id, SEL))objc_msgSend)(handler, sel_registerName("requestedZoomFactor"));
        if (reqZ >= 0.95f && fabsf(reqZ - zoomFactor) > 0.12f) {
            gZoomTargetFactor.store(reqZ, std::memory_order_release);
            gZoomRampStartSec.store(CFAbsoluteTimeGetCurrent(), std::memory_order_release);
            gZoomRampActive.store(true, std::memory_order_release);
            requestDualIfePrewarm(camIdForRearZoom(reqZ), 2.8);
        } else if (fabsf(reqZ - zoomFactor) <= 0.04f) {
            gZoomRampActive.store(false, std::memory_order_release);
        }
    }
    if (gOrigZoomCmdApply) {
        gOrigZoomCmdApply(self, _cmd, handler, zoomFactor, zoomNoFudge, targetZoomFactor, rampComplete, rampCmdId);
    }
}

static NSArray *stripSuperWideFallback(NSArray *arr)
{
    if (![arr isKindOfClass:[NSArray class]]) return arr;
    NSString *kSw = symStr("kFigCapturePortType_BackFacingSuperWideCamera", @"PortTypeBackSuperWide");
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:arr.count];
    for (id pt in arr) {
        if ([pt isKindOfClass:[NSString class]] && [(NSString *)pt isEqualToString:kSw]) continue;
        [out addObject:pt];
    }
    return out;
}

static void *swizzledBravoInit(void *selfRaw, SEL _cmd,
                               NSDictionary *attrs, id wide, id tele, id superWide, BOOL calibValid)
{
    void *resRaw = gOrigBravoInit ? gOrigBravoInit(selfRaw, _cmd, attrs, wide, tele, superWide, calibValid) : selfRaw;
    if (!resRaw) return nullptr;
    __unsafe_unretained id res = (__bridge id)resRaw;
    uint8_t *raw = reinterpret_cast<uint8_t *>(resRaw);
    Class cls = object_getClass(res);
    /* Xiaomi 14 UltraWide (S5KJN1) is physically fixed-focus (no macro AF actuator):
     * disable Auto-Macro Wide<->SuperWide oscillation completely (type-checked ivar writes). */
    for (const char *fName : {"_wideToSuperWideFocusDistance", "_superWideToWideFocusDistance"}) {
        if (Ivar iv = class_getInstanceVariable(cls, fName)) {
            const char *enc = ivar_getTypeEncoding(iv);
            if (enc && enc[0] == 'f') *reinterpret_cast<float *>(raw + ivar_getOffset(iv)) = 0.0f;
        }
    }
    for (const char *bName : {
            "_afRecommendedMasterPortTypeForWideSuperWideAutoSwitchEnabled",
            "_afRecommendedMasterPortTypeForWideTeleAutoSwitchEnabled",
            "_superWideWaitForStableFocusOnce",
        }) {
        if (Ivar iv = class_getInstanceVariable(cls, bName)) {
            const char *enc = ivar_getTypeEncoding(iv);
            if (enc && (enc[0] == 'B' || enc[0] == 'c')) raw[ivar_getOffset(iv)] = 0u;
        }
    }
    if (gOrigBravoSetFallbacks) {
        gOrigBravoSetFallbacks(res, sel_registerName("setEligibleFallbackPortTypes:"), @[]);
    }
    camLog("BRAVO-SEL init tuned (AutoMacro OFF, res=%p wide=%p tele=%p sw=%p)",
           resRaw, (__bridge void *)wide, (__bridge void *)tele, (__bridge void *)superWide);
    return resRaw;
}

static void swizzledBravoSetFallbacks(id self, SEL _cmd, NSArray *portTypes)
{
    NSArray *clean = stripSuperWideFallback(portTypes);
    if (gOrigBravoSetFallbacks) gOrigBravoSetFallbacks(self, _cmd, clean);
}

static id swizzledBravoRecommend(id self, SEL _cmd, id curMaster, id statsByPort, float zoomFactor,
                                 BOOL isAutoFlash, int digitalFlashMode, id detectedObjs, id camCtrlMaster)
{
    id rec = gOrigBravoRecommend
        ? gOrigBravoRecommend(self, _cmd, curMaster, statsByPort, zoomFactor, isAutoFlash, digitalFlashMode, detectedObjs, camCtrlMaster)
        : curMaster;

    Class cls = [self class];
    auto getIvarPtr = [&](const char *name) -> id {
        Ivar iv = class_getInstanceVariable(cls, name);
        if (!iv) return nil;
        void *ptr = *reinterpret_cast<void **>(
            reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(iv));
        return (__bridge id)ptr;
    };
    id wideS = getIvarPtr("_wideStream");
    id teleS = getIvarPtr("_teleStream");
    id swS   = getIvarPtr("_superWideStream");

    auto getBaseZoom = [](id s, float defVal) -> float {
        if (!s) return defVal;
        return ((float (*)(id, SEL))objc_msgSend)(s, sel_registerName("baseZoomFactor"));
    };
    const float wideZ = getBaseZoom(wideS, 2.0f);
    const float teleZ = getBaseZoom(teleS, 5.6f);

    /* Physics-exact asymmetric switching law (guarantees zoomFactor / lensBaseZoom >= 1.00 ALWAYS,
     * eliminating shrunk-FOV black-box flashes before magnification switches!):
     *   - Zooming UP (0.5x->1x, 1x->3x, 0.5x->3x): NEVER pre-switch to a narrower lens before live
     *     zoomFactor reaches its baseZoomFactor; stay on current wider lens (smooth full-screen digital zoom)
     *     and skip intermediate Wide on 0.5x->3x ramps until z >= upTeleZ!
     *   - Zooming DOWN (3x->1x, 3x->0.5x, 1x->0.5x): IMMEDIATELY switch to the wider target lens because
     *     a wider lens always covers the current zoomFactor at 100% full screen (and skips Wide on 3x->0.5x!). */
    bool rampOn = gZoomRampActive.load(std::memory_order_acquire);
    if (rampOn && (CFAbsoluteTimeGetCurrent() - gZoomRampStartSec.load(std::memory_order_acquire)) > 0.55) {
        gZoomRampActive.store(false, std::memory_order_release);
        rampOn = false;
    }
    const float tZoom   = rampOn ? gZoomTargetFactor.load(std::memory_order_acquire) : 0.0f;
    /* Dual-IFE pinch-zoom proximity pre-warm: start adjacent rear lens on IFE-Lite1 while user pinches */
    static float sPrevBravoZ = 0.0f;
    const float dz = (sPrevBravoZ > 0.5f) ? (zoomFactor - sPrevBravoZ) : 0.0f;
    sPrevBravoZ = zoomFactor;
    if (rampOn && tZoom >= 0.95f) {
        requestDualIfePrewarm(camIdForRearZoom(tZoom), 2.8);
    } else if (dz > 0.015f) {
        if (curMaster == swS && zoomFactor >= 1.15f) requestDualIfePrewarm(0, 2.2);
        else if (curMaster == wideS && zoomFactor >= 2.20f) requestDualIfePrewarm(3, 2.2);
    } else if (dz < -0.015f) {
        if (curMaster == teleS && zoomFactor <= 7.00f) requestDualIfePrewarm(0, 2.2);
        else if (curMaster == wideS && zoomFactor <= 2.30f) requestDualIfePrewarm(2, 2.2);
    }

    const float upWideZ = wideZ - 0.005f;
    const float dnWideZ = wideZ - 0.025f;
    const float upTeleZ = teleZ - 0.005f;
    const float dnTeleZ = teleZ - 0.025f;
    id chosen = curMaster ?: rec;
    if (curMaster == teleS && teleS) {
        if (rampOn && tZoom >= 0.95f && tZoom < dnWideZ && swS) {
            chosen = swS;   /* 3x -> 0.5x direct jump (no Wide pit-stop!) */
        } else if (rampOn && tZoom >= 0.95f && tZoom < dnTeleZ && wideS) {
            chosen = wideS; /* 3x -> 1x/2x immediate Wide handoff (full-screen!) */
        } else if (zoomFactor >= dnTeleZ) {
            chosen = teleS;
        } else if (wideS && zoomFactor >= dnWideZ) {
            chosen = wideS;
        } else if (swS) {
            chosen = swS;
        } else if (wideS) {
            chosen = wideS;
        }
    } else if (curMaster == swS && swS) {
        if (teleS && zoomFactor >= upTeleZ) {
            chosen = teleS;
        } else if (wideS && zoomFactor >= upWideZ) {
            /* If ramping straight 0.5x -> 3x, stay on SuperWide until z reaches Tele (no Wide pit-stop!) */
            chosen = (rampOn && teleS && tZoom >= upTeleZ) ? swS : wideS;
        } else {
            chosen = swS;
        }
    } else {
        /* Currently Wide (or nil initial) */
        if (rampOn && tZoom >= 0.95f && tZoom < dnWideZ && swS) {
            chosen = swS;   /* 1x/2x -> 0.5x immediate SuperWide handoff (full-screen!) */
        } else if (teleS && zoomFactor >= upTeleZ) {
            chosen = teleS; /* Only switch UP to Tele once z >= 5.73 (zero FOV shrink flash!) */
        } else if (swS && zoomFactor < dnWideZ) {
            chosen = swS;
        } else if (wideS) {
            chosen = wideS;
        } else if (swS) {
            chosen = swS;
        }
    }

    if (rampOn) {
        gRampFreezeUntilSec.store(CFAbsoluteTimeGetCurrent() + 0.35, std::memory_order_release);
    }
    if (chosen && chosen != rec) {
        /* _recommendedMasterStream & _preferredMasterStreamIgnoringEligibleFallbackPortTypes are non-owning
         * pointers to self's already-retained _wideStream/_teleStream/_superWideStream ivars. */
        if (Ivar iv = class_getInstanceVariable(cls, "_recommendedMasterStream")) {
            *reinterpret_cast<void **>(
                reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(iv)) = (__bridge void *)chosen;
        }
        if (Ivar iv = class_getInstanceVariable(cls, "_preferredMasterStreamIgnoringEligibleFallbackPortTypes")) {
            *reinterpret_cast<void **>(
                reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(iv)) = (__bridge void *)chosen;
        }
    }

    static const void *sLastLoggedRec = nullptr;
    static uint32_t sSelLogs = 0u;
    if ((__bridge const void *)chosen != sLastLoggedRec && ++sSelLogs <= 6u) {
        sLastLoggedRec = (__bridge const void *)chosen;
        NSString *cPt = curMaster ? ((NSString *(*)(id, SEL))objc_msgSend)(curMaster, sel_registerName("portType")) : @"nil";
        NSString *rPt = rec ? ((NSString *(*)(id, SEL))objc_msgSend)(rec, sel_registerName("portType")) : @"nil";
        NSString *fPt = chosen ? ((NSString *(*)(id, SEL))objc_msgSend)(chosen, sel_registerName("portType")) : @"nil";
        camLog("BRAVO-SEL #%u z=%.2f (w=%.2f t=%.2f r=%d tz=%.2f) cur=%s orig=%s -> use=%s",
               sSelLogs, zoomFactor, wideZ, teleZ, rampOn ? 1 : 0, tZoom, cPt.UTF8String, rPt.UTF8String, fPt.UTF8String);
    }
    return chosen;
}

/* Bypass BWPreviewStabilizationNode gyro crop-rect shifting: houji SSC gyro has bias/axis mismatch
 * against Apple's D73 H15 stabilization model, which caused continuous vertical shaking in Video mode. */
static void swizzledPrevStabRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    static uint32_t sBypassN = 0u;
    if (++sBypassN == 1u) {
        camLog("PREV-STAB bypass active (zero gyro crop jitter in Video/Photo preview)");
    }
    id out = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
    if (out && sbuf) {
        ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (gOrigPrevStabRender) gOrigPrevStabRender(self, _cmd, sbuf, inp);
}

static void swizzledStitcherPrep(id self, SEL _cmd)
{
    if (gOrigStitcherPrep) gOrigStitcherPrep(self, _cmd);
    uint8_t *raw = reinterpret_cast<uint8_t *>((__bridge void *)self);
    Class cls = [self class];
    /* Disable CoreImage-to-NV12 missing-FOV / border-blur / border-stretch & registration shifts
     * against SYNC-STANDBY black frames so lens transitions stay crisp with zero green borders. */
    for (const char *ivName : {
            "_superWideCompensateForMissingFOV",
            "_borderBlurEnabled",
            "_borderStretchEnabled",
            "_applyShift",
            "_featherEdgesForOpacityRamp",
            "_widerCameraFoVFillsOverCapture",
            "_narrowerCameraFoVFillsOverCapture",
            "_registrationEnabled",
            "_waitsForRegistrationToComplete",
            "_registerFirstFrame",
        }) {
        if (Ivar iv = class_getInstanceVariable(cls, ivName)) {
            const char *enc = ivar_getTypeEncoding(iv);
            if (enc && (enc[0] == 'B' || enc[0] == 'c')) raw[ivar_getOffset(iv)] = 0u;
        }
    }
    for (const char *ivName : {
            "_forceBlackFillBorderEnabled",
            "_hidePartialOverCapture",
            "_overCaptureNotSupportedByDownstreamNodes",
        }) {
        if (Ivar iv = class_getInstanceVariable(cls, ivName)) {
            const char *enc = ivar_getTypeEncoding(iv);
            if (enc && (enc[0] == 'B' || enc[0] == 'c')) raw[ivar_getOffset(iv)] = 1u;
        }
    }
    static uint32_t sPrepLogs = 0u;
    if (++sPrepLogs <= 4u) {
        camLog("STITCHER #%u prepared (noMissingFov/noBorderBlur/noShift/blackBorder)", sPrepLogs);
    }
}

/* Final preview frame gate before CAImageQueue display:
 *   1. Drops any stray solid-black SYNC-STANDBY frame during lens switching so the viewfinder holds
 *      the previous live frame cleanly across the 120ms sensor switch (zero black flash).
 *   2. Detects & neutralizes any zeroed-UV (Cb==0 && Cr==0 -> neon green) pixels in top/bottom borders
 *      and pads extended NV12 alignment rows so zero green bars can ever reach the display. */
static void swizzledImageQueueRender(id self, SEL _cmd, CMSampleBufferRef sbuf, id inp)
{
    static uint32_t sIqFrames = 0u;
    static uint32_t sLastW = 0u, sLastH = 0u, sLastFmt = 0u;
    static uint32_t sGreenFixes = 0u, sBlackDrops = 0u, sConsecBlackDrops = 0u;

    CVPixelBufferRef pb = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : nullptr;
    if (pb && CVPixelBufferGetPlaneCount(pb) >= 2u) {
        const OSType fmt = CVPixelBufferGetPixelFormatType(pb);
        if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            const uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
            const uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
            if (w >= 64u && h >= 64u) {
                CVPixelBufferLockBaseAddress(pb, 0);
                uint8_t *yP  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                uint8_t *uvP = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                const size_t ySt  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                const size_t uvSt = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

                /* 1. Detect solid SYNC-STANDBY black frame (Y=16, U=128, V=128) once preview is already live */
                bool isStandbyBlack = false;
                if (sIqFrames > 8u && yP && uvP && ySt >= w && uvSt >= w) {
                    const uint32_t xs[4] = { w / 4u, w / 2u, (w * 3u) / 4u, w / 2u };
                    const uint32_t ys[4] = { h / 4u, h / 2u, (h * 3u) / 4u, h / 3u };
                    bool allBlk = true;
                    for (int k = 0; k < 4; ++k) {
                        const uint8_t yv = yP[static_cast<size_t>(ys[k]) * ySt + xs[k]];
                        const uint8_t *uv = uvP + static_cast<size_t>(ys[k] >> 1) * uvSt + (xs[k] & ~1u);
                        if (!((yv == 16u || yv == 0u) && ((uv[0] == 128u && uv[1] == 128u) || (uv[0] == 0u && uv[1] == 0u)))) {
                            allBlk = false;
                            break;
                        }
                    }
                    isStandbyBlack = allBlk;
                }
                if (isStandbyBlack && sConsecBlackDrops < 14u) {
                    sConsecBlackDrops++;
                    CVPixelBufferUnlockBaseAddress(pb, 0);
                    if (++sBlackDrops <= 12u) {
                        camLog("IQ-SINK dropped standby-black frame #%u (%ux%u)", sBlackDrops, w, h);
                    }
                    return;
                }
                sConsecBlackDrops = 0u;

                /* 2. Full-height fast scan (<0.03ms): detect physically impossible zeroed NV12 (Y<16 && Cb<4 && Cr<4)
                 *    anywhere on screen (letterbox bands, edges, or bottom rows) and neutralize to true black. */
                const uint32_t uvH = h >> 1;
                uint32_t greenRows = 0u, greenCols = 0u, firstGreenUv = uvH, lastGreenUv = 0u;
                if (yP && uvP && ySt >= w && uvSt >= w) {
                    const uint32_t sx[4] = { (w / 8u) & ~1u, (w * 3u / 8u) & ~1u, (w * 5u / 8u) & ~1u, (w * 7u / 8u) & ~1u };
                    for (uint32_t ur = 0; ur < uvH; ++ur) {
                        uint8_t *urow = uvP + static_cast<size_t>(ur) * uvSt;
                        uint8_t *yr0  = yP + static_cast<size_t>(ur * 2u) * ySt;
                        uint8_t *yr1  = (ur * 2u + 1u < h) ? (yP + static_cast<size_t>(ur * 2u + 1u) * ySt) : yr0;
                        int zc = 0;
                        for (int k = 0; k < 4; ++k) {
                            const uint32_t cx = sx[k];
                            if (urow[cx] < 4u && urow[cx + 1u] < 4u && yr0[cx] < 16u) zc++;
                        }
                        if (zc >= 2) {
                            memset(urow, 128, uvSt);
                            memset(yr0, 16, ySt);
                            if (yr1 != yr0) memset(yr1, 16, ySt);
                            greenRows++;
                            if (ur < firstGreenUv) firstGreenUv = ur;
                            if (ur > lastGreenUv)  lastGreenUv  = ur;
                        } else if (zc == 1 || (urow[0] < 4u && urow[1] < 4u && yr0[0] < 16u) ||
                                   (urow[(w - 2u) & ~1u] < 4u && urow[((w - 2u) & ~1u) + 1u] < 4u && yr0[(w - 2u) & ~1u] < 16u)) {
                            for (uint32_t c = 0; c < w; c += 2u) {
                                if (urow[c] < 4u && urow[c + 1u] < 4u && yr0[c] < 16u) {
                                    urow[c] = 128u; urow[c + 1u] = 128u;
                                    yr0[c] = 16u; yr0[c + 1u] = 16u; yr1[c] = 16u; yr1[c + 1u] = 16u;
                                    greenCols++;
                                }
                            }
                        }
                    }
                    /* 3. Always replicate valid edge rows into extended bottom/right padding rows */
                    padExtendedNv12Rows(pb, w, h);
                }

                if ((greenRows > 0u || greenCols > 32u) && ++sGreenFixes <= 12u) {
                    size_t eL = 0, eR = 0, eT = 0, eB = 0;
                    CVPixelBufferGetExtendedPixels(pb, &eL, &eR, &eT, &eB);
                    camLog("IQ-SINK NEUTRALIZED GREEN #%u (%ux%u uvRows=%u[%u..%u] edgeCols=%u extB=%zu)",
                           sGreenFixes, w, h, greenRows, firstGreenUv, lastGreenUv, greenCols, eB);
                }

                if (w != sLastW || h != sLastH || static_cast<uint32_t>(fmt) != sLastFmt) {
                    sLastW = w; sLastH = h; sLastFmt = static_cast<uint32_t>(fmt);
                    size_t eL = 0, eR = 0, eT = 0, eB = 0;
                    CVPixelBufferGetExtendedPixels(pb, &eL, &eR, &eT, &eB);
                    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
                    uint8_t bY = yP ? yP[static_cast<size_t>(h - 1u) * ySt + w / 2u] : 0u;
                    uint8_t bU = uvP ? uvP[static_cast<size_t>(uvH - 1u) * uvSt + ((w / 2u) & ~1u)] : 0u;
                    uint8_t bV = uvP ? uvP[static_cast<size_t>(uvH - 1u) * uvSt + ((w / 2u) & ~1u) + 1u] : 0u;
                    camLog("IQ-SINK fmt %ux%u (0x%08x) ext=%zu,%zu,%zu,%zu sH=%zu/%zu bpr=%zu/%zu bot=(%u,%u,%u)",
                           w, h, (unsigned)fmt, eL, eR, eT, eB,
                           ios ? IOSurfaceGetHeightOfPlane(ios, 0) : 0u,
                           ios ? IOSurfaceGetHeightOfPlane(ios, 1) : 0u,
                           ySt, uvSt, bY, bU, bV);
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
                sIqFrames++;
            }
        }
    }
    if (gOrigImageQueueRen) gOrigImageQueueRen(self, _cmd, sbuf, inp);
}

static void installPreviewPolishHooks()
{
    dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY);
    int nh = 0;
    if (Class bs = objc_getClass("BWBravoStreamSelector")) {
        SEL sInit = sel_registerName("initWithStreamSelectionAttributes:wideStream:teleStream:superWideStream:cameraCalibrationValid:");
        if (Method m = class_getInstanceMethod(bs, sInit)) {
            gOrigBravoInit = reinterpret_cast<BravoInitImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledBravoInit)));
            nh++;
        }
        if (Method m = class_getInstanceMethod(bs, sel_registerName("setEligibleFallbackPortTypes:"))) {
            gOrigBravoSetFallbacks = reinterpret_cast<BravoSetFallbacksImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledBravoSetFallbacks)));
            nh++;
        }
        SEL sRec = sel_registerName("recommendMasterStreamUsingCurrentMasterStream:frameStatisticsByPortType:zoomFactor:isAutoFlashScene:digitalFlashMode:detectedObjects:cameraControlsStatisticsMasterStream:");
        if (Method m = class_getInstanceMethod(bs, sRec)) {
            gOrigBravoRecommend = reinterpret_cast<BravoRecommendImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledBravoRecommend)));
            nh++;
        }
    }
    if (Class ps = objc_getClass("BWPreviewStabilizationNode")) {
        if (Method m = class_getInstanceMethod(ps, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigPrevStabRender = reinterpret_cast<PrevStabRenderImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledPrevStabRender)));
            nh++;
        }
    }
    if (Class st = objc_getClass("BWPreviewStitcherNode")) {
        if (Method m = class_getInstanceMethod(st, sel_registerName("prepareForCurrentConfigurationToBecomeLive"))) {
            gOrigStitcherPrep = reinterpret_cast<StitcherPrepImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledStitcherPrep)));
            nh++;
        }
    }
    if (Class iq = objc_getClass("BWImageQueueSinkNode")) {
        if (Method m = class_getInstanceMethod(iq, sel_registerName("renderSampleBuffer:forInput:"))) {
            gOrigImageQueueRen = reinterpret_cast<ImageQueueRenImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledImageQueueRender)));
            nh++;
        }
    }
    if (Class st = objc_getClass("BWPreviewStitcherNode")) {
        if (Method m = class_getInstanceMethod(st, sel_registerName("setOverCaptureNotSupportedByDownstreamNodes:"))) {
            IMP origSetOc = method_getImplementation(m);
            using SetBoolImp = void (*)(id, SEL, BOOL);
            SetBoolImp fn = reinterpret_cast<SetBoolImp>(origSetOc);
            IMP forceYes = imp_implementationWithBlock(^(id _self, BOOL _ignored) {
                (void)_ignored;
                if (fn) fn(_self, sel_registerName("setOverCaptureNotSupportedByDownstreamNodes:"), YES);
            });
            method_setImplementation(m, forceYes);
            nh++;
        }
    }
    int noc = 0;
    for (const char *cfgName : {"FigCaptureSourceConfiguration", "FigCaptureIrisSinkConfiguration"}) {
        if (Class c = objc_getClass(cfgName)) {
            if (Method m = class_getInstanceMethod(c, sel_registerName("setSpatialOverCaptureEnabled:"))) {
                IMP origSet = method_getImplementation(m);
                using SetBoolImp = void (*)(id, SEL, BOOL);
                SetBoolImp fn = reinterpret_cast<SetBoolImp>(origSet);
                SEL s = sel_registerName("setSpatialOverCaptureEnabled:");
                method_setImplementation(m, imp_implementationWithBlock(^(id _self, BOOL _ignored) {
                    (void)_ignored;
                    if (fn) fn(_self, s, NO);
                }));
                noc++;
            }
            if (Method m = class_getInstanceMethod(c, sel_registerName("spatialOverCaptureEnabled"))) {
                method_setImplementation(m, imp_implementationWithBlock(^BOOL(id _self) { (void)_self; return NO; }));
                noc++;
            }
        }
    }
    if (Class devCls = objc_getClass("BWFigVideoCaptureDevice")) {
        SEL sZ = sel_registerName("zoomCommandHandler:didApplyZoomFactor:zoomFactorWithoutFudge:targetZoomFactor:rampComplete:rampCommandID:");
        if (Method m = class_getInstanceMethod(devCls, sZ)) {
            gOrigZoomCmdApply = reinterpret_cast<ZoomCmdApplyImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledZoomCmdApply)));
            nh++;
        }
        SEL sRT = sel_registerName("rampToVideoZoomFactor:withTuning:commandID:");
        if (Method m = class_getInstanceMethod(devCls, sRT)) {
            gOrigRampTuning = reinterpret_cast<RampTuningImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledRampTuning)));
            nh++;
        }
        SEL sR = sel_registerName("rampToVideoZoomFactor:withRampType:rate:duration:commandID:");
        if (Method m = class_getInstanceMethod(devCls, sR)) {
            gOrigRampType = reinterpret_cast<RampTypeImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledRampType)));
            nh++;
        }
        SEL sSZ = sel_registerName("setZoomFactor:");
        if (Method m = class_getInstanceMethod(devCls, sSZ)) {
            gOrigSetZoom = reinterpret_cast<SetZoomImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSetZoom)));
            nh++;
        }
        SEL sBZ = sel_registerName("setBaseZoomFactorsByPortType:");
        if (Method m = class_getInstanceMethod(devCls, sBZ)) {
            gOrigDevSetBaseZoom = reinterpret_cast<SetBaseZoomMapImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledDevSetBaseZoom)));
            nh++;
        }
        SEL sEF = sel_registerName("setExifFocalLengthsByZoomFactor:");
        if (Method m = class_getInstanceMethod(devCls, sEF)) {
            gOrigDevSetExifFocal = reinterpret_cast<SetExifFocalImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledDevSetExifFocal)));
            nh++;
        }
    }
    if (Class sgCls = objc_getClass("BWFigVideoCaptureSynchronizedStreamsGroup")) {
        SEL sSG = sel_registerName("initWithSynchronizedStreamsGroup:activeStreams:readOnly:baseZoomFactorOverrides:clientBaseZoomFactorsByPortType:error:");
        if (Method m = class_getInstanceMethod(sgCls, sSG)) {
            gOrigSyncGrpInit = reinterpret_cast<SyncGrpInitImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledSyncGrpInit)));
            nh++;
        }
    }
    camLog("Installed PreviewPolish hooks (HoujiNative14/23/46/75mm+HotSwitch+TeleRegV2+Fade %d/14, OverCaptureOff %d/4)", nh, noc);
}

/* ---- Fast shutter hooks: eliminate the 7.0s single-core VTPixelTransfer CPU fallback & opportunistic
 *      CoreML inference inside BWPhotoEncoderController during StillImage thumbnail/preview generation ---- */
using PixelConvImp = OSStatus (*)(id, SEL, CVPixelBufferRef, CGRect, BOOL, CVPixelBufferRef *);
static PixelConvImp gOrigPixelConv = nullptr;

static bool isBiPlanarYuv10(OSType f)
{
    return f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
           f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
}
static bool isBiPlanarYuv8(OSType f)
{
    return f == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
           f == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

static void fastScaleYuv10To8Plane(const uint16_t *src, size_t srcStrideBytes, uint32_t srcW, uint32_t srcH,
                                   double sx0, double sy0, double sw, double sh,
                                   uint8_t *dst, size_t dstStrideBytes, uint32_t dstW, uint32_t dstH,
                                   uint32_t compsPerPixel)
{
    if (!src || !dst || !srcW || !srcH || !dstW || !dstH) return;
    if (sw < 1.0) sw = srcW;
    if (sh < 1.0) sh = srcH;
    std::vector<uint32_t> xMap(dstW);
    for (uint32_t x = 0; x < dstW; ++x) {
        double fx = sx0 + (static_cast<double>(x) + 0.5) * sw / static_cast<double>(dstW);
        int ix = static_cast<int>(fx);
        if (ix < 0) ix = 0;
        if (ix >= static_cast<int>(srcW)) ix = static_cast<int>(srcW - 1u);
        xMap[x] = static_cast<uint32_t>(ix) * compsPerPixel;
    }
    const uint32_t *pXMap = xMap.data();
    const size_t stripes = (dstH >= 240u) ? 4u : 1u;
    dispatch_apply(stripes, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t t) {
        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(t) * dstH) / stripes);
        const uint32_t y1 = static_cast<uint32_t>((static_cast<uint64_t>(t + 1u) * dstH) / stripes);
        for (uint32_t y = y0; y < y1; ++y) {
            double fy = sy0 + (static_cast<double>(y) + 0.5) * sh / static_cast<double>(dstH);
            int iy = static_cast<int>(fy);
            if (iy < 0) iy = 0;
            if (iy >= static_cast<int>(srcH)) iy = static_cast<int>(srcH - 1u);
            const uint16_t *sRow = reinterpret_cast<const uint16_t *>(
                reinterpret_cast<const uint8_t *>(src) + static_cast<size_t>(iy) * srcStrideBytes);
            uint8_t *dRow = dst + static_cast<size_t>(y) * dstStrideBytes;
            if (compsPerPixel == 1u) {
                for (uint32_t x = 0; x < dstW; ++x) {
                    dRow[x] = static_cast<uint8_t>(sRow[pXMap[x]] >> 8);
                }
            } else {
                for (uint32_t x = 0; x < dstW; ++x) {
                    const uint32_t si = pXMap[x];
                    dRow[x * 2u]      = static_cast<uint8_t>(sRow[si] >> 8);
                    dRow[x * 2u + 1u] = static_cast<uint8_t>(sRow[si + 1u] >> 8);
                }
            }
        }
    });
}

static OSStatus swizzledPixelConverterConvert(id self, SEL _cmd, CVPixelBufferRef srcPB, CGRect cropRect,
                                              BOOL allocFromPool, CVPixelBufferRef *outPB)
{
    if (!srcPB || !outPB) {
        return gOrigPixelConv ? gOrigPixelConv(self, _cmd, srcPB, cropRect, allocFromPool, outPB) : -12780;
    }
    const OSType sFmt = CVPixelBufferGetPixelFormatType(srcPB);
    const bool s10 = isBiPlanarYuv10(sFmt), s8 = isBiPlanarYuv8(sFmt);
    Class cls = object_getClass(self);
    Ivar ivFmt  = class_getInstanceVariable(cls, "_outputFormat");
    Ivar ivPool = class_getInstanceVariable(cls, "_pool");
    id outFmtObj = ivFmt ? (__bridge id)(*reinterpret_cast<void **>(
                               reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(ivFmt)))
                         : nil;
    id poolObj   = ivPool ? (__bridge id)(*reinterpret_cast<void **>(
                                reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(ivPool)))
                          : nil;
    if (!outFmtObj || (!s10 && !s8)) {
        return gOrigPixelConv ? gOrigPixelConv(self, _cmd, srcPB, cropRect, allocFromPool, outPB) : -12780;
    }
    const uint32_t dW = static_cast<uint32_t>(((unsigned long (*)(id, SEL))objc_msgSend)(outFmtObj, sel_registerName("width")));
    const uint32_t dH = static_cast<uint32_t>(((unsigned long (*)(id, SEL))objc_msgSend)(outFmtObj, sel_registerName("height")));
    const OSType dFmt = ((OSType (*)(id, SEL))objc_msgSend)(outFmtObj, sel_registerName("pixelFormat"));
    const bool d10 = isBiPlanarYuv10(dFmt), d8 = isBiPlanarYuv8(dFmt);
    if (!dW || !dH || (!d10 && !d8) || (s8 && d10)) {
        return gOrigPixelConv ? gOrigPixelConv(self, _cmd, srcPB, cropRect, allocFromPool, outPB) : -12780;
    }

    const double t0 = CFAbsoluteTimeGetCurrent();
    CVPixelBufferRef dstPB = nullptr;
    if (allocFromPool && poolObj) {
        dstPB = ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(poolObj, sel_registerName("newPixelBuffer"));
    }
    if (!dstPB) {
        NSDictionary *attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
        CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, dW, dH, dFmt, (__bridge CFDictionaryRef)attrs, &dstPB);
        if (cr != kCVReturnSuccess || !dstPB) {
            return gOrigPixelConv ? gOrigPixelConv(self, _cmd, srcPB, cropRect, allocFromPool, outPB) : -12786;
        }
    }

    const uint32_t sW = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPB));
    const uint32_t sH = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPB));
    double sx0 = 0.0, sy0 = 0.0, sw = sW, sh = sH;
    if (!CGRectIsNull(cropRect) && !CGRectIsEmpty(cropRect) && cropRect.size.width >= 2.0 && cropRect.size.height >= 2.0) {
        sx0 = cropRect.origin.x; sy0 = cropRect.origin.y;
        sw = cropRect.size.width; sh = cropRect.size.height;
    }

    CVPixelBufferLockBaseAddress(srcPB, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(dstPB, 0);
    const uint8_t *sY = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPB, 0));
    const uint8_t *sU = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPB, 1));
    const size_t sYs  = CVPixelBufferGetBytesPerRowOfPlane(srcPB, 0);
    const size_t sUs  = CVPixelBufferGetBytesPerRowOfPlane(srcPB, 1);
    uint8_t *dY       = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPB, 0));
    uint8_t *dU       = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPB, 1));
    const size_t dYs  = CVPixelBufferGetBytesPerRowOfPlane(dstPB, 0);
    const size_t dUs  = CVPixelBufferGetBytesPerRowOfPlane(dstPB, 1);

    if (s10 && d8) {
        fastScaleYuv10To8Plane(reinterpret_cast<const uint16_t *>(sY), sYs, sW, sH, sx0, sy0, sw, sh,
                               dY, dYs, dW, dH, 1u);
        fastScaleYuv10To8Plane(reinterpret_cast<const uint16_t *>(sU), sUs, sW >> 1, sH >> 1,
                               sx0 * 0.5, sy0 * 0.5, sw * 0.5, sh * 0.5,
                               dU, dUs, dW >> 1, dH >> 1, 2u);
        padExtendedNv12Rows(dstPB, dW, dH);
    } else {
        const uint32_t yBpp = (s10 && d10) ? 2u : 1u;
        const uint32_t uBpp = (s10 && d10) ? 4u : 2u;
        scalePlaneFast(sY, sYs, sW, sH, sx0, sy0, sw, sh, dY, dYs, dW, dH, 0.0, 0.0, dW, dH, yBpp);
        scalePlaneFast(sU, sUs, sW >> 1, sH >> 1, sx0 * 0.5, sy0 * 0.5, sw * 0.5, sh * 0.5,
                       dU, dUs, dW >> 1, dH >> 1, 0.0, 0.0, dW >> 1, dH >> 1, uBpp);
        if (d8) padExtendedNv12Rows(dstPB, dW, dH);
    }
    CVPixelBufferUnlockBaseAddress(dstPB, 0);
    CVPixelBufferUnlockBaseAddress(srcPB, kCVPixelBufferLock_ReadOnly);

    CVBufferPropagateAttachments(srcPB, dstPB);
    *outPB = dstPB;
    static uint32_t sConvLogs = 0u;
    if (++sConvLogs <= 12u) {
        camLog("PXCONV #%u %ux%u(0x%08x)->%ux%u(0x%08x) pool=%d dt=%.1fms",
               sConvLogs, sW, sH, (unsigned)sFmt, dW, dH, (unsigned)dFmt,
               allocFromPool ? 1 : 0, (CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    }
    return 0;
}

static void swizzledPhotoEncPerformInference(id self, SEL _cmd, CMSampleBufferRef sbuf)
{
    (void)_cmd; (void)sbuf;
    if (Ivar iv = class_getInstanceVariable(object_getClass(self), "_opportunisticInferenceCompleted")) {
        const char *enc = ivar_getTypeEncoding(iv);
        if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
            reinterpret_cast<uint8_t *>((__bridge void *)self)[ivar_getOffset(iv)] = 1u;
        }
    }
    static uint32_t sInfSkips = 0u;
    if (++sInfSkips <= 4u) {
        camLog("PHOTO-ENC skipped CPU opportunistic inference #%u (0ms)", sInfSkips);
    }
}

static void installFastShutterHooks()
{
    int nh = 0;
    if (Class pc = objc_getClass("FigCapturePixelConverter")) {
        SEL s = sel_registerName("convertPixelBuffer:cropRect:allocateOutputFromBufferPool:outputPixelBuffer:");
        if (Method m = class_getInstanceMethod(pc, s)) {
            gOrigPixelConv = reinterpret_cast<PixelConvImp>(method_setImplementation(m, reinterpret_cast<IMP>(swizzledPixelConverterConvert)));
            nh++;
        }
    }
    if (Class pe = objc_getClass("BWPhotoEncoderController")) {
        if (Method m = class_getInstanceMethod(pe, sel_registerName("_performInferenceWithBuffer:"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(swizzledPhotoEncPerformInference));
            nh++;
        }
    }
    camLog("Installed FastShutter hooks (PixelConverter+NoCpuInference %d/2)", nh);
}

} // namespace

static void houjiCrashSignalHandler(int sig, siginfo_t *info, void *)
{
    void *bt[12] = {};
    const int n = backtrace(bt, 12);
    camLog("CRASH sig=%d code=%d addr=%p bt=%d", sig, info ? info->si_code : 0, info ? info->si_addr : nullptr, n);
    for (int i = 0; i < n && i < 10; ++i) {
        Dl_info dl = {};
        if (dladdr(bt[i], &dl) && dl.dli_sname) {
            const ptrdiff_t off = static_cast<const char *>(bt[i]) - static_cast<const char *>(dl.dli_saddr);
            camLog("  #%d %p %s+0x%tx", i, bt[i], dl.dli_sname, off);
        } else {
            camLog("  #%d %p %s", i, bt[i], (dl.dli_fname ? dl.dli_fname : "?"));
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void houjiUncaughtExceptionHandler(NSException *ex)
{
    camLog("NSException: %s reason=%s", ex.name.UTF8String, ex.reason.UTF8String);
    NSArray<NSString *> *syms = ex.callStackSymbols;
    for (NSUInteger i = 0; i < syms.count && i < 8; ++i) {
        camLog("  ex#%lu %s", (unsigned long)i, syms[i].UTF8String);
    }
}

static void installCrashDiagnostics()
{
    NSSetUncaughtExceptionHandler(&houjiUncaughtExceptionHandler);
    struct sigaction sa = {};
    sa.sa_sigaction = houjiCrashSignalHandler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS,  &sa, nullptr);
    sigaction(SIGILL,  &sa, nullptr);
    sigaction(SIGTRAP, &sa, nullptr);
}

__attribute__((constructor))
static void houjiCameraHalInit(void)
{
    const uint32_t mode = readBootArgU32("houji-cam");
    camLog("Loaded in %s (pid=%d, houji-cam=%u)", getprogname(), getpid(), mode);
    installCrashDiagnostics();
    initCmApi();
    installVendorHook();
    installCameracapturedMetalVisHook();
    installFigM2MControllerHook();
    installDisableSoftIspHooks();
    installCmPhotoSoftEncHooks();
    installVideoEncoderHooks();
    installPreviewPolishHooks();
    installFastShutterHooks();
    installBwGraphDiagHook();

    if (mode >= 6u) {
        pthread_t th = nullptr;
        if (pthread_create(&th, nullptr, snapAllFourThread, nullptr) == 0) {
            pthread_detach(th);
        }
    }
}
