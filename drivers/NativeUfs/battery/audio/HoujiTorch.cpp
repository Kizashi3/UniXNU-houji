// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) PM8550 4-channel Flash LED Torch Driver (PPID 0x1ee).
// Hardware sequence derived from Linux drivers/leds/flash/leds-qcom-flash.c.
// Strictly clamped <= 100 mA/ch on torch_0 + torch_1 (ch0 + ch1, mask 0x03).

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSharedPtr.h>

extern "C" void houji_spmi_lock(void);
extern "C" void houji_spmi_unlock(void);

namespace {

constexpr uint64_t kSpmiCorePa = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgPa = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsPa  = 0x0c440000ULL;
constexpr uint64_t kSpmiChPa   = 0x0c500000ULL;

constexpr uint16_t kFlashPpid    = 0x01eeu; /* PM8550 (SID 1) flash_led@ee00 */
constexpr uint8_t  kFlashType    = 0x18u;
constexpr uint8_t  kFlashSub4Ch  = 0x07u;
constexpr uint8_t  kTorchMask    = 0x03u; /* ch0 + ch1 (dual warm/cool rear LED) */
constexpr uint32_t kMaxTorchMa   = 100u;  /* HARD REDLINE: <= 100 mA/ch */

/* PM8550 4CH flash LED register offsets (leds-qcom-flash.c mvflash_4ch_regs) */
constexpr uint8_t kRegRev        = 0x00u;
constexpr uint8_t kRegType       = 0x04u;
constexpr uint8_t kRegSubtype    = 0x05u;
constexpr uint8_t kRegStatus1    = 0x06u;
constexpr uint8_t kRegStatus2    = 0x07u;
constexpr uint8_t kRegStatus3    = 0x09u;
constexpr uint8_t kRegChanTimer0 = 0x3eu;
constexpr uint8_t kRegItarget0   = 0x42u;
constexpr uint8_t kRegModuleEn   = 0x46u;
constexpr uint8_t kRegIres       = 0x49u;
constexpr uint8_t kRegChanStrb0  = 0x4au;
constexpr uint8_t kRegChanEn     = 0x4eu;

/* STATUS2 thermal overload bits (4CH): OTST2(4), OTST1(5), BOB_THM_OVERLOAD(6) */
constexpr uint8_t kStatus2ThermMask = 0x70u;

struct TorchHw {
    IOLock *lock = nullptr;
    IOMemoryMap *obsMap = nullptr;
    IOMemoryMap *chMap = nullptr;
    uintptr_t obsVa = 0;
    uintptr_t chVa = 0;
    int apid = -1;
    uint32_t permille = 0;
    int lastItarget = -1;
    bool ready = false;
};

TorchHw gTorch;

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

static bool spmiReadByte(uint8_t reg, uint8_t *out) {
    if (!gTorch.obsVa || gTorch.apid < 0) return false;
    houji_spmi_lock();
    const uint32_t ob = (uint32_t)gTorch.apid * 0x20u;
    wr32(gTorch.obsVa, ob, (1u << 27) | ((uint32_t)reg << 4));
    bool ok = false;
    for (uint32_t i = 0; i < 4096u; ++i) {
        const uint32_t st = rd32(gTorch.obsVa, ob + 8u);
        if (st & 1u) {
            if (!(st & 0x0eu)) {
                *out = (uint8_t)(rd32(gTorch.obsVa, ob + 0x18u) & 0xffu);
                ok = true;
            }
            break;
        }
        IODelay(1);
    }
    houji_spmi_unlock();
    return ok;
}

static bool spmiWriteByte(uint8_t reg, uint8_t val) {
    if (!gTorch.chVa || gTorch.apid < 0) return false;
    houji_spmi_lock();
    wr32(gTorch.chVa, 0x10u, val);
    wr32(gTorch.chVa, 0x00u, ((uint32_t)reg << 4)); /* op=0 (EXT_WRITEL), bc=0 (1 byte) */
    bool ok = false;
    for (uint32_t i = 0; i < 8192u; ++i) {
        const uint32_t st = rd32(gTorch.chVa, 8u);
        if (st & 1u) {
            ok = ((st & 0x0eu) == 0u);
            break;
        }
        IODelay(1);
    }
    houji_spmi_unlock();
    return ok;
}

static bool hwOffLocked() {
    if (!gTorch.ready) return false;
    bool ok = true;
    ok &= spmiWriteByte(kRegChanStrb0 + 0u, 0x01u); /* SW strobe, active-high */
    ok &= spmiWriteByte(kRegChanStrb0 + 1u, 0x01u);
    uint8_t en = 0;
    if (spmiReadByte(kRegChanEn, &en))
        ok &= spmiWriteByte(kRegChanEn, (uint8_t)(en & ~kTorchMask));
    else
        ok &= spmiWriteByte(kRegChanEn, 0x00u);
    ok &= spmiWriteByte(kRegModuleEn, 0x00u);
    gTorch.permille = 0u;
    gTorch.lastItarget = -1;
    return ok;
}

static IOReturn hwSetPermilleLocked(uint32_t permille) {
    if (!gTorch.ready) return kIOReturnNotReady;
    if (permille > 1000u) permille = 1000u;

    if (permille == 0u) {
        hwOffLocked();
        IOLog("HOUJI-TORCH: OFF\n");
        return kIOReturnSuccess;
    }

    /* Map 1..1000 permille -> 5..100 mA/ch (5 mA/step, itarget strictly 0..19). */
    uint32_t ma = (permille * kMaxTorchMa + 500u) / 1000u;
    if (ma < 5u) ma = 5u;
    if (ma > kMaxTorchMa) ma = kMaxTorchMa;
    uint8_t itarget = (uint8_t)((ma / 5u) - 1u);
    if (itarget > 19u) itarget = 19u;
    if (gTorch.permille > 0u && gTorch.lastItarget == (int)itarget) {
        gTorch.permille = permille;
        return kIOReturnSuccess;
    }

    uint8_t st2 = 0;
    if (spmiReadByte(kRegStatus2, &st2) && (st2 & kStatus2ThermMask)) {
        hwOffLocked();
        IOLog("HOUJI-TORCH: thermal block st2=0x%02x, refusing ON\n", st2);
        return kIOReturnOverrun;
    }

    /* Cleanly disable before reconfiguring current/resolution (leds-qcom-flash.c). */
    hwOffLocked();

    bool ok = true;
    ok &= spmiWriteByte(kRegItarget0 + 0u, itarget);
    ok &= spmiWriteByte(kRegItarget0 + 1u, itarget);

    uint8_t ires = 0;
    (void)spmiReadByte(kRegIres, &ires);
    ok &= spmiWriteByte(kRegIres, (uint8_t)(ires | kTorchMask)); /* 5 mA/step torch res on ch0+ch1 */

    ok &= spmiWriteByte(kRegChanTimer0 + 0u, 0x00u); /* continuous torch: disable safety timer */
    ok &= spmiWriteByte(kRegChanTimer0 + 1u, 0x00u);
    ok &= spmiWriteByte(kRegModuleEn, 0x80u);
    ok &= spmiWriteByte(kRegChanStrb0 + 0u, 0x01u); /* SW strobe, level, active-high */
    ok &= spmiWriteByte(kRegChanStrb0 + 1u, 0x01u);

    uint8_t en = 0;
    (void)spmiReadByte(kRegChanEn, &en);
    ok &= spmiWriteByte(kRegChanEn, (uint8_t)(en | kTorchMask));

    if (!ok) {
        hwOffLocked();
        IOLog("HOUJI-TORCH: SPMI write error at permille=%u\n", permille);
        return kIOReturnIOError;
    }
    gTorch.permille = permille;
    gTorch.lastItarget = (int)itarget;
    IOLog("HOUJI-TORCH: ON permille=%u -> %u mA/ch (itarget=%u st2=0x%02x)\n",
          permille, (unsigned)(itarget + 1u) * 5u, itarget, st2);
    return kIOReturnSuccess;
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
    uint32_t cnt = rd32(core, 4u) & 0x7ffu;
    if (ver != 7u || cnt > 1024u) {
        IOLog("HOUJI-TORCH: unexpected SPMI ver=%u cnt=%u\n", ver, cnt);
        coreMap->release();
        cnfgMap->release();
        return false;
    }
    int foundApid = -1;
    uint32_t foundOwner = 0xffu;
    for (uint32_t i = 0; i < cnt; ++i) {
        const uint32_t m = rd32(core, 0x2000u + i * 4u);
        if (m && (((m >> 8) & 0xfffu) == kFlashPpid)) {
            const uint32_t own = rd32(cnfg, i * 4u) & 7u;
            if (own == 0u || foundApid < 0) {
                foundApid = (int)i;
                foundOwner = own;
                if (own == 0u) break;
            }
        }
    }
    coreMap->release();
    cnfgMap->release();
    if (foundApid < 0) {
        IOLog("HOUJI-TORCH: PPID 0x%03x not found in SPMI table (cnt=%u)\n", kFlashPpid, cnt);
        return false;
    }

    gTorch.apid = foundApid;
    gTorch.obsVa = mapMmio(kSpmiObsPa, 0x8000u, &gTorch.obsMap);
    gTorch.chVa = mapMmio(kSpmiChPa + (uint64_t)foundApid * 0x1000ULL, 0x1000u, &gTorch.chMap);
    if (!gTorch.obsVa || !gTorch.chVa) {
        IOLog("HOUJI-TORCH: MMIO map failed for apid=%d\n", foundApid);
        return false;
    }

    uint8_t rev = 0, type = 0, sub = 0, st1 = 0, st2 = 0;
    const bool rOk = spmiReadByte(kRegRev, &rev) &&
                     spmiReadByte(kRegType, &type) &&
                     spmiReadByte(kRegSubtype, &sub);
    (void)spmiReadByte(kRegStatus1, &st1);
    (void)spmiReadByte(kRegStatus2, &st2);
    IOLog("HOUJI-TORCH: probe apid=%d owner=%u rOk=%d rev=0x%02x type=0x%02x sub=0x%02x st1=0x%02x st2=0x%02x\n",
          foundApid, foundOwner, rOk ? 1 : 0, rev, type, sub, st1, st2);
    if (!rOk || type != kFlashType || sub != kFlashSub4Ch || foundOwner != 0u) {
        IOLog("HOUJI-TORCH: hardware identity/owner mismatch, refusing writes\n");
        return false;
    }
    gTorch.ready = true;
    hwOffLocked();
    return true;
}

} // namespace

class HoujiTorch : public IOService {
    OSDeclareDefaultStructors(HoujiTorch)
public:
    bool publishTorch() {
        setProperty("NativeSandboxGrantProcess", "*");
        setProperty("IOUserClientClass", "HoujiTorchUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(HoujiTorch, IOService)

class HoujiTorchUserClient : public IOUserClient {
    OSDeclareDefaultStructors(HoujiTorchUserClient)
public:
    bool start(IOService *provider) override {
        return OSDynamicCast(HoujiTorch, provider) && IOUserClient::start(provider);
    }
    IOReturn clientClose() override {
        /* Keep torch persistent across client close / screen lock; houji_torch_off() shuts off on reboot. */
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override {
        if (!gTorch.lock || !gTorch.ready) return kIOReturnNotReady;
        if (selector == 0u && args->scalarInputCount == 1u && !args->structureInputSize) {
            IOLockLock(gTorch.lock);
            IOReturn rc = hwSetPermilleLocked((uint32_t)args->scalarInput[0]);
            IOLockUnlock(gTorch.lock);
            return rc;
        }
        if (selector == 1u && !args->scalarInputCount && args->scalarOutputCount >= 1u) {
            IOLockLock(gTorch.lock);
            args->scalarOutput[0] = gTorch.permille;
            IOLockUnlock(gTorch.lock);
            return kIOReturnSuccess;
        }
        if (selector == 2u && !args->scalarInputCount && args->scalarOutputCount >= 1u) {
            uint8_t st1 = 0, st2 = 0, st3 = 0;
            IOLockLock(gTorch.lock);
            (void)spmiReadByte(kRegStatus1, &st1);
            (void)spmiReadByte(kRegStatus2, &st2);
            (void)spmiReadByte(kRegStatus3, &st3);
            IOLockUnlock(gTorch.lock);
            args->scalarOutput[0] = (uint64_t)(st2 & kStatus2ThermMask);
            if (args->scalarOutputCount >= 2u) {
                args->scalarOutput[1] = (uint64_t)st1 | ((uint64_t)st2 << 8) | ((uint64_t)st3 << 16);
            }
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
};
OSDefineMetaClassAndStructors(HoujiTorchUserClient, IOUserClient)

extern "C" void houji_torch_off(void) {
    if (!gTorch.ready) return;
    hwOffLocked();
}

extern "C" void houji_torch_service_start(void) {
    if (!gTorch.lock) gTorch.lock = IOLockAlloc();
    if (!gTorch.lock || !probeHardware()) return;
    HoujiTorch *svc = OSTypeAlloc(HoujiTorch);
    if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
        if (svc) svc->release();
        return;
    }
    if (!svc->start(IOService::getPlatform()) || !svc->publishTorch()) {
        svc->detach(IOService::getPlatform());
        svc->release();
        return;
    }
    svc->release();
    IOLog("HOUJI-TORCH: IOService published (HoujiTorch)\n");
}
