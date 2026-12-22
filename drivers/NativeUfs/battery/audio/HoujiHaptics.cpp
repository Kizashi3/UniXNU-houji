// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) PM8550B HV-Haptics Linear Motor Driver (qcom,hv-haptics@f000).
// Every register offset and bitfield verified directly against Xiaomi 14 stock houji-stock.dts
// and qcom-hv-haptics.ko disassembly (HAP525 / PM8550B).
// Strictly clamped <= 2050 mV with hard anti-stuck watchdog timer (<= 150 ms).

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSSharedPtr.h>

extern "C" void houji_spmi_lock(void);
extern "C" void houji_spmi_unlock(void);

namespace {

constexpr uint64_t kSpmiCorePa = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgPa = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsPa  = 0x0c440000ULL;
constexpr uint64_t kSpmiChPa   = 0x0c500000ULL;

constexpr uint16_t kPpidHapCfg    = 0x07f0u; /* PM8550B (SID 7) HAP_CFG@f000 */
constexpr uint16_t kPpidHapPtn    = 0x07f1u; /* PM8550B (SID 7) HAP_PTN@f100 */
constexpr uint16_t kPpidHapHboost = 0x07f2u; /* PM8550B (SID 7) HAP_HBOOST@f200 */
constexpr uint16_t kPpidHapSdam   = 0x009du; /* PMK8550 (SID 0) sdam@9d00 (hap_cfg_sdam) */

/* HARD SAFETY REDLINES */
constexpr uint32_t kMaxVmaxMv     = 2050u;   /* qcom,vmax-mv = <0x802> = 2050 mV */
constexpr uint32_t kMaxDurMs      = 150u;    /* hard anti-stuck watchdog ceiling */
constexpr uint32_t kDefaultPeriod = 5714u;   /* qcom,lra-period-us = <0x1652> (~175 Hz) */

/* HAP_CFG (0x7f0) registers (verified in qcom-hv-haptics.ko) */
constexpr uint8_t kCfgRev         = 0x00u;
constexpr uint8_t kCfgRev2        = 0x02u; /* dig_major */
constexpr uint8_t kCfgType        = 0x04u;
constexpr uint8_t kCfgSubtype     = 0x05u;
constexpr uint8_t kCfgFaultSts    = 0x0bu;
constexpr uint8_t kCfgHwStatus    = 0x0du; /* bit 1: 1=HV (50mV/step), 0=MV (32mV/step) */
constexpr uint8_t kCfgEnCtl       = 0x46u;
constexpr uint8_t kCfgVmax        = 0x48u;
constexpr uint8_t kCfgDrvWfSel    = 0x49u; /* mask 0x13, 0x01=sine */
constexpr uint8_t kCfgSpmiPlay    = 0x4cu; /* bit7=en, [2:0]: 0=FIFO 1=DIRECT 2=PAT1 3=PAT2 */
constexpr uint8_t kCfgBrakeMode   = 0x50u; /* mask 0xcf, [7:6]=brake_mode (1=open-loop -> 0x40) */
constexpr uint8_t kCfgTlraOlHigh  = 0x5cu;
constexpr uint8_t kCfgTlraOlLow   = 0x5du;
constexpr uint8_t kCfgAutoRes     = 0x63u; /* bit 7 = auto_res_en */
constexpr uint8_t kCfgFaultClr    = 0x66u; /* 0x07 clears faults */
constexpr uint8_t kCfgVmaxHdrm    = 0x67u; /* headroom_mv / 50 (1000mV -> 20 = 0x14) */
constexpr uint8_t kCfgHpwrIntfCtl = 0x68u; /* PM8550B: 0x00 for internal hBoost; 0x03 ONLY if open-loop boost active */
constexpr uint8_t kCfgModDuty     = 0x72u; /* mask 0x0c, 0x04 */

/* HAP_PTN (0x7f1) registers (verified in qcom-hv-haptics.ko) */
constexpr uint8_t kPtnDirectPlay  = 0x26u; /* DIRECT_PLAY amplitude 0x00..0xff */
constexpr uint8_t kPtnPat1TlraHi  = 0x30u;
constexpr uint8_t kPtnPat1TlraLo  = 0x31u;
constexpr uint8_t kPtnPat1Data    = 0x34u; /* 8 samples x 3 bytes = 24 bytes (0x34..0x4b) */
constexpr uint8_t kPtnBrakePat    = 0x70u; /* 8 bytes: ff 3f 1f 00 ... */

/* HAP_HBOOST (0x7f2) registers */
constexpr uint8_t kHbSwEn         = 0x41u;
constexpr uint8_t kHbEnCtl        = 0x46u;

/* PMK8550 sdam@9d00 PBS hBoost control (only used when dig_major == 1) */
constexpr uint8_t kSdamPbsArg     = 0x42u;
constexpr uint8_t kSdamPbsTrig    = 0xe5u;

struct SpmiDev {
    int apid = -1;
    uint32_t owner = 0xffu;
    IOMemoryMap *chMap = nullptr;
    uintptr_t chVa = 0;
};

struct HapticsHw {
    IOLock *lock = nullptr;
    thread_call_t stopCall = nullptr;
    IOMemoryMap *obsMap = nullptr;
    uintptr_t obsVa = 0;
    SpmiDev cfg;
    SpmiDev ptn;
    SpmiDev hboost;
    SpmiDev sdam;
    uint32_t playCount = 0;
    uint32_t vmaxStepMv = 50u;
    uint8_t lastVmax = 0;
    uint8_t lastDirectAmp = 0;
    uint8_t lastPlayMode = 0;
    uint16_t lastTlra = 0;
    bool needSdamBoost = false;
    bool boostOn = false;
    bool playing = false;
    bool ready = false;
};

HapticsHw gHap;

static inline uint32_t rd32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb st" ::: "memory");
}

static uintptr_t mapMmio(uint64_t pa, size_t len, IOMemoryMap **outMap) {
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)pa, len, kIODirectionInOut);
    if (!desc) return 0;
    IOMemoryMap *m = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    if (!m) return 0;
    *outMap = m;
    return (uintptr_t)m->getVirtualAddress();
}

static bool spmiRd(const SpmiDev &d, uint8_t reg, uint8_t *out) {
    if (!gHap.obsVa || d.apid < 0) return false;
    houji_spmi_lock();
    const uint32_t ob = (uint32_t)d.apid * 0x20u;
    wr32(gHap.obsVa, ob, (1u << 27) | ((uint32_t)reg << 4));
    bool ok = false;
    for (uint32_t i = 0; i < 4096u; ++i) {
        const uint32_t st = rd32(gHap.obsVa, ob + 8u);
        if (st & 1u) {
            if (!(st & 0x0eu)) {
                *out = (uint8_t)(rd32(gHap.obsVa, ob + 0x18u) & 0xffu);
                ok = true;
            }
            break;
        }
        IODelay(1);
    }
    houji_spmi_unlock();
    return ok;
}

static bool spmiWr(const SpmiDev &d, uint8_t reg, uint8_t val) {
    if (!d.chVa || d.apid < 0 || d.owner != 0u) return false;
    houji_spmi_lock();
    wr32(d.chVa, 0x10u, val);
    wr32(d.chVa, 0x00u, ((uint32_t)reg << 4));
    bool ok = false;
    for (uint32_t i = 0; i < 8192u; ++i) {
        const uint32_t st = rd32(d.chVa, 8u);
        if (st & 1u) {
            ok = ((st & 0x0eu) == 0u);
            break;
        }
        IODelay(1);
    }
    houji_spmi_unlock();
    return ok;
}

static bool spmiRmw(const SpmiDev &d, uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    if (!spmiRd(d, reg, &cur)) return false;
    const uint8_t nxt = (uint8_t)((cur & ~mask) | (val & mask));
    if (nxt == cur) return true;
    return spmiWr(d, reg, nxt);
}

/* Exact match to qcom-hv-haptics.ko is_boost_vreg_enabled_in_open_loop() */
static bool isBoostOpenLoopEnabledLocked(bool *outBoostEn) {
    uint8_t en = 0, sw = 0;
    *outBoostEn = false;
    if (gHap.hboost.apid < 0) return false;
    if (!spmiRd(gHap.hboost, kHbEnCtl, &en)) return false;
    *outBoostEn = ((en & 0x80u) != 0u);
    if (!spmiRd(gHap.hboost, kHbSwEn, &sw)) return false;
    return (*outBoostEn && ((sw & 0x80u) == 0u));
}

static void setSdamBoostLocked(bool enable) {
    if (!gHap.needSdamBoost || gHap.boostOn == enable) return;
    if (gHap.sdam.chVa && gHap.sdam.owner == 0u) {
        (void)spmiWr(gHap.sdam, kSdamPbsArg, enable ? 1u : 2u);
        (void)spmiWr(gHap.sdam, kSdamPbsTrig, 1u);
    }
    gHap.boostOn = enable;
}

static void hwStopLocked(bool disableBoost) {
    if (!gHap.ready) return;
    const uint8_t src = (gHap.lastPlayMode == 1u) ? 0x02u : 0x01u;
    (void)spmiRmw(gHap.cfg, kCfgHpwrIntfCtl, 0x03u, 0x00u);
    (void)spmiWr(gHap.cfg, kCfgSpmiPlay, src);
    gHap.playing = false;
    gHap.lastPlayMode = 0;
    if (disableBoost) setSdamBoostLocked(false);
}

static void watchdogCallback(thread_call_param_t, thread_call_param_t) {
    if (!gHap.lock || !gHap.ready) return;
    IOLockLock(gHap.lock);
    if (gHap.playing) {
        hwStopLocked(true);
    } else if (gHap.boostOn) {
        setSdamBoostLocked(false);
    }
    IOLockUnlock(gHap.lock);
}

static void armWatchdogLocked(uint32_t delayMs) {
    if (!gHap.stopCall) return;
    if (delayMs < 15u) delayMs = 15u;
    if (delayMs > kMaxDurMs) delayMs = kMaxDurMs;
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    (void)thread_call_enter_delayed(gHap.stopCall, deadline);
}

static void setTlraLocked(uint32_t freqHz) {
    if (freqHz < 130u || freqHz > 230u) freqHz = 175u;
    uint32_t periodUs = 1000000u / freqHz;
    uint16_t code = (uint16_t)((periodUs / 5u) & 0x0fffu);
    if (code == gHap.lastTlra) return;
    (void)spmiWr(gHap.cfg, kCfgTlraOlHigh, (uint8_t)((code >> 8) & 0x0fu));
    (void)spmiWr(gHap.cfg, kCfgTlraOlLow, (uint8_t)(code & 0xffu));
    gHap.lastTlra = code;
}

static void setVmaxMvLocked(uint32_t mv) {
    if (mv > kMaxVmaxMv) mv = kMaxVmaxMv;
    if (mv < 300u) mv = 300u;
    const uint32_t step = gHap.vmaxStepMv ? gHap.vmaxStepMv : 50u;
    uint8_t code = (uint8_t)(mv / step);
    const uint8_t maxCode = (uint8_t)(kMaxVmaxMv / step);
    if (code < 6u) code = 6u;
    if (code > maxCode) code = maxCode;
    if (code == gHap.lastVmax) return;
    (void)spmiWr(gHap.cfg, kCfgVmax, code);
    gHap.lastVmax = code;
}

/* Exact sequence from qcom-hv-haptics.ko haptics_enable_play(chip, true) */
static bool startPlayHwLocked(uint8_t playVal) {
    (void)spmiWr(gHap.cfg, kCfgFaultClr, 0x07u);
    bool boostEn = false;
    const bool openLoop = isBoostOpenLoopEnabledLocked(&boostEn);
    const uint8_t ctl68 = (openLoop || boostEn) ? 0x03u : 0x00u;
    (void)spmiRmw(gHap.cfg, kCfgHpwrIntfCtl, 0x03u, ctl68);
    if (!spmiWr(gHap.cfg, kCfgSpmiPlay, playVal)) {
        return false;
    }
    if (gHap.needSdamBoost) {
        setSdamBoostLocked(true);
    }
    return true;
}

static IOReturn hwPlayLocked(uint32_t mode, uint32_t ampPermille, uint32_t durMs, uint32_t freqHz) {
    if (!gHap.ready) return kIOReturnNotReady;
    if (mode == 0u || ampPermille == 0u) {
        if (gHap.playing) {
            hwStopLocked(false);
            if (gHap.needSdamBoost) {
                armWatchdogLocked(120u);
            } else if (gHap.stopCall) {
                (void)thread_call_cancel(gHap.stopCall);
            }
        }
        return kIOReturnSuccess;
    }

    if (ampPermille > 1000u) ampPermille = 1000u;
    if (durMs > kMaxDurMs) durMs = kMaxDurMs;
    if (durMs < 15u) durMs = 15u;

    setTlraLocked(freqHz);

    if (mode == 1u) {
        /* mode 1: PAT1 crisp one-shot tap (SPMI_PLAY = 0x82) */
        const uint32_t mv = 350u + ((ampPermille * (kMaxVmaxMv - 350u)) / 1000u);
        setVmaxMvLocked(mv);
        if (gHap.playing) {
            (void)spmiWr(gHap.cfg, kCfgSpmiPlay, 0x02u);
            IODelay(50);
        }
        if (!startPlayHwLocked(0x82u)) {
            hwStopLocked(true);
            return kIOReturnIOError;
        }
    } else {
        /* mode 2: DIRECT_PLAY real-time envelope (HAP_PTN 0x26 = amp8, SPMI_PLAY = 0x81) */
        setVmaxMvLocked(kMaxVmaxMv);
        uint32_t amp8 = 56u + ((ampPermille * (255u - 56u)) / 1000u);
        if (amp8 > 255u) amp8 = 255u;
        if ((uint8_t)amp8 != gHap.lastDirectAmp) {
            (void)spmiWr(gHap.ptn, kPtnDirectPlay, (uint8_t)amp8);
            gHap.lastDirectAmp = (uint8_t)amp8;
        }
        if (!gHap.playing || gHap.lastPlayMode != 2u) {
            if (!startPlayHwLocked(0x81u)) {
                hwStopLocked(true);
                return kIOReturnIOError;
            }
        }
    }

    gHap.playing = true;
    gHap.lastPlayMode = (uint8_t)mode;
    gHap.playCount++;
    armWatchdogLocked(durMs);
    return kIOReturnSuccess;
}

static void initHapticsRegsLocked() {
    (void)spmiWr(gHap.cfg, kCfgEnCtl, 0x00u);
    IODelay(100);
    (void)spmiWr(gHap.cfg, kCfgEnCtl, 0x80u);

    /* VMAX headroom = 1000 mV (1000 / 50 = 20 -> HAP_CFG 0x67) */
    (void)spmiWr(gHap.cfg, kCfgVmaxHdrm, 20u);

    /* Sine drive waveform + open-loop brake mode + Xiaomi 14 stock brake pattern [ff 3f 1f] */
    (void)spmiRmw(gHap.cfg, kCfgDrvWfSel, 0x13u, 0x01u);
    (void)spmiRmw(gHap.cfg, kCfgBrakeMode, 0xcfu, 0x40u);
    static const uint8_t kBrakePat[8] = { 0xffu, 0x3fu, 0x1fu, 0u, 0u, 0u, 0u, 0u };
    for (uint8_t i = 0; i < 8u; ++i) {
        (void)spmiWr(gHap.ptn, (uint8_t)(kPtnBrakePat + i), kBrakePat[i]);
    }

    (void)spmiRmw(gHap.cfg, kCfgModDuty, 0x0cu, 0x04u);
    (void)spmiRmw(gHap.cfg, kCfgAutoRes, 0x80u, 0x00u);

    gHap.lastTlra = 0;
    gHap.lastVmax = 0;
    gHap.lastDirectAmp = 0;
    setTlraLocked(175u);
    setVmaxMvLocked(kMaxVmaxMv);
    (void)spmiWr(gHap.ptn, kPtnDirectPlay, 0x00u);

    /* Preload PAT1 (0x30/0x31 TLRA + 0x34..0x4b 24B data) with Xiaomi 14 stock effect_0 */
    const uint16_t patPeriod = (uint16_t)(kDefaultPeriod / 5u);
    (void)spmiWr(gHap.ptn, kPtnPat1TlraHi, (uint8_t)((patPeriod >> 8) & 0x0fu));
    (void)spmiWr(gHap.ptn, kPtnPat1TlraLo, (uint8_t)(patPeriod & 0xffu));
    static const uint16_t kEff0Amp[8] = { 0x1fu, 0x3fu, 0x5fu, 0x7fu, 0x17fu, 0x15fu, 0x13fu, 0x11fu };
    for (uint8_t i = 0; i < 8u; ++i) {
        const uint8_t base = (uint8_t)(kPtnPat1Data + i * 3u);
        (void)spmiWr(gHap.ptn, base + 0u, 0x00u);
        (void)spmiWr(gHap.ptn, base + 1u, (uint8_t)((kEff0Amp[i] >> 8) & 1u));
        (void)spmiWr(gHap.ptn, base + 2u, (uint8_t)(kEff0Amp[i] & 0xffu));
    }
    (void)spmiRmw(gHap.cfg, kCfgHpwrIntfCtl, 0x03u, 0x00u);
    (void)spmiWr(gHap.cfg, kCfgSpmiPlay, 0x01u);
    (void)spmiWr(gHap.cfg, kCfgFaultClr, 0x07u);
}

static bool probeHardware() {
    IOMemoryMap *coreMap = nullptr, *cnfgMap = nullptr;
    uintptr_t core = mapMmio(kSpmiCorePa, 0x10000u, &coreMap);
    uintptr_t cnfg = mapMmio(kSpmiCnfgPa, 0x4000u, &cnfgMap);
    if (!core || !cnfg) {
        if (coreMap) coreMap->release();
        if (cnfgMap) cnfgMap->release();
        return false;
    }
    const uint32_t ver = rd32(core, 0u) >> 28;
    const uint32_t cnt = rd32(core, 4u) & 0x7ffu;
    if (ver != 7u || cnt > 1024u) {
        coreMap->release();
        cnfgMap->release();
        return false;
    }

    auto findDev = [&](uint16_t ppid, SpmiDev &out) {
        for (uint32_t i = 0; i < cnt; ++i) {
            const uint32_t m = rd32(core, 0x2000u + i * 4u);
            if (m && (((m >> 8) & 0xfffu) == ppid)) {
                const uint32_t own = rd32(cnfg, i * 4u) & 7u;
                if (own == 0u || out.apid < 0) {
                    out.apid = (int)i;
                    out.owner = own;
                    if (own == 0u) break;
                }
            }
        }
    };

    findDev(kPpidHapCfg, gHap.cfg);
    findDev(kPpidHapPtn, gHap.ptn);
    findDev(kPpidHapHboost, gHap.hboost);
    findDev(kPpidHapSdam, gHap.sdam);
    coreMap->release();
    cnfgMap->release();

    if (gHap.cfg.apid < 0 || gHap.ptn.apid < 0 || gHap.cfg.owner != 0u || gHap.ptn.owner != 0u) {
        IOLog("HOUJI-HAPTICS: probe failed cfg=(%d,o=%u) ptn=(%d,o=%u)\n",
              gHap.cfg.apid, gHap.cfg.owner, gHap.ptn.apid, gHap.ptn.owner);
        return false;
    }

    gHap.obsVa = mapMmio(kSpmiObsPa, 0x8000u, &gHap.obsMap);
    gHap.cfg.chVa = mapMmio(kSpmiChPa + (uint64_t)gHap.cfg.apid * 0x1000ULL, 0x1000u, &gHap.cfg.chMap);
    gHap.ptn.chVa = mapMmio(kSpmiChPa + (uint64_t)gHap.ptn.apid * 0x1000ULL, 0x1000u, &gHap.ptn.chMap);
    if (gHap.hboost.apid >= 0 && gHap.hboost.owner == 0u) {
        gHap.hboost.chVa = mapMmio(kSpmiChPa + (uint64_t)gHap.hboost.apid * 0x1000ULL, 0x1000u, &gHap.hboost.chMap);
    }
    if (gHap.sdam.apid >= 0 && gHap.sdam.owner == 0u) {
        gHap.sdam.chVa = mapMmio(kSpmiChPa + (uint64_t)gHap.sdam.apid * 0x1000ULL, 0x1000u, &gHap.sdam.chMap);
    }
    if (!gHap.obsVa || !gHap.cfg.chVa || !gHap.ptn.chVa) {
        return false;
    }

    uint8_t rev = 0, rev2 = 0, type = 0, sub = 0, hws = 0;
    const bool rOk = spmiRd(gHap.cfg, kCfgRev, &rev) &&
                     spmiRd(gHap.cfg, kCfgType, &type) &&
                     spmiRd(gHap.cfg, kCfgSubtype, &sub);
    (void)spmiRd(gHap.cfg, kCfgRev2, &rev2);
    if (spmiRd(gHap.cfg, kCfgHwStatus, &hws)) {
        gHap.vmaxStepMv = (hws & 0x02u) ? 50u : 32u;
    }
    gHap.needSdamBoost = (rev2 == 1u);
    if (!rOk) return false;

    initHapticsRegsLocked();
    gHap.ready = true;
    IOLog("HOUJI-HAPTICS: ready cfg=%d ptn=%d hb=%d(o=%u) rev=%u.%u step=%umV\n",
          gHap.cfg.apid, gHap.ptn.apid, gHap.hboost.apid, gHap.hboost.owner, rev2, rev, gHap.vmaxStepMv);
    return true;
}

} // namespace

class HoujiHaptics : public IOService {
    OSDeclareDefaultStructors(HoujiHaptics)
public:
    bool publishHaptics() {
        setProperty("NativeSandboxGrantProcess", "*");
        setProperty("IOUserClientClass", "HoujiHapticsUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(HoujiHaptics, IOService)

class HoujiHapticsUserClient : public IOUserClient {
    OSDeclareDefaultStructors(HoujiHapticsUserClient)
public:
    bool start(IOService *provider) override {
        return OSDynamicCast(HoujiHaptics, provider) && IOUserClient::start(provider);
    }
    IOReturn clientClose() override {
        if (gHap.lock && gHap.ready) {
            IOLockLock(gHap.lock);
            hwStopLocked(true);
            IOLockUnlock(gHap.lock);
        }
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!gHap.lock || !gHap.ready) return kIOReturnNotReady;
        if (selector == 0u && args->scalarInputCount >= 2u && !args->structureInputSize) {
            const uint32_t mode = (uint32_t)args->scalarInput[0];
            const uint32_t amp  = (uint32_t)args->scalarInput[1];
            const uint32_t dur  = args->scalarInputCount >= 3u ? (uint32_t)args->scalarInput[2] : 30u;
            const uint32_t hz   = args->scalarInputCount >= 4u ? (uint32_t)args->scalarInput[3] : 175u;
            IOLockLock(gHap.lock);
            IOReturn rc = hwPlayLocked(mode, amp, dur, hz);
            IOLockUnlock(gHap.lock);
            return rc;
        }
        if (selector == 1u && !args->scalarInputCount) {
            IOLockLock(gHap.lock);
            hwStopLocked(true);
            IOLockUnlock(gHap.lock);
            return kIOReturnSuccess;
        }
        if (selector == 2u && !args->scalarInputCount && args->scalarOutputCount >= 1u) {
            uint8_t flt = 0;
            IOLockLock(gHap.lock);
            (void)spmiRd(gHap.cfg, kCfgFaultSts, &flt);
            args->scalarOutput[0] = gHap.ready ? 1ULL : 0ULL;
            if (args->scalarOutputCount >= 2u) args->scalarOutput[1] = flt;
            if (args->scalarOutputCount >= 3u) args->scalarOutput[2] = gHap.playCount;
            IOLockUnlock(gHap.lock);
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
};
OSDefineMetaClassAndStructors(HoujiHapticsUserClient, IOUserClient)

extern "C" void houji_haptics_off(void) {
    if (!gHap.ready) return;
    hwStopLocked(true);
    (void)spmiWr(gHap.cfg, kCfgEnCtl, 0x00u);
}

extern "C" void houji_haptics_service_start(void) {
    if (!gHap.lock) gHap.lock = IOLockAlloc();
    if (!gHap.stopCall) gHap.stopCall = thread_call_allocate(watchdogCallback, nullptr);
    if (!gHap.lock || !gHap.stopCall || !probeHardware()) return;
    HoujiHaptics *svc = OSTypeAlloc(HoujiHaptics);
    if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
        if (svc) svc->release();
        return;
    }
    if (!svc->start(IOService::getPlatform()) || !svc->publishHaptics()) {
        svc->detach(IOService::getPlatform());
        svc->release();
        return;
    }
    svc->release();
    IOLog("HOUJI-HAPTICS: IOService published (HoujiHaptics)\n");
}
