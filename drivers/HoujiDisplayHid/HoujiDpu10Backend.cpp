// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8650 (DPU 10.0, command-mode 120 Hz OLED 1200x2670) Display Backend for Xiaomi 14 (houji).
//
// Provides:
//   1. Hardware DPU VBlank IRQ via GIC_SPI 83 (INTID 115) -> MDSS -> MDP_INTF1_TEAR_INTR (RD_PTR bit 2),
//      exporting sheng_dpu_vblank_register / sheng_dpu_vblank_arm / sheng_dpu_vblank_last_abs for
//      GopFramebuffer PR #16 phase-locked 120 Hz VSync and immediate latch retirement.
//   2. NativeDpuBackendOps (GopFramebuffer PR #17/#19):
//      - Command-mode 2-pipe (VIG0+VIG1) linear and UBWC 4.0 direct scanout (CTL_FLUSH + CTL_START)
//      - Producer live-scanout write-wait coordination (scanoutBusy / scanoutReleased)
//      - UBWC 4.0 companion/in-place surface registry + DPUQ slot tracking for Adreno740 / NativeMetal
//      - Runtime RW sysctl kern.unixnu_dpu_ubwc_scanout (0=off, 1=apps, 2=all) + RO kern.houji_dpu_diag
//   3. Forwards sheng_gpu_note_display_wait() -> houji_dvfs_display_wait().

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "NativeDpuBackend.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *outCpu, uint64_t *outAffinity) __attribute__((weak_import));
int houji_panel_is_blank(void) __attribute__((weak_import));
void houji_dvfs_display_wait(void) __attribute__((weak_import));
void native_adreno_scanout_released(void) __attribute__((weak_import));
void houji_gpu_set_ubwc_scanout_prop(uint32_t mode) __attribute__((weak_import));
extern volatile uint32_t native_adreno_scanout_waits[8] __attribute__((weak_import));
}

namespace {

// SM8650 MDSS + MDP register map (all offsets relative to MDSS physical base 0x0ae00000).
// MDP base is 0x0ae01000 (+0x1000 from MDSS).
constexpr uint64_t kMdssPhysBase         = 0x0ae00000ULL;
constexpr uint64_t kMdssMapBytes         = 0x00038000ULL;

// MDSS TOP (MDSS-relative)
constexpr uint32_t kMdssHwVersion        = 0x0000u;
constexpr uint32_t kMdssHwIntrStatus     = 0x0010u;
constexpr uint32_t kMdssIntrMdpBit       = 1u << 0;
constexpr uint32_t kMdssUbwcDecHwVer     = 0x0058u;
constexpr uint32_t kMdssUbwcStaticReg    = 0x0144u;
constexpr uint32_t kMdssUbwcCtrl2Reg     = 0x0150u;
constexpr uint32_t kMdssUbwcPredModeReg  = 0x0154u;

// MDP TOP (MDSS-relative = 0x1000 + MDP offset)
constexpr uint32_t kMdpIntrEn            = 0x1010u;
constexpr uint32_t kMdpIntrStatus        = 0x1014u;
constexpr uint32_t kMdpIntrClear         = 0x1018u;
constexpr uint32_t kMdpIntrPp0DoneBit    = 1u << 8; // dpu_10_0_sm8650.h: pingpong_0 intr_done = bit 8
constexpr uint32_t kMdpIntr2En           = 0x1180u;
constexpr uint32_t kIrqEvtVblank         = 1u << 0;
constexpr uint32_t kIrqEvtPpDone         = 1u << 1;

// CTL_0 (MDSS-relative = 0x1000 + 0x15000 = 0x16000)
constexpr uint32_t kCtlFlush             = 0x16018u;
constexpr uint32_t kCtlStart             = 0x1601cu;

// INTF_1 (DSI0, MDSS-relative = 0x1000 + 0x35000 = 0x36000)
constexpr uint32_t kIntfEn               = 0x360a8u;
constexpr uint32_t kIntfFrameCount       = 0x360acu;
constexpr uint32_t kIntfIntrEn           = 0x361c0u;
constexpr uint32_t kIntfTearLine         = 0x362b0u;
constexpr uint32_t kIntfAutoRef          = 0x362b4u;

// MDP_INTF1_TEAR_INTR (DPU >= 7.0: MDP 0x34800 + 0x1000*1 = 0x35800 -> MDSS 0x36800)
constexpr uint32_t kIntf1TearIntrEn      = 0x36800u;
constexpr uint32_t kIntf1TearIntrStatus  = 0x36804u;
constexpr uint32_t kIntf1TearIntrClear   = 0x36808u;
constexpr uint32_t kIntf1TearRdPtrBit    = 1u << 2; // dpu_10_0_sm8650.h: intr_tear_rd_ptr = bit 2

// GIC SPI 83 -> INTID 32 + 83 = 115
constexpr uint32_t kMdssGicIntId         = 32u + 83u;

// SSPP register offsets (pipe-relative; VIG0..3 at MDSS 0x5000 + i*0x2000)
constexpr uint32_t kSsppSrcSize          = 0x0000u;
constexpr uint32_t kSsppSrcImgSize       = 0x0004u;
constexpr uint32_t kSsppSrcXy            = 0x0008u;
constexpr uint32_t kSsppOutSize          = 0x000cu;
constexpr uint32_t kSsppOutXy            = 0x0010u;
constexpr uint32_t kSsppSrc0Addr         = 0x0014u;
constexpr uint32_t kSsppSrc1Addr         = 0x0018u;
constexpr uint32_t kSsppSrc2Addr         = 0x001cu;
constexpr uint32_t kSsppSrc3Addr         = 0x0020u;
constexpr uint32_t kSsppSrcYstride0      = 0x0024u;
constexpr uint32_t kSsppSrcYstride1      = 0x0028u;
constexpr uint32_t kSsppSrcFormat        = 0x0030u;
constexpr uint32_t kSsppSrcUnpackPat     = 0x0034u;
constexpr uint32_t kSsppSrcOpMode        = 0x0038u;
constexpr uint32_t kSsppUbwcStaticCtrl   = 0x0044u;
constexpr uint32_t kSsppFetchConfig      = 0x0048u;
constexpr uint32_t kSsppSwPixExtC0Lr     = 0x0100u;
constexpr uint32_t kSsppSwPixExtC0Tb     = 0x0104u;
constexpr uint32_t kSsppSwPixExtC0Req    = 0x0108u;
constexpr uint32_t kSsppSwPixExtC1Lr     = 0x0110u;
constexpr uint32_t kSsppSwPixExtC1Tb     = 0x0114u;
constexpr uint32_t kSsppSwPixExtC1Req    = 0x0118u;
constexpr uint32_t kSsppSwPixExtC3Lr     = 0x0120u;
constexpr uint32_t kSsppSwPixExtC3Tb     = 0x0124u;
constexpr uint32_t kSsppSwPixExtC3Req    = 0x0128u;
constexpr uint32_t kSsppUbwcErrorStatus  = 0x0138u;

// SM8650 UBWC 4.0 HBB=16 constants (verified against Linux mainline ubwc_config.c & dpu_hw_sspp.c)
constexpr uint32_t kUbwcHbb              = 16u;
constexpr uint32_t kUbwcSwizzle          = 6u; // lvl2 | lvl3
constexpr uint32_t kDpuFetchCfgReset     = 0x00000087u;
constexpr uint32_t kMdpOpBwcEn           = 1u << 0;
constexpr uint32_t kMdpOpPeOverride      = 1u << 31;
constexpr uint32_t kUbwcFetchMode        = 2u << 30;
constexpr uint32_t kUbwcBgraUnpackWzyx   = 0x03010002u;
constexpr uint32_t kUbwcStaticCtrlRgb40  = 1u << 30;
constexpr uint32_t kUbwcErrClearBit      = 1u << 31;

constexpr uint32_t kMdssUbwcStaticTarget =
    (kUbwcSwizzle & 0x7u) | (1u << 3) | (((kUbwcHbb - 13u) & 0x7u) << 4) | (1u << 12); // 0x103e
constexpr uint32_t kMdssUbwcCtrl2Target40 = 2u; // UBWC 4.0 tag
constexpr uint32_t kMdssUbwcCtrl2Target43 = 3u; // UBWC 4.3 (SM8550/SM8650, dec=0x4003xxxx) per Linux msm_mdss.c
constexpr uint32_t kMdssUbwcPredTarget   = 1u;
constexpr uint32_t kSsppFetchCfgUbwc     = kDpuFetchCfgReset | ((kUbwcHbb - 13u) << 18);

constexpr unsigned kMaxPipes             = 2u;
constexpr unsigned kUbwcMaxEntries       = 64u;
constexpr unsigned kScanoutMaxSlots      = 8u;

struct PipeBaseline {
    uint32_t off = 0;
    uint32_t delta = 0;
    uint32_t ystHi = 0;
    uint32_t srcSize = 0;
    uint32_t srcImgSize = 0;
    uint32_t srcXy = 0;
    uint32_t outSize = 0;
    uint32_t outXy = 0;
    uint32_t src0Addr = 0;
    uint32_t srcFormat = 0;
    uint32_t unpackPat = 0;
    uint32_t opMode = 0;
    uint32_t ubwcCtrl = 0;
    uint32_t fetchCfg = 0;
};

struct UbwcEntry {
    uint64_t physical = 0;
    IOMemoryDescriptor *compDesc = nullptr;
    uint32_t totalBytes = 0;
    uint32_t pixelOffset = 0;
    uint32_t pixelPitch = 0;
    uint32_t flagPitch = 0;
    uint32_t users = 0;
};

struct Dpu10State {
    IOMemoryMap *mmioMap = nullptr;
    volatile uint32_t *mmio = nullptr;

    // Hardware VBlank & PP0_DONE IRQ state
    bool vblankAttached = false;
    bool ppDoneEnabled = true;
    bool rdPtrVsyncEnabled = true; // RD_PTR drives 120Hz VSync + shadow-latch retirement (8.33ms full render budget); PP0_DONE releases liveKey!
    volatile uint32_t vblankWanted = 0;
    volatile uint32_t vblankSuspended = 0;
    volatile uint32_t vblankFaulted = 0;
    volatile uint32_t vblankSpurious = 0;
    volatile uint32_t pendingIrqEvents = 0;
    volatile uint64_t vblankIrqs = 0;
    volatile uint64_t ppDoneIrqs = 0;
    volatile uint64_t lastVblankAbs = 0;
    void (*volatile vblankCb)(void *) = nullptr;
    void *volatile vblankCtx = nullptr;

    // DPU 10.0 scanout pipeline state
    bool started = false;
    bool autoRefCleared = false;
    bool pipeUbwcActive = false;
    volatile uint32_t needPipeReprogram = 0;
    bool ubwcReady = false;
    uint32_t pipeCount = 0;
    uint32_t flushMask = 0;
    uint32_t bootPhys = 0;
    uint32_t bootStride = 4800u;
    uint32_t width = 1200u;
    uint32_t height = 2670u;
    uint32_t refreshHz = 120u;
    PipeBaseline pipes[kMaxPipes]{};

    // MDSS UBWC register snapshots
    uint32_t mdssHwVer = 0;
    uint32_t ubwcDecVer = 0;
    uint32_t bootUbwcStatic = 0;
    uint32_t bootUbwcCtrl2 = 0;
    uint32_t bootUbwcPred = 0;
    uint32_t ubwcStatic = 0;
    uint32_t ubwcCtrl2 = 0;
    uint32_t ubwcPred = 0;

    // In-flight latch & live scanout sync
    uint32_t flipFc = 0;
    uint32_t fcStart = 0;
    uint32_t lastIntfFc = 0;
    bool fcStartValid = false;
    uint64_t flipVb = 0;
    uint64_t flipStartAbs = 0;
    volatile uint64_t liveKey = 0;
    volatile uint64_t stagedKey = 0;
    native_dpu::SurfaceKey liveSurfKey{};
    native_dpu::SurfaceKey stagedSurfKey{};

    // Telemetry
    uint32_t busyMode = 2u; // 0=off, 1=staged-only, 2=staged+live (cleared at PP0_DONE so zero panel-GRAM stalls!)
    uint64_t presents = 0;
    uint64_t fastFlips = 0;
    uint64_t ubwcFlips = 0;
    uint64_t latches = 0;
    uint64_t pollCalls = 0;
    uint64_t pollCtlBusy = 0;
    uint64_t pollWaitTe = 0;
    uint32_t lastVbTearLine = 0;
    uint32_t lastLatchTearLine = 0;
    uint32_t lastLatchDeltaVbUs = 0;
    uint32_t ubwcErrors = 0;
    uint32_t lastUbwcErr = 0;
    uint32_t ubwcErrLogs = 0;
    volatile uint64_t scanoutBusyHits = 0;
};

Dpu10State gDpu{};
UbwcEntry gUbwcEntries[kUbwcMaxEntries]{};
uint64_t gScanoutSlotPa[kScanoutMaxSlots]{};
uint32_t gUbwcEntryCount = 0;
volatile uint32_t gUbwcCompCount = 0;
IOLock *gUbwcLock = nullptr;
volatile int32_t gUbwcMode = 0; // 0=off, 1=apps, 2=all (runtime RW via kern.unixnu_dpu_ubwc_scanout)
bool gSysctlsRegistered = false;

inline uint32_t rd32(uint32_t off) {
    return gDpu.mmio ? gDpu.mmio[off / 4u] : 0u;
}

inline void wr32(uint32_t off, uint32_t val) {
    if (gDpu.mmio) gDpu.mmio[off / 4u] = val;
}

inline void dsb() {
    __asm__ volatile("dsb sy" ::: "memory");
}

void vblankApplyHw(bool enable) {
    if (!gDpu.vblankAttached || !gDpu.mmio) return;
    if (__atomic_load_n(&gDpu.vblankFaulted, __ATOMIC_ACQUIRE) != 0u) return;
    const uint32_t curTear = rd32(kIntf1TearIntrEn);
    const uint32_t curMdp = rd32(kMdpIntrEn);
    if (enable) {
        if (gDpu.rdPtrVsyncEnabled) {
            wr32(kIntf1TearIntrClear, kIntf1TearRdPtrBit);
            wr32(kIntf1TearIntrEn, curTear | kIntf1TearRdPtrBit);
        }
        if (gDpu.ppDoneEnabled) {
            wr32(kMdpIntrClear, kMdpIntrPp0DoneBit);
            wr32(kMdpIntrEn, curMdp | kMdpIntrPp0DoneBit);
        }
    } else {
        wr32(kIntf1TearIntrEn, curTear & ~kIntf1TearRdPtrBit);
        wr32(kIntf1TearIntrClear, kIntf1TearRdPtrBit);
        if (gDpu.ppDoneEnabled) {
            wr32(kMdpIntrEn, curMdp & ~kMdpIntrPp0DoneBit);
            wr32(kMdpIntrClear, kMdpIntrPp0DoneBit);
        }
    }
    dsb();
}

void houjiMdssVblankIrq(void *) {
    if (!gDpu.mmio || __atomic_load_n(&gDpu.vblankFaulted, __ATOMIC_ACQUIRE) != 0u) return;
    const uint32_t mdssSt = rd32(kMdssHwIntrStatus);
    if ((mdssSt & kMdssIntrMdpBit) == 0u) {
        if (__atomic_fetch_add(&gDpu.vblankSpurious, 1u, __ATOMIC_RELAXED) > 5000u) {
            __atomic_store_n(&gDpu.vblankFaulted, 1u, __ATOMIC_RELEASE);
            wr32(kIntf1TearIntrEn, rd32(kIntf1TearIntrEn) & ~kIntf1TearRdPtrBit);
            wr32(kIntf1TearIntrClear, kIntf1TearRdPtrBit);
            wr32(kMdpIntrEn, rd32(kMdpIntrEn) & ~kMdpIntrPp0DoneBit);
            wr32(kMdpIntrClear, kMdpIntrPp0DoneBit);
            dsb();
        }
        return;
    }
    const uint32_t tearSt = gDpu.rdPtrVsyncEnabled ? rd32(kIntf1TearIntrStatus) : 0u;
    const uint32_t mdpSt = gDpu.ppDoneEnabled ? rd32(kMdpIntrStatus) : 0u;
    uint32_t ev = 0u;
    if (gDpu.rdPtrVsyncEnabled && (tearSt & kIntf1TearRdPtrBit) != 0u) {
        wr32(kIntf1TearIntrClear, kIntf1TearRdPtrBit);
        ev |= kIrqEvtVblank;
    }
    if (gDpu.ppDoneEnabled && (mdpSt & kMdpIntrPp0DoneBit) != 0u) {
        wr32(kMdpIntrClear, kMdpIntrPp0DoneBit);
        ev |= kIrqEvtPpDone;
    }
    if (ev != 0u) {
        dsb();
        const bool susp = (__atomic_load_n(&gDpu.vblankSuspended, __ATOMIC_ACQUIRE) != 0u) ||
                          (&houji_panel_is_blank && houji_panel_is_blank() != 0);
        if (!susp) {
            if (ev & kIrqEvtVblank) {
                __atomic_store_n(&gDpu.lastVblankAbs, mach_absolute_time(), __ATOMIC_RELEASE);
                gDpu.lastVbTearLine = rd32(kIntfTearLine) & 0xffffu;
                __atomic_fetch_add(&gDpu.vblankIrqs, 1ull, __ATOMIC_RELAXED);
            }
            if (ev & kIrqEvtPpDone) {
                __atomic_fetch_add(&gDpu.ppDoneIrqs, 1ull, __ATOMIC_RELAXED);
            }
            __atomic_fetch_or(&gDpu.pendingIrqEvents, ev, __ATOMIC_RELEASE);
            void (*cb)(void *) = __atomic_load_n(&gDpu.vblankCb, __ATOMIC_ACQUIRE);
            void *ctx = __atomic_load_n(&gDpu.vblankCtx, __ATOMIC_ACQUIRE);
            if (cb) cb(ctx);
        }
        return;
    }
    if (__atomic_fetch_add(&gDpu.vblankSpurious, 1u, __ATOMIC_RELAXED) > 5000u) {
        __atomic_store_n(&gDpu.vblankFaulted, 1u, __ATOMIC_RELEASE);
        wr32(kIntf1TearIntrEn, rd32(kIntf1TearIntrEn) & ~kIntf1TearRdPtrBit);
        wr32(kIntf1TearIntrClear, kIntf1TearRdPtrBit);
        wr32(kMdpIntrEn, rd32(kMdpIntrEn) & ~kMdpIntrPp0DoneBit);
        wr32(kMdpIntrClear, kMdpIntrPp0DoneBit);
        dsb();
    }
}

void restorePipeLinear(unsigned idx) {
    const auto &p = gDpu.pipes[idx];
    const uint32_t base = p.off;
    wr32(base + kSsppSrcSize,         p.srcSize);
    wr32(base + kSsppSrcImgSize,      p.srcImgSize);
    wr32(base + kSsppSrcXy,           p.srcXy);
    wr32(base + kSsppOutSize,         p.outSize);
    wr32(base + kSsppOutXy,           p.outXy);
    wr32(base + kSsppSrc1Addr,        0u);
    wr32(base + kSsppSrc2Addr,        0u);
    wr32(base + kSsppSrc3Addr,        0u);
    wr32(base + kSsppSrcYstride1,     0u);
    wr32(base + kSsppSrcFormat,       p.srcFormat);
    wr32(base + kSsppSrcUnpackPat,    p.unpackPat);
    wr32(base + kSsppUbwcStaticCtrl,  p.ubwcCtrl);
    wr32(base + kSsppFetchConfig,     p.fetchCfg ? p.fetchCfg : kDpuFetchCfgReset);
    wr32(base + kSsppSrcOpMode,       p.opMode);
    wr32(base + kSsppUbwcErrorStatus, kUbwcErrClearBit);
}

void programPipeUbwcFull(unsigned idx, uint32_t iova, const native_dpu::UbwcInfo &ubwc) {
    const auto &p = gDpu.pipes[idx];
    const uint32_t base = p.off;
    const uint32_t srcW = p.srcSize & 0xffffu;
    const uint32_t srcH = (p.srcSize >> 16) & 0xffffu;
    const uint32_t origX = p.srcXy & 0xffffu;
    const uint32_t origY = (p.srcXy >> 16) & 0xffffu;
    // In linear mode, UEFI may offset pipe 1 via SRC0_ADDR + delta instead of SRC_XY.x.
    // UBWC 4.0 requires un-offset base addresses + exact pixel coordinates in SRC_XY.
    const uint32_t ubwcX = origX + (p.delta / 4u);
    const uint32_t reqSize = (srcH << 16) | srcW;

    wr32(base + kSsppSrcSize,         p.srcSize);
    wr32(base + kSsppSrcImgSize,      (gDpu.height << 16) | gDpu.width);
    wr32(base + kSsppSrcXy,           (origY << 16) | (ubwcX & 0xffffu));
    wr32(base + kSsppOutSize,         p.outSize);
    wr32(base + kSsppOutXy,           p.outXy);
    wr32(base + kSsppSrc0Addr,        iova + ubwc.pixelOffset);
    wr32(base + kSsppSrc1Addr,        0u);
    wr32(base + kSsppSrc2Addr,        iova);
    wr32(base + kSsppSrc3Addr,        0u);
    wr32(base + kSsppSrcYstride0,     ubwc.pixelPitch);
    wr32(base + kSsppSrcYstride1,     ubwc.flagPitch);
    wr32(base + kSsppSrcFormat,       (p.srcFormat & ~(3u << 30)) | kUbwcFetchMode);
    wr32(base + kSsppSrcUnpackPat,    kUbwcBgraUnpackWzyx);
    wr32(base + kSsppUbwcStaticCtrl,  kUbwcStaticCtrlRgb40);
    wr32(base + kSsppFetchConfig,     kSsppFetchCfgUbwc);
    wr32(base + kSsppSwPixExtC0Lr,    0u);
    wr32(base + kSsppSwPixExtC0Tb,    0u);
    wr32(base + kSsppSwPixExtC0Req,   reqSize);
    wr32(base + kSsppSwPixExtC1Lr,    0u);
    wr32(base + kSsppSwPixExtC1Tb,    0u);
    wr32(base + kSsppSwPixExtC1Req,   reqSize);
    wr32(base + kSsppSwPixExtC3Lr,    0u);
    wr32(base + kSsppSwPixExtC3Tb,    0u);
    wr32(base + kSsppSwPixExtC3Req,   reqSize);
    wr32(base + kSsppSrcOpMode,       (p.opMode & ~(kMdpOpBwcEn | kMdpOpPeOverride)) | kMdpOpBwcEn | kMdpOpPeOverride);
    wr32(base + kSsppUbwcErrorStatus, kUbwcErrClearBit);
}

bool validUbwcGeometry(uint32_t totalBytes, uint32_t pixelOffset, uint32_t pixelPitch,
                       uint32_t flagPitch, uint64_t right, uint64_t bottom) {
    return totalBytes <= (64u << 20) && pixelOffset >= 4096u && pixelOffset < totalBytes &&
           !(pixelOffset & 4095u) && pixelPitch && pixelPitch <= 0xffffu && !(pixelPitch & 255u) &&
           flagPitch && flagPitch <= 0xffffu && !(flagPitch & 63u) && right && bottom &&
           right <= pixelPitch / 4u && bottom <= (totalBytes - pixelOffset) / pixelPitch &&
           (right + 15u) / 16u <= flagPitch && (bottom + 3u) / 4u <= pixelOffset / flagPitch;
}

bool dpu10Start(void *, uint32_t width, uint32_t height, uint32_t hz) {
    if (!gDpu.mmio) return false;
    if (width) gDpu.width = width;
    if (height) gDpu.height = height;
    if (hz >= 30u && hz <= 240u) gDpu.refreshHz = hz;

    PE_Video video{};
    if (PE_current_console(&video) == 0 && video.v_baseAddr) {
        gDpu.bootPhys = static_cast<uint32_t>(video.v_baseAddr);
        if (video.v_rowBytes) gDpu.bootStride = static_cast<uint32_t>(video.v_rowBytes);
    }
    if (!gDpu.bootPhys) gDpu.bootPhys = 0xFC400000u;

    gDpu.pipeCount = 0;
    gDpu.flushMask = 0;
    for (uint32_t i = 0; i < 4u && gDpu.pipeCount < kMaxPipes; ++i) {
        const uint32_t off = 0x5000u + i * 0x2000u;
        const uint32_t src0 = rd32(off + kSsppSrc0Addr);
        const uint32_t delta = src0 - gDpu.bootPhys;
        if (delta < 0x2000u) {
            auto &p = gDpu.pipes[gDpu.pipeCount];
            const uint32_t yst = rd32(off + kSsppSrcYstride0);
            p.off = off;
            p.delta = delta;
            p.ystHi = yst & 0xffff0000u;
            p.srcSize = rd32(off + kSsppSrcSize);
            p.srcImgSize = rd32(off + kSsppSrcImgSize);
            p.srcXy = rd32(off + kSsppSrcXy);
            p.outSize = rd32(off + kSsppOutSize);
            p.outXy = rd32(off + kSsppOutXy);
            p.src0Addr = src0;
            p.srcFormat = rd32(off + kSsppSrcFormat);
            p.unpackPat = rd32(off + kSsppSrcUnpackPat);
            p.opMode = rd32(off + kSsppSrcOpMode);
            p.ubwcCtrl = rd32(off + kSsppUbwcStaticCtrl);
            p.fetchCfg = rd32(off + kSsppFetchConfig);
            if (gDpu.pipeCount == 0u && (yst & 0xffffu)) gDpu.bootStride = yst & 0xffffu;
            gDpu.flushMask |= (1u << i);
            ++gDpu.pipeCount;
        }
    }
    if (!gDpu.pipeCount || !gDpu.flushMask) {
        IOLog("HOUJI-DPU10: start failed (no active VIG pipes matching bootPhys=0x%x)\n", gDpu.bootPhys);
        return false;
    }

    const uint32_t en0 = rd32(kIntfEn);
    if ((en0 & 1u) == 0u) {
        wr32(kIntfEn, en0 | 1u);
        dsb();
    }

    // Configure global SM8650 MDSS UBWC 4.0 decoder registers (mainline msm_mdss_6x_setup_ubwc)
    // with readback verification & rollback safety.
    gDpu.mdssHwVer = rd32(kMdssHwVersion);
    gDpu.ubwcDecVer = rd32(kMdssUbwcDecHwVer);
    const uint32_t boot144 = rd32(kMdssUbwcStaticReg);
    const uint32_t boot150 = rd32(kMdssUbwcCtrl2Reg);
    const uint32_t boot154 = rd32(kMdssUbwcPredModeReg);
    gDpu.bootUbwcStatic = boot144;
    gDpu.bootUbwcCtrl2 = boot150;
    gDpu.bootUbwcPred = boot154;
    gDpu.ubwcStatic = boot144;
    gDpu.ubwcCtrl2 = boot150;
    gDpu.ubwcPred = boot154;
    gDpu.ubwcReady = false;

    if ((gDpu.ubwcDecVer >> 28) == 4u) {
        // Align with upstream ShengDpu9Backend.cpp: Adreno 740/750 encodes UBWC 4.0 (tag 2),
        // even when MDSS_UBWC_DEC_HW_VERSION reports a 4.3-capable decoder (0x40030001).
        const uint32_t targetCtrl2 = kMdssUbwcCtrl2Target40;
        if (boot144 == kMdssUbwcStaticTarget &&
            boot150 == targetCtrl2 &&
            boot154 == kMdssUbwcPredTarget) {
            gDpu.ubwcReady = true;
        } else {
            wr32(kMdssUbwcStaticReg, kMdssUbwcStaticTarget);
            wr32(kMdssUbwcCtrl2Reg, targetCtrl2);
            wr32(kMdssUbwcPredModeReg, kMdssUbwcPredTarget);
            dsb();
            const uint32_t rb0 = rd32(kMdssUbwcStaticReg);
            const uint32_t rb1 = rd32(kMdssUbwcCtrl2Reg);
            const uint32_t rb2 = rd32(kMdssUbwcPredModeReg);
            if (rb0 == kMdssUbwcStaticTarget && rb1 == targetCtrl2 && rb2 == kMdssUbwcPredTarget) {
                gDpu.ubwcStatic = rb0;
                gDpu.ubwcCtrl2 = rb1;
                gDpu.ubwcPred = rb2;
                gDpu.ubwcReady = true;
            } else {
                wr32(kMdssUbwcStaticReg, boot144);
                wr32(kMdssUbwcCtrl2Reg, boot150);
                wr32(kMdssUbwcPredModeReg, boot154);
                dsb();
            }
        }
    }

    gDpu.started = true;
    gDpu.pipeUbwcActive = false;
    gDpu.autoRefCleared = false;
    __atomic_store_n(&gDpu.liveKey, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gDpu.stagedKey, 0ull, __ATOMIC_RELEASE);
    if (&houji_gpu_set_ubwc_scanout_prop) {
        const uint32_t effMode = gDpu.ubwcReady ? uint32_t(__atomic_load_n(&gUbwcMode, __ATOMIC_ACQUIRE)) : 0u;
        houji_gpu_set_ubwc_scanout_prop(effMode);
    }

    IOLog("HOUJI-DPU10-INIT: hw=0x%x dec=0x%x ubwc_ok=%d reg(144=0x%x->0x%x 150=0x%x->0x%x 154=0x%x->0x%x) pipes=%u mask=0x%x mode=%d vblank=%d\n",
          gDpu.mdssHwVer, gDpu.ubwcDecVer, gDpu.ubwcReady ? 1 : 0,
          boot144, gDpu.ubwcStatic, boot150, gDpu.ubwcCtrl2, boot154, gDpu.ubwcPred,
          gDpu.pipeCount, gDpu.flushMask, __atomic_load_n(&gUbwcMode, __ATOMIC_RELAXED),
          gDpu.vblankAttached ? 1 : 0);
    for (unsigned i = 0; i < gDpu.pipeCount; ++i) {
        const auto &p = gDpu.pipes[i];
        IOLog("HOUJI-DPU10-PIPE[%u]: off=0x%x d=0x%x sz=0x%x img=0x%x sxy=0x%x osz=0x%x oxy=0x%x fmt=0x%x pat=0x%x op=0x%x fc=0x%x\n",
              i, p.off, p.delta, p.srcSize, p.srcImgSize, p.srcXy, p.outSize, p.outXy,
              p.srcFormat, p.unpackPat, p.opMode, p.fetchCfg);
    }
    return true;
}

void dpu10Stop(void *) {
    gDpu.started = false;
    gDpu.pipeUbwcActive = false;
    __atomic_store_n(&gDpu.liveKey, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&gDpu.stagedKey, 0ull, __ATOMIC_RELEASE);
}

bool dpu10CanScanout(void *, const native_dpu::LayerDesc *layers, uint32_t layerCount) {
    if (!gDpu.started || !layers || layerCount != 1u) return false;
    const auto &L = layers[0];
    if (!L.active || !L.iova || L.video.enabled() || L.geom.scaled()) return false;
    if (L.format != native_dpu::kFmtBgra8) return false;
    if (L.ubwc.active) {
        if (!gDpu.ubwcReady) return false;
        return validUbwcGeometry(L.ubwc.totalBytes, L.ubwc.pixelOffset, L.ubwc.pixelPitch,
                                 L.ubwc.flagPitch, gDpu.width, gDpu.height);
    }
    return L.stride >= gDpu.width * 4u;
}

bool dpu10Present(void *, const native_dpu::LayerDesc *layers, uint32_t layerCount,
                  bool fastFlip, uint64_t *outLatchHint) {
    if (!gDpu.started || !gDpu.mmio || !layers || layerCount != 1u || !layers[0].active) return false;
    const auto &L = layers[0];
    if (L.ubwc.active && !gDpu.ubwcReady) return false;

    if (!gDpu.autoRefCleared) {
        wr32(kIntfAutoRef, 0u);
        dsb();
        gDpu.autoRefCleared = true;
    }

    gDpu.flipFc = rd32(kIntfFrameCount);
    if (!gDpu.fcStartValid) {
        gDpu.fcStart = gDpu.flipFc;
        gDpu.fcStartValid = true;
    }
    gDpu.flipVb = __atomic_load_n(&gDpu.vblankIrqs, __ATOMIC_ACQUIRE);
    gDpu.flipStartAbs = mach_absolute_time();

    const bool forceReprogram = (__atomic_exchange_n(&gDpu.needPipeReprogram, 0u, __ATOMIC_ACQ_REL) != 0u);
    if (forceReprogram) {
        if (gDpu.ubwcReady) {
            if (rd32(kMdssUbwcStaticReg) != kMdssUbwcStaticTarget ||
                rd32(kMdssUbwcCtrl2Reg) != kMdssUbwcCtrl2Target40 ||
                rd32(kMdssUbwcPredModeReg) != kMdssUbwcPredTarget) {
                wr32(kMdssUbwcStaticReg, kMdssUbwcStaticTarget);
                wr32(kMdssUbwcCtrl2Reg, kMdssUbwcCtrl2Target40);
                wr32(kMdssUbwcPredModeReg, kMdssUbwcPredTarget);
                dsb();
            }
        }
        gDpu.pipeUbwcActive = false;
    }

    if (L.ubwc.active) {
        if (!forceReprogram && fastFlip && gDpu.pipeUbwcActive) {
            for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
                const uint32_t base = gDpu.pipes[p].off;
                wr32(base + kSsppSrc0Addr, L.iova + L.ubwc.pixelOffset);
                wr32(base + kSsppSrc2Addr, L.iova);
            }
            ++gDpu.fastFlips;
        } else {
            for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
                programPipeUbwcFull(p, L.iova, L.ubwc);
            }
            gDpu.pipeUbwcActive = true;
        }
        ++gDpu.ubwcFlips;
    } else {
        if (gDpu.pipeUbwcActive) {
            for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
                restorePipeLinear(p);
            }
            gDpu.pipeUbwcActive = false;
        } else if (fastFlip) {
            ++gDpu.fastFlips;
        }
        for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
            const uint32_t base = gDpu.pipes[p].off;
            wr32(base + kSsppSrc0Addr, L.iova + gDpu.pipes[p].delta);
            wr32(base + kSsppSrcYstride0, gDpu.pipes[p].ystHi | (L.stride & 0xffffu));
        }
    }

    dsb();
    wr32(kCtlFlush, gDpu.flushMask);
    dsb();
    wr32(kCtlStart, 1u);
    dsb();

    const uint64_t key = L.surface.first ? L.surface.first : L.iova;
    gDpu.stagedSurfKey = L.surface;
    __atomic_store_n(&gDpu.stagedKey, key, __ATOMIC_RELEASE);

    // Observe & W1C clear per-pipe UBWC error status.
    if (gDpu.pipeUbwcActive) {
        for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
            const uint32_t err = rd32(gDpu.pipes[p].off + kSsppUbwcErrorStatus);
            if (err) {
                ++gDpu.ubwcErrors;
                gDpu.lastUbwcErr = err;
                wr32(gDpu.pipes[p].off + kSsppUbwcErrorStatus, kUbwcErrClearBit);
                if (gDpu.ubwcErrLogs < 8u) {
                    ++gDpu.ubwcErrLogs;
                    IOLog("HOUJI-DPU10-UBWC-ERR: pipe=%u err=0x%x flips=%llu fast=%d\n",
                          p, err, (unsigned long long)gDpu.ubwcFlips, fastFlip ? 1 : 0);
                }
            }
        }
    }

    ++gDpu.presents;
    if (outLatchHint) *outLatchHint = gDpu.flipStartAbs;
    return true;
}

bool dpu10PollLatched(void *, uint64_t *outConfirmAbs) {
    if (!gDpu.started || !gDpu.mmio) return true;
    ++gDpu.pollCalls;
    const uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    if (now > gDpu.flipStartAbs) absolutetime_to_nanoseconds(now - gDpu.flipStartAbs, &ns);
    const uint32_t flush = rd32(kCtlFlush);
    const uint32_t startBit = rd32(kCtlStart);
    const uint32_t fc = rd32(kIntfFrameCount);
    const bool blank = (&houji_panel_is_blank && houji_panel_is_blank() != 0);
    const bool ctlBusy = ((flush & gDpu.flushMask) != 0u) || ((startBit & 1u) != 0u);
    const bool useRdPtrLatch = gDpu.vblankAttached && gDpu.rdPtrVsyncEnabled &&
                               __atomic_load_n(&gDpu.vblankFaulted, __ATOMIC_RELAXED) == 0u;
    const uint64_t curVb = __atomic_load_n(&gDpu.vblankIrqs, __ATOMIC_ACQUIRE);
    // In RD_PTR latch mode, CTL_FLUSH/CTL_START clear at the TE edge (RD_PTR) when DPU copies
    // Shadow -> Active and begins the 5.65ms DSI burst; liveKey stays protected until PP0_DONE!
    const bool waitTe = useRdPtrLatch
        ? (!ctlBusy && (curVb == gDpu.flipVb) && (ns < 9500000ull))
        : (!ctlBusy && (fc == gDpu.flipFc) && (ns < 16000000ull));
    if (!blank && (ctlBusy || waitTe)) {
        if (ctlBusy) ++gDpu.pollCtlBusy;
        if (waitTe) ++gDpu.pollWaitTe;
        return false;
    }

    const uint64_t newLive = __atomic_exchange_n(&gDpu.stagedKey, 0ull, __ATOMIC_ACQ_REL);
    const uint64_t oldLive = __atomic_exchange_n(&gDpu.liveKey, newLive, __ATOMIC_ACQ_REL);
    gDpu.liveSurfKey = gDpu.stagedSurfKey;
    ++gDpu.latches;
    gDpu.lastIntfFc = fc;
    gDpu.lastLatchTearLine = rd32(kIntfTearLine) & 0xffffu;
    const uint64_t vbAbs = __atomic_load_n(&gDpu.lastVblankAbs, __ATOMIC_ACQUIRE);
    if (vbAbs && now >= vbAbs) {
        uint64_t dvbNs = 0;
        absolutetime_to_nanoseconds(now - vbAbs, &dvbNs);
        gDpu.lastLatchDeltaVbUs = uint32_t(dvbNs / 1000ull);
    }
    if (outConfirmAbs) *outConfirmAbs = now;
    if (&native_adreno_scanout_released && ((gDpu.busyMode == 1u && newLive) || (oldLive && oldLive != newLive))) {
        native_adreno_scanout_released();
    }
    return true;
}

bool dpu10ScanoutBusy(void *, uint64_t surfaceKey) {
    if (!surfaceKey || gDpu.busyMode == 0u) return false;
    const uint64_t staged = __atomic_load_n(&gDpu.stagedKey, __ATOMIC_ACQUIRE);
    bool busy = (surfaceKey == staged);
    if (!busy && gDpu.busyMode >= 2u) {
        const uint64_t live = __atomic_load_n(&gDpu.liveKey, __ATOMIC_ACQUIRE);
        busy = (surfaceKey == live);
    }
    if (busy) __atomic_fetch_add(&gDpu.scanoutBusyHits, 1ull, __ATOMIC_RELAXED);
    return busy;
}

void dpu10ScanoutReleased(void *) {
    if (&native_adreno_scanout_released) native_adreno_scanout_released();
}

uint32_t dpu10ActiveScanoutKeys(void *, native_dpu::SurfaceKey *outKeys, uint32_t maxKeys) {
    if (!outKeys || !maxKeys) return 0u;
    if (!__atomic_load_n(&gDpu.liveKey, __ATOMIC_ACQUIRE)) return 0u;
    outKeys[0] = gDpu.liveSurfKey;
    return 1u;
}

const NativeDpuBackendOps gHoujiDpu10Ops = {
    native_dpu::kBackendAbiVersion,
    sizeof(NativeDpuBackendOps),
    native_dpu::kCapUbwcDirect |
        native_dpu::kCapUbwcCompanion |
        native_dpu::kCapFastFlip |
        native_dpu::kCapSmmuLeafAudit,
    "sm8650-dpu10-houji",
    &gDpu,
    dpu10Start,
    dpu10Stop,
    dpu10CanScanout,
    dpu10Present,
    nullptr,
    dpu10PollLatched,
    nullptr, // delegate to NativeLegacyDisplay OPT-E1 native_adreno_surface_fence
    dpu10ScanoutBusy,
    dpu10ScanoutReleased,
    dpu10ActiveScanoutKeys,
    nullptr,
    nullptr,
    nullptr,
};

bool ubwcStoreEntry(uint64_t physical, IOMemoryDescriptor *compDesc, uint32_t totalBytes,
                    uint32_t pixelOffset, uint32_t pixelPitch, uint32_t flagPitch) {
    if (!physical || (physical & 4095u) || !gUbwcLock ||
        !validUbwcGeometry(totalBytes, pixelOffset, pixelPitch, flagPitch, pixelPitch / 4u, 1u))
        return false;
    bool ok = false;
    bool addedComp = false;
    IOMemoryDescriptor *replacedComp = nullptr;
    IOLockLock(gUbwcLock);
    int emptyIdx = -1;
    bool matched = false;
    for (unsigned i = 0; i < kUbwcMaxEntries; ++i) {
        auto &e = gUbwcEntries[i];
        if (!e.physical) {
            if (emptyIdx < 0) emptyIdx = int(i);
            continue;
        }
        if (e.physical != physical) {
            if (compDesc && e.compDesc == compDesc) { matched = true; break; }
            continue;
        }
        matched = true;
        if (e.compDesc == compDesc && e.totalBytes == totalBytes &&
            e.pixelOffset == pixelOffset && e.pixelPitch == pixelPitch &&
            e.flagPitch == flagPitch && e.users != UINT32_MAX) {
            if (!e.compDesc) ++e.users;
            ok = true;
        } else if (compDesc) {
            // Re-promotion after rotation/reallocation: atomically replace stale companion for this anchor.
            replacedComp = e.compDesc;
            e = {physical, compDesc, totalBytes, pixelOffset, pixelPitch, flagPitch, 1u};
            if (!replacedComp) __atomic_fetch_add(&gUbwcCompCount, 1u, __ATOMIC_RELEASE);
            addedComp = true;
            ok = true;
        }
        break;
    }
    if (!matched && emptyIdx >= 0) {
        auto &e = gUbwcEntries[emptyIdx];
        e = {physical, compDesc, totalBytes, pixelOffset, pixelPitch, flagPitch, 1u};
        ++gUbwcEntryCount;
        if (compDesc) {
            __atomic_fetch_add(&gUbwcCompCount, 1u, __ATOMIC_RELEASE);
            addedComp = true;
        }
        ok = true;
    }
    IOLockUnlock(gUbwcLock);
    if (addedComp && compDesc) compDesc->retain();
    if (ok && compDesc) {
        static uint32_t sUbwcStoreLogs = 0;
        if (sUbwcStoreLogs < 16u) {
            ++sUbwcStoreLogs;
            IOLog("HOUJI-DPU10: ubwcStore#%u anchor=0x%llx comp=%p replaced=%p bytes=%u off=%u pp=%u fp=%u cnt=%u\n",
                  sUbwcStoreLogs, physical, compDesc, replacedComp, totalBytes, pixelOffset, pixelPitch, flagPitch,
                  __atomic_load_n(&gUbwcCompCount, __ATOMIC_ACQUIRE));
        }
    }
    if (replacedComp) replacedComp->release();
    return ok;
}

int houjiUbwcModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int val = gDpu.ubwcReady ? int(__atomic_load_n(&gUbwcMode, __ATOMIC_ACQUIRE)) : 0;
    const int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    if (val > 0 && !gDpu.ubwcReady) return ENOTSUP;
    __atomic_store_n(&gUbwcMode, int32_t(val), __ATOMIC_RELEASE);
    if (&houji_gpu_set_ubwc_scanout_prop) houji_gpu_set_ubwc_scanout_prop(uint32_t(val));
    IOLog("HOUJI-DPU10: kern.unixnu_dpu_ubwc_scanout -> %d\n", val);
    return 0;
}

struct sysctl_oid gUbwcModeOid;

} // namespace

extern "C" {

void sheng_gpu_note_display_wait(void) {
    if (&houji_dvfs_display_wait) houji_dvfs_display_wait();
}

void sheng_display_standby_notify(bool) {}
void sheng_display_standby_wait_awake(void) {}

int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) {
    if (!gDpu.vblankAttached) return -1;
    __atomic_store_n(&gDpu.vblankCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gDpu.vblankCb, cb, __ATOMIC_RELEASE);
    return 0;
}

void sheng_dpu_vblank_arm(bool enable) {
    if (!gDpu.vblankAttached) return;
    const uint32_t want = enable ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gDpu.vblankWanted, want, __ATOMIC_ACQ_REL);
    if (prev == want) return;
    if (__atomic_load_n(&gDpu.vblankSuspended, __ATOMIC_ACQUIRE) == 0u) {
        vblankApplyHw(enable);
    }
}

uint64_t sheng_dpu_vblank_last_abs(void) {
    return __atomic_load_n(&gDpu.lastVblankAbs, __ATOMIC_ACQUIRE);
}

void houji_dpu_vblank_suspend(int blank) {
    if (!gDpu.vblankAttached) return;
    const uint32_t susp = blank ? 1u : 0u;
    __atomic_store_n(&gDpu.vblankSuspended, susp, __ATOMIC_RELEASE);
    if (susp) {
        vblankApplyHw(false);
    } else {
        __atomic_store_n(&gDpu.needPipeReprogram, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gDpu.vblankWanted, __ATOMIC_ACQUIRE) != 0u) {
            vblankApplyHw(true);
        }
    }
}

uint64_t houji_dpu_vblank_count(void) {
    return __atomic_load_n(&gDpu.vblankIrqs, __ATOMIC_RELAXED);
}

uint32_t houji_dpu_take_irq_events(void) {
    return __atomic_exchange_n(&gDpu.pendingIrqEvents, 0u, __ATOMIC_ACQ_REL);
}

bool houji_dpu_pp_done_active(void) {
    return gDpu.vblankAttached && gDpu.ppDoneEnabled &&
           __atomic_load_n(&gDpu.vblankFaulted, __ATOMIC_RELAXED) == 0u &&
           __atomic_load_n(&gDpu.ppDoneIrqs, __ATOMIC_RELAXED) >= 4ull;
}

bool houji_dpu_rdptr_vsync_enabled(void) {
    return gDpu.vblankAttached && gDpu.rdPtrVsyncEnabled &&
           __atomic_load_n(&gDpu.vblankFaulted, __ATOMIC_RELAXED) == 0u;
}

void houji_dpu_on_pp_done(void) {
    const uint64_t prev = __atomic_exchange_n(&gDpu.liveKey, 0ull, __ATOMIC_ACQ_REL);
    if (prev && &native_adreno_scanout_released) {
        native_adreno_scanout_released();
    }
}

uint64_t houji_dpu_ubwc_flips(void) {
    return gDpu.ubwcFlips;
}

uint32_t houji_dpu_ubwc_errors(void) {
    return gDpu.ubwcErrors;
}

uint32_t houji_dpu_ubwc_scanout_mode(void) {
    return gDpu.ubwcReady ? uint32_t(__atomic_load_n(&gUbwcMode, __ATOMIC_ACQUIRE)) : 0u;
}

void houji_dpu10_log_summary(bool includePipes) {
    (void)includePipes;
    IOLog("HOUJI-DPU10-DIAG: ubwc_ok=%d mode=%d vb=%d pp=%llu polls=%llu\n",
          gDpu.ubwcReady ? 1 : 0, int(__atomic_load_n(&gUbwcMode, __ATOMIC_RELAXED)),
          gDpu.vblankAttached ? 1 : 0,
          (unsigned long long)__atomic_load_n(&gDpu.ppDoneIrqs, __ATOMIC_RELAXED),
          (unsigned long long)gDpu.pollCalls);
}

void houji_dpu10_wait_idle(uint64_t maxUs) {
    if (!gDpu.mmio || !gDpu.flushMask || !gDpu.autoRefCleared) return;
    if (&houji_panel_is_blank && houji_panel_is_blank()) return;
    uint64_t budget = 0;
    nanoseconds_to_absolutetime(maxUs * 1000ULL, &budget);
    const uint64_t deadline = mach_absolute_time() + budget;
    while (mach_absolute_time() < deadline) {
        const uint32_t fl = rd32(kCtlFlush);
        const uint32_t st = rd32(kCtlStart);
        const uint32_t wr = rd32(kIntfTearLine) & 0xffffu;
        if (((fl & gDpu.flushMask) == 0u) && ((st & 1u) == 0u) && (wr >= 2670u)) break;
        IODelay(100);
    }
}

void houji_dpu10_flip_boot(uint32_t physAddr, uint32_t stride) {
    if (!gDpu.mmio || !gDpu.pipeCount || !gDpu.flushMask) return;
    if (!gDpu.autoRefCleared) {
        wr32(kIntfAutoRef, 0u);
        dsb();
        gDpu.autoRefCleared = true;
    }
    if (gDpu.pipeUbwcActive) {
        for (unsigned p = 0; p < gDpu.pipeCount; ++p) restorePipeLinear(p);
        gDpu.pipeUbwcActive = false;
    }
    __atomic_store_n(&gDpu.stagedKey, 0ull, __ATOMIC_RELEASE);
    const uint64_t prev = __atomic_exchange_n(&gDpu.liveKey, 0ull, __ATOMIC_ACQ_REL);
    for (unsigned p = 0; p < gDpu.pipeCount; ++p) {
        wr32(gDpu.pipes[p].off + kSsppSrc0Addr, physAddr + gDpu.pipes[p].delta);
        wr32(gDpu.pipes[p].off + kSsppSrcYstride0, gDpu.pipes[p].ystHi | (stride & 0xffffu));
    }
    dsb();
    wr32(kCtlFlush, gDpu.flushMask);
    dsb();
    wr32(kCtlStart, 1u);
    dsb();
    if (prev && &native_adreno_scanout_released) native_adreno_scanout_released();
}

bool native_dpu_ubwc_ready(void) {
    return __atomic_load_n(&gDpu.ubwcReady, __ATOMIC_ACQUIRE);
}

bool native_adreno_dpu_ubwc_ready(void) {
    return native_dpu_ubwc_ready();
}

void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) {
    if (slot < kScanoutMaxSlots) __atomic_store_n(&gScanoutSlotPa[slot], physical, __ATOMIC_RELEASE);
}

bool native_adreno_is_dpu_scanout_surface(uint64_t first_pa) {
    if (!first_pa) return false;
    for (unsigned i = 0; i < kScanoutMaxSlots; ++i) {
        if (__atomic_load_n(&gScanoutSlotPa[i], __ATOMIC_ACQUIRE) == first_pa) return true;
    }
    return false;
}

bool native_adreno_note_ubwc_surface(uint64_t first_pa, uint32_t bytes,
                                     uint32_t m0, uint32_t m1, uint32_t m2) {
    return ubwcStoreEntry(first_pa, nullptr, bytes, m0, m1, m2);
}

bool native_adreno_note_ubwc_companion(uint64_t anchor_pa, void *companion_desc,
                                       uint32_t bytes, uint32_t m0, uint32_t m1, uint32_t m2) {
    return companion_desc && ubwcStoreEntry(anchor_pa, static_cast<IOMemoryDescriptor *>(companion_desc),
                                            bytes, m0, m1, m2);
}

void native_adreno_clear_ubwc_surface(uint64_t first_pa) {
    if (!first_pa || !gUbwcLock) return;
    IOLockLock(gUbwcLock);
    for (auto &e : gUbwcEntries) {
        if (e.physical == first_pa && !e.compDesc && e.users) {
            if (!--e.users) { e = {}; if (gUbwcEntryCount) --gUbwcEntryCount; }
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
}

void native_adreno_clear_ubwc_by_companion(void *companion_desc) {
    if (!companion_desc || !gUbwcLock) return;
    bool found = false;
    uint64_t clearedPa = 0;
    IOLockLock(gUbwcLock);
    for (auto &e : gUbwcEntries) {
        if (e.compDesc == companion_desc) {
            clearedPa = e.physical;
            e = {};
            if (gUbwcEntryCount) --gUbwcEntryCount;
            __atomic_fetch_sub(&gUbwcCompCount, 1u, __ATOMIC_RELEASE);
            found = true;
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
    if (found) {
        static uint32_t sUbwcClearLogs = 0;
        if (sUbwcClearLogs < 16u) {
            ++sUbwcClearLogs;
            IOLog("HOUJI-DPU10: ubwcClear#%u anchor=0x%llx comp=%p cnt=%u\n",
                  sUbwcClearLogs, clearedPa, companion_desc,
                  __atomic_load_n(&gUbwcCompCount, __ATOMIC_ACQUIRE));
        }
        static_cast<IOMemoryDescriptor *>(companion_desc)->release();
    }
}

void native_adreno_invalidate_ubwc_companion_for_anchor(uint64_t anchor_pa) {
    if (!anchor_pa || !__atomic_load_n(&gUbwcCompCount, __ATOMIC_ACQUIRE) || !gUbwcLock) return;
    IOMemoryDescriptor *oldComp = nullptr;
    IOLockLock(gUbwcLock);
    for (auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa && e.compDesc) {
            oldComp = e.compDesc;
            e = {};
            if (gUbwcEntryCount) --gUbwcEntryCount;
            __atomic_fetch_sub(&gUbwcCompCount, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
    if (oldComp) {
        oldComp->release();
        static uint32_t sInvLogs = 0;
        if (sInvLogs < 16u) {
            ++sInvLogs;
            IOLog("HOUJI-DPU10-UBWC: auto-cleared companion for linear anchor pa=0x%llx\n",
                  (unsigned long long)anchor_pa);
        }
    }
}

bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
                                      uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
                                      uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) {
    if (out_comp) *out_comp = nullptr;
    if (!anchor_pa || !gUbwcLock) return false;
    bool found = false;
    IOMemoryDescriptor *comp = nullptr;
    uint32_t total = 0, off = 0, pitch = 0, flag = 0;
    IOLockLock(gUbwcLock);
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa) {
            comp = e.compDesc;
            total = e.totalBytes;
            off = e.pixelOffset;
            pitch = e.pixelPitch;
            flag = e.flagPitch;
            if (comp) comp->retain();
            found = true;
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
    if (!found) return false;
    if (comp) {
        if (comp->prepare() != kIOReturnSuccess) {
            comp->release();
            return false;
        }
    }
    if (out_comp) *out_comp = comp;
    if (out_total_bytes) *out_total_bytes = total;
    if (out_pixel_offset) *out_pixel_offset = off;
    if (out_pixel_pitch) *out_pixel_pitch = pitch;
    if (out_flag_pitch) *out_flag_pitch = flag;
    return true;
}

bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc, bool cur_active) {
    if (!anchor_pa || !gUbwcLock) return !cur_active;
    bool found = false;
    const IOMemoryDescriptor *cur = nullptr;
    IOLockLock(gUbwcLock);
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa) {
            found = true;
            cur = e.compDesc;
            break;
        }
    }
    IOLockUnlock(gUbwcLock);
    return (found == cur_active) && (!found || cur == comp_desc);
}

void houji_dpu10_backend_probe(void) {
    if (!gUbwcLock) gUbwcLock = IOLockAlloc();
    if (!gDpu.mmio) {
        if (IODeviceMemory *mem = IODeviceMemory::withRange(kMdssPhysBase, kMdssMapBytes)) {
            gDpu.mmioMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
            mem->release();
        }
        if (gDpu.mmioMap) {
            gDpu.mmio = reinterpret_cast<volatile uint32_t *>(gDpu.mmioMap->getVirtualAddress());
        }
    }

    unsigned ubwcMode = 2u;
    if (PE_parse_boot_argn("dpu-ubwc", &ubwcMode, sizeof(ubwcMode)) && ubwcMode <= 2u) {
        __atomic_store_n(&gUbwcMode, int32_t(ubwcMode), __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gUbwcMode, 2, __ATOMIC_RELEASE);
    }
    unsigned bMode = 2u;
    if (PE_parse_boot_argn("dpu-busy-mode", &bMode, sizeof(bMode)) && bMode <= 2u) {
        gDpu.busyMode = bMode;
    }
    unsigned ppEn = 1u;
    PE_parse_boot_argn("dpu-pp-irq", &ppEn, sizeof(ppEn));
    gDpu.ppDoneEnabled = (ppEn != 0u);
    unsigned rdVs = 1u;
    PE_parse_boot_argn("houji-rdptr-vsync", &rdVs, sizeof(rdVs));
    gDpu.rdPtrVsyncEnabled = (rdVs != 0u);

    if (!gSysctlsRegistered) {
        gUbwcModeOid.oid_parent = &sysctl__kern_children;
        gUbwcModeOid.oid_number = OID_AUTO;
        gUbwcModeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gUbwcModeOid.oid_name = "unixnu_dpu_ubwc_scanout";
        gUbwcModeOid.oid_handler = houjiUbwcModeSysctl;
        gUbwcModeOid.oid_fmt = "I";
        gUbwcModeOid.oid_descr = "SM8650 DPU UBWC 4.0 direct scanout mode (0=off, 1=apps, 2=all)";
        gUbwcModeOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gUbwcModeOid);
        gSysctlsRegistered = true;
    }

    // Attach SM8650 Hardware DPU VBlank IRQ (GIC_SPI 83 -> INTID 115, INTF1_TEAR_INTR bit 2 RD_PTR).
    unsigned hwVb = 1u;
    PE_parse_boot_argn("gop-hw-vblank", &hwVb, sizeof(hwVb));
    if (hwVb && gDpu.mmio && &armcpu_spi_attach && !gDpu.vblankAttached) {
        const uint32_t mdssSt = rd32(kMdssHwIntrStatus);
        const uint32_t mdpEn = rd32(kMdpIntrEn);
        const uint32_t mdp2En = rd32(kMdpIntr2En);
        const uint32_t intf1En = rd32(kIntfIntrEn);
        const uint32_t tearEn = rd32(kIntf1TearIntrEn);
        const uint32_t tearSt = rd32(kIntf1TearIntrStatus);
        IOLog("HOUJI-DPU10-IRQ-AUDIT: mdssSt=0x%x mdpEn=0x%x mdp2En=0x%x intf1En=0x%x tearEn=0x%x tearSt=0x%x\n",
              mdssSt, mdpEn, mdp2En, intf1En, tearEn, tearSt);
        // Only attach level-triggered GIC SPI 83 when no non-MDP MDSS source is stuck asserted.
        if ((mdssSt & ~kMdssIntrMdpBit) == 0u && mdpEn == 0u && mdp2En == 0u && intf1En == 0u) {
            wr32(kIntf1TearIntrEn, tearEn & ~kIntf1TearRdPtrBit);
            wr32(kIntf1TearIntrClear, 0xffffffffu);
            dsb();
            uint32_t cpu = 0;
            uint64_t aff = 0;
            const IOReturn rc = armcpu_spi_attach(kMdssGicIntId, false, houjiMdssVblankIrq, nullptr, &cpu, &aff);
            if (rc == kIOReturnSuccess) {
                gDpu.vblankAttached = true;
                IOLog("HOUJI-DPU10-VBLANK: attached GIC SPI 83 (INTID %u, cpu=%u, INTF1_TEAR RD_PTR)\n",
                      kMdssGicIntId, cpu);
            } else {
                IOLog("HOUJI-DPU10-VBLANK: armcpu_spi_attach(%u) failed rc=0x%x\n", kMdssGicIntId, rc);
            }
        } else {
            IOLog("HOUJI-DPU10-VBLANK: skipped attach due to active UEFI MDSS/MDP IRQ bits\n");
        }
    }

    unsigned dpu10En = 1u;
    PE_parse_boot_argn("dpu10", &dpu10En, sizeof(dpu10En));
    unsigned scanout = 0u;
    if (dpu10En && PE_parse_boot_argn("dpu-scanout", &scanout, sizeof(scanout)) && scanout >= 2u &&
        &native_dpu_register_backend) {
        const int rc = native_dpu_register_backend(&gHoujiDpu10Ops);
        IOLog("HOUJI-DPU10: registered NativeDpuBackendOps rc=%d\n", rc);
    }
}

} // extern "C"
