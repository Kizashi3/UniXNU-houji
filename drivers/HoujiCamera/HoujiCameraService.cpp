/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) Dual-IFE (IFE-Lite0 @ 0x0accb000 + IFE-Lite1 @ 0x0acd0000)
 * zero-copy triple-buffered camera streaming IOService + IOUserClient.
 * Lock order (strictly deadlock-free): pipes_[0].pipeLock -> pipes_[1].pipeLock -> busLock_ -> ctrlLock. */
#include "HoujiCameraService.h"
#include "HoujiCameraRegs.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <string.h>

extern "C" {
#include "HoujiSmmuBypass.h"
void houji_hw_lock(void);
void houji_hw_unlock(void);
uint64_t mach_absolute_time(void);
}

namespace HoujiCam {
namespace {

uint32_t smmuRd(void *ctx, uint32_t off) { return rd32(reinterpret_cast<uintptr_t>(ctx), off); }
void smmuWr(void *ctx, uint32_t off, uint32_t val) { wr32(reinterpret_cast<uintptr_t>(ctx), off, val); }

void cleanInvCache(const void *ptr, uint32_t len)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

CamBusId camBus(CamId id)
{
    static const CamBusId kBus[kCamCount] = { kBusCci0M1, kBusFrontSw, kBusCci1M0, kBusCci0M0 };
    return (id < kCamCount) ? kBus[id] : kBusCci0M0;
}

uint8_t camEepromAddr(CamId id)
{
    static const uint8_t kEep[kCamCount] = { 0x51u, 0x51u, 0x50u, 0x54u };
    return (id < kCamCount) ? kEep[id] : 0x50u;
}

uint16_t be16(const uint8_t *p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

CameraEngine gEngine;

} // namespace

CameraEngine &sharedEngine() { return gEngine; }

bool CameraEngine::allocSlots()
{
    if (slotCount_ >= 2u) return true;
    for (uint32_t i = 0; i < HOUJI_CAM_SLOT_COUNT; ++i) {
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            HOUJI_CAM_SLOT_BYTES, 0x000000fffffff000ULL);
        if (!d) break;
        if (d->prepare() != kIOReturnSuccess) { d->release(); break; }
        IOByteCount segLen = 0;
        const uint64_t pa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        uint8_t *va = static_cast<uint8_t *>(d->getBytesNoCopy());
        if (!pa || !va || segLen < HOUJI_CAM_SLOT_BYTES || (pa & 0xffULL) != 0ULL || (pa >> 40) != 0ULL) {
            d->complete();
            d->release();
            break;
        }
        slots_[slotCount_].desc = d;
        slots_[slotCount_].va   = va;
        slots_[slotCount_].pa   = pa;
        slotCount_++;
    }
    if (slotCount_ >= 4u) {
        const uint32_t half = slotCount_ / 2u;
        pipes_[0].slotBase = 0u;   pipes_[0].slotCnt = half;
        pipes_[1].slotBase = half; pipes_[1].slotCnt = slotCount_ - half;
    } else {
        pipes_[0].slotBase = 0u; pipes_[0].slotCnt = slotCount_;
        pipes_[1].slotBase = 0u; pipes_[1].slotCnt = 0u;
    }
    IOLog("HOUJI-CAM: DMA pool ready slots=%u x %u MiB (p0=%u@%u p1=%u@%u)\n",
          slotCount_, HOUJI_CAM_SLOT_BYTES >> 20,
          pipes_[0].slotCnt, pipes_[0].slotBase,
          pipes_[1].slotCnt, pipes_[1].slotBase);
    return slotCount_ >= 2u;
}

bool CameraEngine::init()
{
    if (!busLock_) busLock_ = IOLockAlloc();
    if (!busLock_) return false;
    for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
        pipes_[i].pipeIdx = i;
        if (!pipes_[i].pipeLock) pipes_[i].pipeLock = IOLockAlloc();
        if (!pipes_[i].ctrlLock) pipes_[i].ctrlLock = IOLockAlloc();
        if (!pipes_[i].pipeLock || !pipes_[i].ctrlLock) return false;
    }
    if (!tables_.isLoaded() && !tables_.load()) return false;
    return allocSlots();
}

bool CameraEngine::ensureSubsystemUpLocked()
{
    if (subsysUp_) return true;
    if (!pwr_.initSubsystem() || (!bus_.initCci(true) && !bus_.initCci(false))) {
        bus_.shutdown();
        pwr_.shutdownSubsystem();
        return false;
    }
    subsysUp_ = true;
    return true;
}

void CameraEngine::teardownSubsystemIfIdleLocked()
{
    if (pipes_[0].streaming || pipes_[1].streaming || !subsysUp_) return;
    for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
        unmapMmio(pipes_[i].ife);
    }
    pwr_.disableIfeLiteClocks();
    bus_.shutdown();
    pwr_.shutdownSubsystem();
    subsysUp_ = false;
}

bool CameraEngine::setupSmmuBypassLocked()
{
    if (smmuReady_) return true;
    if (!smmu_.va && !mapMmio(kSmmuBase, kSmmuSize, smmu_)) return false;
    const struct houji_smmu_io io = { reinterpret_cast<void *>(smmu_.va), smmuRd, smmuWr };
    static const uint16_t kSids[2] = { kCamIfeSid0, kCamIfeSid1 };
    for (uint16_t sid : kSids) {
        houji_hw_lock();
        struct houji_smmu_plan plan = houji_smmu_plan_bypass(&io, sid, slots_[0].pa, HOUJI_CAM_SLOT_BYTES);
        const char *err = houji_smmu_configure_bypass(&io, &plan, sid);
        houji_hw_unlock();
        if (err) {
            IOLog("HOUJI-CAM: SMMU sid=0x%04x fail: %s\n", sid, err);
            return false;
        }
    }
    smmuReady_ = true;
    return true;
}

bool CameraEngine::resetAndArmCsidVfeLocked(PipeState &p, uint64_t pa0, uint32_t frameBytes,
                                           uint32_t rxCfg0, uint32_t rxCfg1, uint8_t dt)
{
    if (!p.ife.va) return false;
    const uintptr_t va = p.ife.va;

    static constexpr struct { uint16_t off; uint32_t val; } kPre[] = {
        { kCsidTopIrqMask, 0u }, { kCsidRxIrqMask, 0u }, { kCsidRdi0IrqMask, 0u }, { kCsidBufDoneIrqMask, 0u },
        { kCsidTopIrqClear, ~0u }, { kCsidRxIrqClear, ~0u }, { kCsidRdi0IrqClear, ~0u }, { kCsidBufDoneIrqClear, ~0u },
        { kCsidIrqCmd, 1u }, { kCsidRstCfg, (1u << 4) | 1u }, { kCsidRstCmd, (1u << 0) | (1u << 2) },
    };
    for (const auto &r : kPre) wr32(va, r.off, r.val);
    bool rstOk = false;
    for (unsigned i = 0; i < 400u; ++i) {
        if (rd32(va, kCsidTopIrqStatus) & kCsidTopRstDone) { rstOk = true; break; }
        IODelay(50);
    }
    wr32(va, kCsidTopIrqClear, ~0u);
    wr32(va, kCsidIrqCmd, 1u);
    if (!rstOk) {
        IOLog("HOUJI-CAM: CSID-Lite%u reset timeout\n", p.pipeIdx);
        return false;
    }

    static constexpr struct { uint16_t off; uint32_t val; } kArm[] = {
        { kCsidTopIrqMask, 0x0fffffffu }, { kCsidBufDoneIrqMask, kCsidBufDoneRdi0 },
        { kVfeTopIrqMask0, 1u }, { kVfeBusIrqMask0, ~0u }, { kVfeBusIrqClear0, ~0u }, { kVfeBusIrqCmd, 1u },
        { kVfeTopIrqClear0, ~0u }, { kVfeTopIrqCmd, 1u }, { kVfeBusCgcOverride, 1u },
        { kVfeBusWm0ImageCfg0, 0xffffu }, { kVfeBusWm0ImageCfg2, 0xffffu }, { kVfeBusWm0PackerCfg, 0u },
        { kVfeBusWm0IrqSubPer, 0u }, { kVfeBusWm0IrqSubPat, 1u }, { kVfeBusWm0MmuPrefCfg, 1u },
        { kVfeBusWm0MmuPrefMax, ~0u }, { kVfeBusWm0DbgCfg, 0xb00u },
    };
    for (const auto &r : kArm) wr32(va, r.off, r.val);
    wr32(va, kVfeBusWm0ImageAddr, static_cast<uint32_t>(pa0 >> 8));
    wr32(va, kVfeBusWm0AddrOffset, static_cast<uint32_t>(pa0 & 0xffu));
    wr32(va, kVfeBusWm0FrameIncr, (frameBytes + 255u) >> 8);
    wr32(va, kVfeBusWm0Cfg, kVfeWmCfgEn | kVfeWmCfgFrameMode);
    wr32(va, kCsidRxCfg0, rxCfg0);
    wr32(va, kCsidRxCfg1, rxCfg1);

    const uint32_t rdi0Cfg0 = (1u << 5) | (1u << 6) | (1u << 8) | (0xfu << 12) | (static_cast<uint32_t>(dt) << 16);
    wr32(va, kCsidRdi0Cfg0, rdi0Cfg0);
    wr32(va, kCsidRdi0Cfg1, 1u << 15);
    wr32(va, kCsidRdi0ErrRecCfg0, 0x9u);
    wr32(va, kCsidRdi0Ctrl, 0u);
    wr32(va, kCsidRdi0Cfg0, rdi0Cfg0 | (1u << 31));

    static constexpr struct { uint16_t off; uint32_t val; } kPost[] = {
        { kCsidRxIrqMask, 0x0fffffffu }, { kCsidRdi0IrqMask, 0x3fffffffu },
        { kCsidBufDoneIrqClear, ~0u }, { kCsidRdi0IrqClear, ~0u }, { kCsidRxIrqClear, ~0u },
        { kCsidTopIrqClear, ~0u }, { kCsidIrqCmd, 1u },
        { kCsidRupAupCmd, kCsidRupRdi0 | kCsidAupRdi0 }, { kCsidRdi0Ctrl, 1u },
    };
    for (const auto &r : kPost) wr32(va, r.off, r.val);
    return true;
}

void CameraEngine::stopCsidVfeLocked(PipeState &p)
{
    if (!p.ife.va) return;
    const uintptr_t va = p.ife.va;
    static constexpr uint16_t kZero[] = {
        kCsidRdi0Ctrl, kCsidRdi0Cfg0, kCsidRxCfg0, kCsidTopIrqMask,
        kCsidBufDoneIrqMask, kVfeBusIrqMask0, kVfeTopIrqMask0, kVfeBusWm0Cfg,
    };
    for (uint16_t off : kZero) wr32(va, off, 0u);
    wr32(va, kCsidTopIrqClear, ~0u);
    wr32(va, kCsidIrqCmd, 1u);
    wr32(va, kCsidRstCfg, (1u << 4) | 1u);
    wr32(va, kCsidRstCmd, (1u << 0) | (1u << 2));
    for (unsigned i = 0; i < 200u && !(rd32(va, kCsidTopIrqStatus) & kCsidTopRstDone); ++i) IODelay(50);
    wr32(va, kCsidTopIrqClear, ~0u);
    wr32(va, kCsidIrqCmd, 1u);
}

void CameraEngine::getCaps(HoujiCamCaps &out)
{
    memset(&out, 0, sizeof(out));
    out.abiVersion   = HOUJI_CAM_ABI_VERSION;
    out.camCount     = kCamCount;
    out.slotCount    = slotCount_;
    out.slotBytes    = HOUJI_CAM_SLOT_BYTES;
    out.tablesLoaded = tables_.isLoaded() ? 1u : 0u;
    const bool anyOn = pipes_[0].streaming || pipes_[1].streaming;
    const PipeState &lead = pipes_[0].streaming ? pipes_[0] : pipes_[1];
    out.activeCam    = anyOn ? static_cast<uint8_t>(lead.activeCam) : 0xffu;
    out.activeMode   = anyOn ? static_cast<uint8_t>(lead.activeMode) : 0u;
    out.streaming    = anyOn ? 1u : 0u;

    for (unsigned c = 0; c < kCamCount; ++c) {
        const CamTblCamera *src = tables_.camera(static_cast<CamId>(c));
        if (!src) continue;
        HoujiCamInfo &dst = out.cams[c];
        dst.camId      = src->camId;
        dst.phyIdx     = src->phyIdx;
        dst.bayerOrder = src->bayerOrder;
        dst.modeCount  = static_cast<uint8_t>(src->modeCount);
        dst.chipId     = src->chipIdExpect;
        dst.hasAf      = (c == kCamWide || c == kCamTele) ? 1u : 0u;
        dst.hasOis     = (c == kCamTele) ? 1u : 0u;
        for (unsigned m = 0; m < src->modeCount && m < HOUJI_CAM_MAX_MODES; ++m) {
            const CamTblMode &sm = src->modes[m];
            HoujiCamModeDesc &dm = dst.modes[m];
            dm.origIdx       = sm.origIdx;
            dm.width         = sm.width;
            dm.height        = sm.height;
            dm.fpsX10        = sm.fpsX10;
            dm.lineLenPclk   = sm.lineLenPclk;
            dm.frameLenLines = sm.frameLenLines;
            dm.dt            = sm.dt;
            dm.bpp           = sm.bpp;
            dm.isCphy        = sm.isCphy;
            dm.opPixelClkHz  = sm.opPixelClkHz;
        }
    }
}

bool CameraEngine::readEepromPoweredLocked(CamId cam, HoujiCamEeprom &out)
{
    memset(&out, 0, sizeof(out));
    if (cam >= kCamCount) return false;
    if (eepCached_[cam]) {
        out = eepCache_[cam];
        return out.valid != 0u;
    }
    const CamBusId busId = camBus(cam);
    uint8_t hdr[0x65] = {};
    const uint8_t eepAddr = camEepromAddr(cam);
    if (bus_.readBlock16(busId, eepAddr, 0x0000u, hdr, sizeof(hdr)) &&
        bus_.readBlock16(busId, eepAddr, 0x0065u, out.lscRaw, HOUJI_CAM_LSC_RAW_BYTES)) {
        out.camId    = static_cast<uint8_t>(cam);
        out.valid    = (hdr[0x00] == 0x01u) ? 1u : 0u;
        out.vendorId = hdr[0x01];
        out.afMacro  = be16(hdr + 0x2D);
        out.afMid    = be16(hdr + 0x2F);
        out.afInf    = be16(hdr + 0x31);
        out.awbRg    = be16(hdr + 0x4B);
        out.awbBg    = be16(hdr + 0x4D);
        out.awbGbGr  = be16(hdr + 0x4F);
        eepCache_[cam]  = out;
        eepCached_[cam] = true;
        return out.valid != 0u;
    }
    return false;
}

bool CameraEngine::readEeprom(CamId cam, HoujiCamEeprom &out)
{
    memset(&out, 0, sizeof(out));
    if (cam >= kCamCount || !busLock_) return false;
    IOLockLock(busLock_);
    if (eepCached_[cam]) {
        out = eepCache_[cam];
        IOLockUnlock(busLock_);
        return out.valid != 0u;
    }
    const bool alreadyOn = sensorWarm_[cam] ||
                           (pipes_[0].streaming && pipes_[0].activeCam == cam) ||
                           (pipes_[1].streaming && pipes_[1].activeCam == cam);
    if (alreadyOn) {
        const bool ok = readEepromPoweredLocked(cam, out);
        IOLockUnlock(busLock_);
        return ok;
    }
    if (cam == kCamFront && (pipes_[0].streaming || pipes_[1].streaming)) {
        IOLockUnlock(busLock_);
        return false;
    }
    bool ok = false;
    if (ensureSubsystemUpLocked() && pwr_.powerUpSensor(cam)) {
        const CamBusId busId = camBus(cam);
        if (busId != kBusFrontSw || bus_.initFrontSwI2c(pwr_)) {
            ok = readEepromPoweredLocked(cam, out);
            if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
        }
        pwr_.powerDownSensor(cam);
    }
    teardownSubsystemIfIdleLocked();
    IOLockUnlock(busLock_);
    return ok;
}

void CameraEngine::applyExposureLocked(PipeState &p, CamId cam, uint32_t expLines, uint32_t againReg,
                                       uint32_t dgainReg, uint32_t fll, bool preStreamOn)
{
    const CamTblCamera *c = tables_.camera(cam);
    if (!c) return;
    const CamBusId b = camBus(cam);
    const uint8_t a = c->sensorAddr7;

    if (cam == kCamWide || cam == kCamFront) {
        const bool front = (cam == kCamFront);
        const uint8_t ghOn = 0x00u, ghOff = 0x10u, ghLaunch = front ? 0xe0u : 0xa0u;
        if (!preStreamOn) bus_.writeReg(b, a, 0x3208u, 2u, &ghOn, 1u);
        if (fll >= 64u) {
            const uint8_t v[2] = { static_cast<uint8_t>(fll >> 8), static_cast<uint8_t>(fll) };
            bus_.writeReg(b, a, 0x380eu, 2u, v, 2u);
        }
        if (expLines >= 4u) {
            const uint8_t e[3] = { static_cast<uint8_t>(expLines >> 16), static_cast<uint8_t>(expLines >> 8), static_cast<uint8_t>(expLines) };
            bus_.writeReg(b, a, front ? 0x3500u : 0x3501u, 2u, front ? e : (e + 1), front ? 3u : 2u);
        }
        if (againReg >= 0x100u) {
            const uint8_t g[2] = { static_cast<uint8_t>(againReg >> 8), static_cast<uint8_t>(againReg) };
            bus_.writeReg(b, a, 0x3508u, 2u, g, 2u);
        }
        if (dgainReg >= 0x400u) {
            const uint8_t dg[3] = { static_cast<uint8_t>((dgainReg >> 10) & 0x0fu), static_cast<uint8_t>(dgainReg >> 2), static_cast<uint8_t>((dgainReg & 3u) << 6) };
            bus_.writeReg(b, a, 0x350au, 2u, dg, 3u);
        }
        if (!preStreamOn) {
            bus_.writeReg(b, a, 0x3208u, 2u, &ghOff, 1u);
            bus_.writeReg(b, a, 0x3208u, 2u, &ghLaunch, 1u);
        }
    } else {
        const uint8_t on = 0x01u, off = 0x00u;
        if (!preStreamOn) bus_.writeReg(b, a, 0x0104u, 2u, &on, 1u);
        if (fll >= 64u) {
            const uint8_t v[2] = { static_cast<uint8_t>(fll >> 8), static_cast<uint8_t>(fll) };
            bus_.writeReg(b, a, 0x0340u, 2u, v, 2u);
        }
        if (expLines >= 4u) {
            const uint8_t e[2] = { static_cast<uint8_t>(expLines >> 8), static_cast<uint8_t>(expLines) };
            bus_.writeReg(b, a, 0x0202u, 2u, e, 2u);
        }
        if (againReg >= 32u) {
            const uint8_t g[2] = { static_cast<uint8_t>(againReg >> 8), static_cast<uint8_t>(againReg) };
            bus_.writeReg(b, a, 0x0204u, 2u, g, 2u);
        }
        if (dgainReg >= 256u) {
            const uint8_t dg[2] = { static_cast<uint8_t>(dgainReg >> 8), static_cast<uint8_t>(dgainReg) };
            bus_.writeReg(b, a, 0x020eu, 2u, dg, 2u);
        }
        if (!preStreamOn) bus_.writeReg(b, a, 0x0104u, 2u, &off, 1u);
    }
    p.curExp = expLines; p.curAgain = againReg; p.curDgain = dgainReg; p.curFll = fll;
}

void CameraEngine::applyFocusLocked(PipeState &p, uint32_t dac)
{
    const CamId cam = p.activeCam;
    if (cam != kCamWide && cam != kCamTele) return;
    const bool wide = (cam == kCamWide);
    const CamBusId bus = wide ? kBusCci0M1 : kBusCci0M0;
    const uint32_t lim = wide ? 4095u : 2047u;
    if (dac > lim) dac = lim;
    const bool firstInit = !p.vcmInited;
    bool initOk = true;
    if (firstInit) {
        if (wide) {
            const uint8_t v = 0x00u;
            initOk = bus_.writeReg(bus, 0x0Cu, 0x02u, 1u, &v, 1u);
            IOSleep(3);
        } else {
            static constexpr uint8_t kGt[4][3] = { {2u, 2u, 5u}, {6u, 0x40u, 0u}, {7u, 0x63u, 1u}, {11u, 0x23u, 0u} };
            for (const auto &op : kGt) {
                initOk = bus_.writeReg(bus, 0x0Cu, op[0], 1u, &op[1], 1u) && initOk;
                if (op[2]) IOSleep(op[2]);
            }
        }
        p.vcmInited = true;
    }
    /* Wide AK7316: 12-bit << 4 @ reg 0x00; Tele GT9764V: 11-bit INVERTED (2047 - dac) @ reg 0x03 */
    const uint32_t hw = wide ? (dac << 4) : (2047u - dac);
    const uint8_t d[2] = { static_cast<uint8_t>((hw >> 8) & (wide ? 0xffu : 0x07u)), static_cast<uint8_t>(hw & 0xffu) };
    const bool wrOk = bus_.writeReg(bus, 0x0Cu, wide ? 0x00u : 0x03u, 1u, d, 2u);
    p.curFocus = dac;
    if (firstInit && !vcmLogged_[cam]) {
        vcmLogged_[cam] = true;
        uint32_t rb = hw;
        if (wide) {
            IOSleep(4);
            uint8_t hb[2] = {};
            rb = bus_.readReg(bus, 0x0Cu, 0x84u, 1u, hb, 2u) ? (((static_cast<uint32_t>(hb[0]) << 8) | hb[1]) >> 4) : 0xffffu;
        }
        IOLog("HOUJI-CAM: VCM p%u c=%u ok=%d/%d dac=%u rb=%u\n", p.pipeIdx, static_cast<unsigned>(cam), initOk ? 1 : 0, wrOk ? 1 : 0, dac, rb);
    }
}

void CameraEngine::sleepVcmLocked(PipeState &p)
{
    if (!p.vcmInited) return;
    if (p.activeCam == kCamWide) {
        const uint8_t slp = 0x40u;
        bus_.writeReg(kBusCci0M1, 0x0Cu, 0x02u, 1u, &slp, 1u);
    } else if (p.activeCam == kCamTele) {
        const uint8_t slp = 0x01u;
        bus_.writeReg(kBusCci0M0, 0x0Cu, 0x02u, 1u, &slp, 1u);
    }
    IODelay(200);
    p.vcmInited = false;
}

bool CameraEngine::getToneLut(CamId cam, HoujiCamToneLut &out)
{
    memset(&out, 0, sizeof(out));
    out.camId = static_cast<uint8_t>(cam);
    if (!tables_.isLoaded() || cam >= kCamCount) return false;
    uint32_t cnt = 0;
    const uint16_t *lut = tables_.toneLut(cam, &cnt);
    if (!lut || cnt != HOUJI_CAM_TONE_LUT_LEN) return false;
    out.valid = 1u;
    out.count = static_cast<uint16_t>(cnt);
    memcpy(out.lut, lut, cnt * sizeof(uint16_t));
    return true;
}

void CameraEngine::powerDownAllWarmLocked()
{
    for (unsigned c = 0; c < kCamCount; ++c) {
        if (sensorWarm_[c]) {
            const CamId cid = static_cast<CamId>(c);
            const bool busy = (pipes_[0].streaming && pipes_[0].activeCam == cid) ||
                              (pipes_[1].streaming && pipes_[1].activeCam == cid);
            if (!busy) {
                pwr_.powerDownSensor(cid);
                sensorWarm_[c] = false;
            }
        }
    }
}

void CameraEngine::stopPipeLocked(PipeState &p, bool parkOnly)
{
    if (!p.streaming) {
        if (!parkOnly && !pipes_[0].streaming && !pipes_[1].streaming) {
            powerDownAllWarmLocked();
            teardownSubsystemIfIdleLocked();
        }
        return;
    }

    const CamTblCamera *c = tables_.camera(p.activeCam);
    const CamBusId busId = camBus(p.activeCam);
    const bool keepStandby = parkOnly && (p.activeCam != kCamFront);

    if (c) {
        uint32_t offCnt = 0;
        const auto *offRegs = tables_.regSlice(c->streamOffRegs, &offCnt);
        if (offRegs && offCnt) bus_.writeRegTable(busId, c->sensorAddr7, offRegs, offCnt);
    }
    if (p.activeCam == kCamTele) sleepTeleOisLocked(p);
    sleepVcmLocked(p);

    const uint32_t pkts  = p.ife.va ? rd32(p.ife.va, kCsidRxTotalPkts) : 0u;
    const uint32_t ecc   = p.ife.va ? rd32(p.ife.va, kCsidRxStatsEcc) : 0u;
    const uint32_t crc   = p.ife.va ? rd32(p.ife.va, kCsidRxTotalCrcErr) : 0u;
    const uint32_t sgfsr = smmu_.va ? rd32(smmu_.va, kSmmuSgfsr) : 0u;

    stopCsidVfeLocked(p);
    p.csiphy.stop(pwr_);

    const CamId stoppedCam = p.activeCam;
    p.streaming = false;

    if (keepStandby) {
        sensorWarm_[stoppedCam] = true;
        warmMode_[stoppedCam]   = p.activeMode;
        IOLog("HOUJI-CAM: STREAM PARK p%u cam=%u frames=%llu pkts=%u ecc=0x%x crc=%u sgfsr=0x%x (standby)\n",
              p.pipeIdx, static_cast<unsigned>(stoppedCam), static_cast<unsigned long long>(p.seq),
              pkts, ecc, crc, sgfsr ^ p.preSgfsr);
    } else {
        if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
        pwr_.powerDownSensor(stoppedCam);
        sensorWarm_[stoppedCam] = false;
        const bool allIdle = !pipes_[0].streaming && !pipes_[1].streaming;
        if (allIdle) {
            powerDownAllWarmLocked();
            teardownSubsystemIfIdleLocked();
        }
        IOLog("HOUJI-CAM: STREAM OFF p%u cam=%u frames=%llu pkts=%u ecc=0x%x crc=%u sgfsr=0x%x (%s)\n",
              p.pipeIdx, static_cast<unsigned>(stoppedCam), static_cast<unsigned long long>(p.seq),
              pkts, ecc, crc, sgfsr ^ p.preSgfsr, allIdle ? "idle=0mW" : "pipe-idle");
    }
}

void CameraEngine::abortWait(uint32_t pipeIdx)
{
    if (pipeIdx < HOUJI_CAM_MAX_PIPES) {
        __atomic_store_n(&pipes_[pipeIdx].stopReq, 1u, __ATOMIC_RELEASE);
    } else {
        for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
            __atomic_store_n(&pipes_[i].stopReq, 1u, __ATOMIC_RELEASE);
        }
    }
}

bool CameraEngine::startStream(CamId cam, uint32_t modeSlot, uint32_t *wOut, uint32_t *hOut,
                               uint32_t *lineOut, uint32_t *frameOut, uint32_t pipeIdx)
{
    if (!busLock_ || pipeIdx >= HOUJI_CAM_MAX_PIPES || cam >= kCamCount) return false;
    PipeState &p = pipes_[pipeIdx];
    if (!p.pipeLock || !p.ctrlLock || p.slotCnt < 2u) return false;

    const CamTblCamera *c = tables_.camera(cam);
    if (!c || modeSlot >= c->modeCount) return false;

    /* Front camera runs exclusively so all rear pipes/sensors power down to 0mW first */
    if (cam == kCamFront) {
        stopStream(0xffu);
    }

    __atomic_store_n(&p.stopReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(p.pipeLock);
    IOLockLock(busLock_);

    if (p.streaming) {
        const bool parkRear = (p.activeCam != kCamFront && cam != kCamFront && p.activeCam != cam);
        stopPipeLocked(p, parkRear);
    }
    __atomic_store_n(&p.stopReq, 0u, __ATOMIC_RELEASE);

    /* Never start the same physical sensor simultaneously on both pipes */
    const PipeState &other = pipes_[pipeIdx ^ 1u];
    if (other.streaming && (other.activeCam == cam || other.activeCam == kCamFront)) {
        IOLockUnlock(busLock_);
        IOLockUnlock(p.pipeLock);
        return false;
    }

    const CamTblMode &mode = c->modes[modeSlot];
    const uint32_t rawLineB = (static_cast<uint32_t>(mode.width) * mode.bpp) / 8u;
    const uint32_t lineB = (rawLineB + 15u) & ~15u;
    const uint32_t frameB = lineB * mode.height;
    if (!frameB || frameB > HOUJI_CAM_SLOT_BYTES) {
        IOLockUnlock(busLock_);
        IOLockUnlock(p.pipeLock);
        return false;
    }

    const CamBusId busId = camBus(cam);
    uint32_t onCnt = 0;
    const auto *onRegs = tables_.regSlice(c->streamOnRegs, &onCnt);

    /* Pull pre-queued warm exposure so both HOT and COLD paths apply it in SW standby before STREAM ON */
    bool preExp = false;
    uint32_t pe = 0, pag = 0, pdg = 0, pfll = 0;
    IOLockLock(p.ctrlLock);
    if (p.expPending) {
        preExp = true; pe = p.pendExp; pag = p.pendAgain; pdg = p.pendDgain; pfll = p.pendFll;
        p.expPending = false;
    }
    IOLockUnlock(p.ctrlLock);

    const uint32_t phySel = static_cast<uint32_t>(c->phyIdx) + 1u;
    const uint32_t rxCfg0 = (static_cast<uint32_t>(mode.lanes - 1u) & 3u) |
                            (0x3210u << 4) | ((phySel & 0xfu) << 20) |
                            (mode.isCphy ? (1u << 24) : 0u);
    const uint32_t rxCfg1 = 1u | (1u << 6) | (mode.isCphy ? (1u << 8) : 0u);

    bool ok = false;
    bool hotHit = false;
    for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
        const bool tryHot = (attempt == 0) && (cam != kCamFront && sensorWarm_[cam] && warmMode_[cam] == modeSlot && subsysUp_ && smmuReady_);
        if (attempt == 0 && !tryHot) continue;
        if (!tryHot && sensorWarm_[cam]) {
            pwr_.powerDownSensor(cam);
            sensorWarm_[cam] = false;
        }
        do {
            if (!tryHot) {
                if (!ensureSubsystemUpLocked() || !pwr_.enableIfeLiteClocks() || !setupSmmuBypassLocked()) break;
            }
            if (!p.ife.va && !mapMmio(ifeLitePhys(pipeIdx), kIfeLite0Size, p.ife)) break;
            for (uint32_t s = 0; s < (tryHot ? 1u : p.slotCnt); ++s) {
                cleanInvCache(slots_[p.slotBase + s].va, frameB);
            }
            if (!tryHot) {
                if (!pwr_.powerUpSensor(cam)) break;
                if (busId == kBusFrontSw && !bus_.initFrontSwI2c(pwr_)) { pwr_.powerDownSensor(cam); break; }
                uint8_t idBuf[2] = {};
                if (!bus_.readReg(busId, c->sensorAddr7, c->chipIdReg, 2u, idBuf, 2u) || be16(idBuf) != c->chipIdExpect) {
                    if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
                    pwr_.powerDownSensor(cam);
                    break;
                }
                if (!eepCached_[cam]) { HoujiCamEeprom tmpEep = {}; readEepromPoweredLocked(cam, tmpEep); }
                uint32_t initCnt = 0, modeCnt = 0;
                const auto *initRegs = tables_.regSlice(c->initRegs, &initCnt);
                const auto *modeRegs = tables_.regSlice(mode.regs, &modeCnt);
                if (!bus_.writeRegTable(busId, c->sensorAddr7, initRegs, initCnt) ||
                    !bus_.writeRegTable(busId, c->sensorAddr7, modeRegs, modeCnt)) {
                    if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
                    pwr_.powerDownSensor(cam);
                    break;
                }
            }
            if (!p.csiphy.start(pwr_, tables_, c->phyIdx, mode.isCphy != 0u, mode.settleCnt, mode.deskewEn != 0u)) {
                if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
                pwr_.powerDownSensor(cam);
                sensorWarm_[cam] = false;
                break;
            }
            p.preSgfsr = rd32(smmu_.va, kSmmuSgfsr);
            p.oisInited = false;
            if (!tryHot && cam == kCamTele) initTeleOisLocked(p);
            if (preExp) applyExposureLocked(p, cam, pe, pag, pdg, pfll, true);
            if (!resetAndArmCsidVfeLocked(p, slots_[p.slotBase].pa, frameB, rxCfg0, rxCfg1, mode.dt) ||
                !bus_.writeRegTable(busId, c->sensorAddr7, onRegs, onCnt)) {
                if (cam == kCamTele) sleepTeleOisLocked(p);
                stopCsidVfeLocked(p);
                p.csiphy.stop(pwr_);
                if (busId == kBusFrontSw) bus_.releaseFrontSwI2c();
                pwr_.powerDownSensor(cam);
                sensorWarm_[cam] = false;
                break;
            }
            if (cam != kCamFront) { sensorWarm_[cam] = true; warmMode_[cam] = modeSlot; }
            hotHit = tryHot;
            ok = true;
        } while (false);
    }

    if (ok) {
        p.streaming  = true;
        p.activeCam  = cam;
        p.activeMode = modeSlot;
        p.width      = mode.width;
        p.height     = mode.height;
        p.lineBytes  = lineB;
        p.frameBytes = frameB;
        p.bayer      = c->bayerOrder;
        p.dt         = mode.dt;
        p.bpp        = mode.bpp;
        p.curSlot    = 0;
        p.seq        = 0;
        p.sofCnt     = 0;
        p.eofCnt     = 0;
        if (!preExp) {
            p.curExp   = mode.frameLenLines / 2u;
            p.curAgain = (cam == kCamWide || cam == kCamFront) ? 0x100u : 32u;
            p.curDgain = (cam == kCamWide || cam == kCamFront) ? 0x400u : 256u;
            p.curFll   = mode.frameLenLines;
        }
        p.curFocus   = 0;
        p.vcmInited  = false;

        if (wOut) *wOut = mode.width;
        if (hOut) *hOut = mode.height;
        if (lineOut) *lineOut = lineB;
        if (frameOut) *frameOut = frameB;

        IOLog("HOUJI-CAM: STREAM ON p%u cam=%u mode=%u (%ux%u stride=%uB %uB dt=0x%02x slots=%u %s)\n",
              pipeIdx, static_cast<unsigned>(cam), modeSlot, mode.width, mode.height, lineB, frameB,
              mode.dt, p.slotCnt, hotHit ? "HOT" : "COLD");
    } else {
        teardownSubsystemIfIdleLocked();
    }

    IOLockUnlock(busLock_);
    IOLockUnlock(p.pipeLock);
    return ok;
}

void CameraEngine::parkPipe(uint32_t pipeIdx)
{
    if (!busLock_ || pipeIdx >= HOUJI_CAM_MAX_PIPES) return;
    PipeState &p = pipes_[pipeIdx];
    if (!p.pipeLock) return;
    __atomic_store_n(&p.stopReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(p.pipeLock);
    IOLockLock(busLock_);
    if (p.streaming) {
        stopPipeLocked(p, p.activeCam != kCamFront);
    }
    IOLockUnlock(busLock_);
    IOLockUnlock(p.pipeLock);
}

void CameraEngine::stopStream(uint32_t pipeIdx)
{
    if (!busLock_) return;
    if (pipeIdx < HOUJI_CAM_MAX_PIPES) {
        PipeState &p = pipes_[pipeIdx];
        if (!p.pipeLock) return;
        __atomic_store_n(&p.stopReq, 1u, __ATOMIC_RELEASE);
        IOLockLock(p.pipeLock);
        IOLockLock(busLock_);
        stopPipeLocked(p, false);
        IOLockUnlock(busLock_);
        IOLockUnlock(p.pipeLock);
        return;
    }
    /* Full shutdown of BOTH pipes + all warm sensors (strict lock order: p0 -> p1 -> busLock_) */
    for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
        __atomic_store_n(&pipes_[i].stopReq, 1u, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
        if (pipes_[i].pipeLock) IOLockLock(pipes_[i].pipeLock);
    }
    IOLockLock(busLock_);
    for (uint32_t i = 0; i < HOUJI_CAM_MAX_PIPES; ++i) {
        stopPipeLocked(pipes_[i], false);
    }
    powerDownAllWarmLocked();
    teardownSubsystemIfIdleLocked();
    IOLockUnlock(busLock_);
    for (int i = static_cast<int>(HOUJI_CAM_MAX_PIPES) - 1; i >= 0; --i) {
        if (pipes_[i].pipeLock) IOLockUnlock(pipes_[i].pipeLock);
    }
}

bool CameraEngine::acquireFrame(uint32_t timeoutMs, HoujiCamFrameMeta &out, uint32_t pipeIdx)
{
    memset(&out, 0, sizeof(out));
    if (pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    PipeState &p = pipes_[pipeIdx];
    if (!p.pipeLock) return false;

    IOLockLock(p.pipeLock);
    if (!p.streaming || !p.ife.va || p.slotCnt < 2u) {
        IOLockUnlock(p.pipeLock);
        return false;
    }

    const uint32_t maxMs = timeoutMs ? timeoutMs : 500u;
    const uintptr_t va = p.ife.va;
    bool got = false;
    uint32_t doneGlobalSlot = p.slotBase + p.curSlot;
    uint64_t ts = 0;

    for (uint32_t ms = 0; ms < maxMs && !__atomic_load_n(&p.stopReq, __ATOMIC_ACQUIRE); ++ms) {
        const uint32_t bufIrq    = rd32(va, kCsidBufDoneIrqStatus);
        const uint32_t topIrq    = rd32(va, kCsidTopIrqStatus);
        const uint32_t rdiIrq    = rd32(va, kCsidRdi0IrqStatus);
        const uint32_t rxIrq     = rd32(va, kCsidRxIrqStatus);
        const uint32_t vfeBusIrq = rd32(va, kVfeBusIrqStatus0);
        const uint32_t vfeTopIrq = rd32(va, kVfeTopIrqStatus0);

        if (rdiIrq & kCsidRdi0Sof) p.sofCnt++;
        if (rdiIrq & kCsidRdi0Eof) p.eofCnt++;

        if (bufIrq || topIrq || rdiIrq || rxIrq) {
            if (bufIrq) wr32(va, kCsidBufDoneIrqClear, bufIrq);
            if (topIrq) wr32(va, kCsidTopIrqClear, topIrq);
            if (rdiIrq) wr32(va, kCsidRdi0IrqClear, rdiIrq);
            if (rxIrq)  wr32(va, kCsidRxIrqClear, rxIrq);
            wr32(va, kCsidIrqCmd, 1u);
        }
        if (vfeBusIrq) { wr32(va, kVfeBusIrqClear0, vfeBusIrq); wr32(va, kVfeBusIrqCmd, 1u); }
        if (vfeTopIrq) { wr32(va, kVfeTopIrqClear0, vfeTopIrq); wr32(va, kVfeTopIrqCmd, 1u); }

        if (bufIrq & kCsidBufDoneRdi0) {
            ts = mach_absolute_time();
            doneGlobalSlot = p.slotBase + p.curSlot;
            p.curSlot = (p.curSlot + 1u) % p.slotCnt;
            const uint64_t nextPa = slots_[p.slotBase + p.curSlot].pa;
            wr32(va, kVfeBusWm0ImageAddr, static_cast<uint32_t>(nextPa >> 8));
            wr32(va, kVfeBusWm0AddrOffset, static_cast<uint32_t>(nextPa & 0xffu));
            wr32(va, kCsidRupAupCmd, kCsidRupRdi0 | kCsidAupRdi0);
            p.seq++;
            got = true;
            break;
        } else if ((rdiIrq & kCsidRdi0Eof) && p.eofCnt > static_cast<uint32_t>(p.seq) + 1u) {
            const uint64_t nextPa = slots_[p.slotBase + p.curSlot].pa;
            wr32(va, kVfeBusWm0ImageAddr, static_cast<uint32_t>(nextPa >> 8));
            wr32(va, kVfeBusWm0AddrOffset, static_cast<uint32_t>(nextPa & 0xffu));
            wr32(va, kCsidRupAupCmd, kCsidRupRdi0 | kCsidAupRdi0);
        }
        IOSleep(1);
    }

    uint32_t flags = 0u;
    if (got) {
        bool doExp = false;
        uint32_t e = 0, ag = 0, dg = 0, fl = 0;
        IOLockLock(p.ctrlLock);
        if (p.expPending) {
            doExp = true; e = p.pendExp; ag = p.pendAgain; dg = p.pendDgain; fl = p.pendFll;
            p.expPending = false;
        }
        IOLockUnlock(p.ctrlLock);

        if (doExp) {
            /* Non-blocking CCI bus try-lock so concurrent cold-init on the other pipe NEVER stalls frame delivery! */
            if (IOLockTryLock(busLock_)) {
                applyExposureLocked(p, p.activeCam, e, ag, dg, fl);
                IOLockUnlock(busLock_);
                flags |= 1u;
            } else {
                IOLockLock(p.ctrlLock);
                if (!p.expPending) {
                    p.pendExp = e; p.pendAgain = ag; p.pendDgain = dg; p.pendFll = fl;
                    p.expPending = true;
                }
                IOLockUnlock(p.ctrlLock);
            }
        }

        cleanInvCache(slots_[doneGlobalSlot].va, p.frameBytes);

        out.slotIdx       = doneGlobalSlot;
        out.width         = p.width;
        out.height        = p.height;
        out.lineBytes     = p.lineBytes;
        out.frameBytes    = p.frameBytes;
        out.bayerOrder    = p.bayer;
        out.dt            = p.dt;
        out.bpp           = p.bpp;
        out.sequence      = p.seq;
        out.timestampMach = ts;
        out.expLines      = p.curExp;
        out.againReg      = p.curAgain;
        out.dgainReg      = p.curDgain;
        out.fll           = p.curFll;
        out.focusDac      = p.curFocus;
        out.flags         = flags;
    }

    IOLockUnlock(p.pipeLock);
    return got;
}

bool CameraEngine::queueExposure(uint32_t expLines, uint32_t againReg, uint32_t dgainReg, uint32_t fll, uint32_t pipeIdx)
{
    if (pipeIdx >= HOUJI_CAM_MAX_PIPES || !pipes_[pipeIdx].ctrlLock) return false;
    PipeState &p = pipes_[pipeIdx];
    IOLockLock(p.ctrlLock);
    p.pendExp = expLines; p.pendAgain = againReg; p.pendDgain = dgainReg; p.pendFll = fll;
    p.expPending = true;
    IOLockUnlock(p.ctrlLock);
    return true;
}

bool CameraEngine::setFocusImmediate(uint32_t dac, uint32_t pipeIdx)
{
    if (!busLock_ || pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    PipeState &p = pipes_[pipeIdx];
    IOLockLock(busLock_);
    const bool ok = p.streaming;
    if (ok) applyFocusLocked(p, dac);
    IOLockUnlock(busLock_);
    return ok;
}

IOBufferMemoryDescriptor *CameraEngine::slotDescriptor(uint32_t slotIdx)
{
    if (slotIdx >= slotCount_ || !slots_[slotIdx].desc) return nullptr;
    slots_[slotIdx].desc->retain();
    return slots_[slotIdx].desc;
}

} // namespace HoujiCam

/* ---- IOKit IOService & IOUserClient exposing HoujiCamera to userland ---- */
class HoujiCamera : public IOService {
    OSDeclareDefaultStructors(HoujiCamera)
public:
    bool publishCamera()
    {
        setProperty("NativeSandboxGrantProcess", "*");
        setProperty("IOUserClientClass", "HoujiCameraUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(HoujiCamera, IOService)

class HoujiCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(HoujiCameraUserClient)
public:
    bool start(IOService *provider) override
    {
        return OSDynamicCast(HoujiCamera, provider) && IOUserClient::start(provider);
    }

    IOReturn clientClose() override
    {
        HoujiCam::sharedEngine().stopStream(0xffu);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override
    {
        IOBufferMemoryDescriptor *m = HoujiCam::sharedEngine().slotDescriptor(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        auto &eng = HoujiCam::sharedEngine();
        switch (selector) {
        case kHoujiCamSelGetCaps:
            if (!args->structureOutput || args->structureOutputSize < sizeof(HoujiCamCaps)) return kIOReturnBadArgument;
            eng.getCaps(*static_cast<HoujiCamCaps *>(args->structureOutput));
            args->structureOutputSize = sizeof(HoujiCamCaps);
            return kIOReturnSuccess;

        case kHoujiCamSelReadEeprom:
            if (args->scalarInputCount < 1u || !args->structureOutput ||
                args->structureOutputSize < sizeof(HoujiCamEeprom)) return kIOReturnBadArgument;
            if (!eng.readEeprom(static_cast<HoujiCam::CamId>(args->scalarInput[0]),
                                *static_cast<HoujiCamEeprom *>(args->structureOutput))) {
                return kIOReturnIOError;
            }
            args->structureOutputSize = sizeof(HoujiCamEeprom);
            return kIOReturnSuccess;

        case kHoujiCamSelStartStream: {
            if (args->scalarInputCount < 2u || args->scalarOutputCount < 4u) return kIOReturnBadArgument;
            const uint32_t pIdx = (args->scalarInputCount >= 3u) ? static_cast<uint32_t>(args->scalarInput[2]) : 0u;
            uint32_t w = 0, h = 0, lb = 0, fb = 0;
            if (!eng.startStream(static_cast<HoujiCam::CamId>(args->scalarInput[0]),
                                 static_cast<uint32_t>(args->scalarInput[1]), &w, &h, &lb, &fb, pIdx)) {
                return kIOReturnIOError;
            }
            args->scalarOutput[0] = w;
            args->scalarOutput[1] = h;
            args->scalarOutput[2] = lb;
            args->scalarOutput[3] = fb;
            return kIOReturnSuccess;
        }

        case kHoujiCamSelStopStream: {
            const uint32_t pIdx = (args->scalarInputCount >= 1u) ? static_cast<uint32_t>(args->scalarInput[0]) : 0xffu;
            eng.stopStream(pIdx);
            return kIOReturnSuccess;
        }

        case kHoujiCamSelParkPipe: {
            const uint32_t pIdx = (args->scalarInputCount >= 1u) ? static_cast<uint32_t>(args->scalarInput[0]) : 0u;
            eng.parkPipe(pIdx);
            return kIOReturnSuccess;
        }

        case kHoujiCamSelAcquireFrame: {
            if (!args->structureOutput || args->structureOutputSize < sizeof(HoujiCamFrameMeta)) return kIOReturnBadArgument;
            const uint32_t tmo  = args->scalarInputCount ? static_cast<uint32_t>(args->scalarInput[0]) : 500u;
            const uint32_t pIdx = (args->scalarInputCount >= 2u) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            if (!eng.acquireFrame(tmo, *static_cast<HoujiCamFrameMeta *>(args->structureOutput), pIdx)) {
                return kIOReturnTimeout;
            }
            args->structureOutputSize = sizeof(HoujiCamFrameMeta);
            return kIOReturnSuccess;
        }

        case kHoujiCamSelSetExposure: {
            if (args->scalarInputCount < 4u) return kIOReturnBadArgument;
            const uint32_t pIdx = (args->scalarInputCount >= 5u) ? static_cast<uint32_t>(args->scalarInput[4]) : 0u;
            return eng.queueExposure(static_cast<uint32_t>(args->scalarInput[0]),
                                     static_cast<uint32_t>(args->scalarInput[1]),
                                     static_cast<uint32_t>(args->scalarInput[2]),
                                     static_cast<uint32_t>(args->scalarInput[3]), pIdx)
                       ? kIOReturnSuccess : kIOReturnNotReady;
        }

        case kHoujiCamSelSetFocus: {
            if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
            const uint32_t pIdx = (args->scalarInputCount >= 2u) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            return eng.setFocusImmediate(static_cast<uint32_t>(args->scalarInput[0]), pIdx)
                       ? kIOReturnSuccess : kIOReturnNotReady;
        }

        case kHoujiCamSelAbortWait: {
            const uint32_t pIdx = (args->scalarInputCount >= 1u) ? static_cast<uint32_t>(args->scalarInput[0]) : 0xffu;
            eng.abortWait(pIdx);
            return kIOReturnSuccess;
        }

        case kHoujiCamSelGetToneLut:
            if (args->scalarInputCount < 1u || !args->structureOutput ||
                args->structureOutputSize < sizeof(HoujiCamToneLut)) return kIOReturnBadArgument;
            if (!eng.getToneLut(static_cast<HoujiCam::CamId>(args->scalarInput[0]),
                                *static_cast<HoujiCamToneLut *>(args->structureOutput))) {
                return kIOReturnNotFound;
            }
            args->structureOutputSize = sizeof(HoujiCamToneLut);
            return kIOReturnSuccess;

        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(HoujiCameraUserClient, IOUserClient)

namespace HoujiCam {

bool CameraEngine::publishService()
{
    if (servicePublished_) return true;
    HoujiCamera *svc = OSTypeAlloc(HoujiCamera);
    if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
        if (svc) svc->release();
        return false;
    }
    if (!svc->start(IOService::getPlatform()) || !svc->publishCamera()) {
        svc->detach(IOService::getPlatform());
        svc->release();
        return false;
    }
    svc->release();
    servicePublished_ = true;
    IOLog("HOUJI-CAM: IOService published (HoujiCamera Dual-IFE, idle=0mW, slots=%u)\n", slotCount_);
    return true;
}

} // namespace HoujiCam

extern "C" void houji_camera_shutdown(void)
{
    HoujiCam::sharedEngine().stopStream(0xffu);
}
