#include "HoujiBacklightProtocol.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
void proc_selfname(char *buf, int size);
uint64_t proc_selfcsflags(void);
void houji_panel_power_start(void);
void houji_panel_observe(uint32_t selector, const uint64_t *scalars, uint32_t scalarCount);
void houji_panel_set_power_state(unsigned on);
void houji_panel_frame_presented(uint64_t startedAt, uint64_t copiedBytes);
int houji_panel_try_set_properties(OSObject *obj);
void houji_panel_boot_ui_ready(void);
int houji_panel_wake_pending(void);
void houji_panel_wake_frame(uint64_t startedAt, int visible);
int houji_panel_is_blank(void);
void houji_battery_set_display_blank(int blank);
void houji_dpu_vblank_suspend(int blank) __attribute__((weak));
void houji_cpu_hotplug_wake_hint(void);
}

namespace {
constexpr uint64_t kDsi0Phys = 0x0ae94000ULL;
constexpr uint64_t kDsi0Size = 0x4000ULL;
constexpr uint64_t kBootGuardTicks = 0x67000000ULL; /* ~90s @ 19.2MHz / ~72s @ 24MHz */
constexpr uint64_t kCSPlatformBinary = 0x04000000ULL;
constexpr uint64_t kWakeFirstVisWaitNs = 10000000ULL;  /* 10 ms: finish MIPI DSI GRAM scanout */
constexpr uint64_t kWakeFailsafeWaitNs = 120000000ULL; /* 120 ms: never keep panel dark */
constexpr int32_t kBlMinNitsFixed = 5 << 16;   /* 5.0 nits (16.16 fixed-point) */
constexpr int32_t kBlMaxNitsFixed = 400 << 16; /* 400.0 nits (16.16 fixed-point) */

uint32_t nitsFixedToLevel(int32_t nitsFixed)
{
    if (nitsFixed <= 0) {
        return 0;
    }
    if (nitsFixed <= kBlMinNitsFixed) {
        return HBL_MIN;
    }
    if (nitsFixed >= kBlMaxNitsFixed) {
        return HBL_MAX;
    }
    const uint64_t span = static_cast<uint64_t>(kBlMaxNitsFixed - kBlMinNitsFixed);
    const uint64_t num = static_cast<uint64_t>(nitsFixed - kBlMinNitsFixed) *
                         static_cast<uint64_t>(HBL_MAX - HBL_MIN);
    uint32_t level = static_cast<uint32_t>(HBL_MIN + (num + span / 2ULL) / span);
    if (level < HBL_MIN) level = HBL_MIN;
    if (level > HBL_MAX) level = HBL_MAX;
    return level;
}

IOLock *gPanelLock = nullptr;
unsigned gPanelEnabled = 0;
unsigned gPanelRequested = 0; /* 0=none, 1=off, 2=on */
uint64_t gPanelWakeAt = 0;
uint64_t gPanelReadyAt = 0;

uint32_t gBlReq = 0;          /* bit 31 = pending, bits 11:0 = target level */
uint32_t gBlCur = 0xffffffffu;
bool gBlBootHold = true;      /* hold constant boot brightness until Lock Screen presents */
uint32_t gBlBootDeferred = 0; /* bit 31 = deferred level pending */
uint64_t gBlManualAt = 0;
uint32_t gAlsLuxSmooth = 0xffffffffu;
uint32_t gAlsEnabled = 1u;

/* Wake-from-black synchronization: keep DCS 0x51 = 0 until post-wake Lock Screen frames
 * are scanned into DDIC GRAM, absorbing any stale frame or 1-frame black cutout, then ramp
 * smoothly from HBL_MIN to target so OLED wake is seamless. */
bool gBlWakeHold = false;
bool gBlWakeRamping = false;
uint32_t gBlWakeTarget = 0;
uint64_t gBlWakeAt = 0;
uint64_t gBlWakeFirstVisAt = 0;
uint32_t gBlWakeVisCount = 0;
uint32_t gBlWakeBlackCount = 0;
volatile uint32_t gBlWakePendingAtomic = 0;
volatile uint32_t gPanelBlankAtomic = 0;
int gBlVerboseLog = -1;

bool blVerboseLog()
{
    if (gBlVerboseLog < 0) {
        unsigned v = 0u;
        PE_parse_boot_argn("houji-bl-log", &v, sizeof(v));
        gBlVerboseLog = (v != 0u) ? 1 : 0;
    }
    return gBlVerboseLog != 0;
}

uint32_t dsiRead(void *cookie, unsigned reg)
{
    const uint32_t val = static_cast<volatile uint32_t *>(cookie)[reg / 4];
    __asm__ volatile("dmb oshld" ::: "memory");
    return val;
}

void dsiWrite(void *cookie, unsigned reg, uint32_t value)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    static_cast<volatile uint32_t *>(cookie)[reg / 4] = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

uint64_t ticksToMs(uint64_t ticks)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000000ULL;
}

int sendDisplayPower(HoujiDsiCommand &cmd, bool on)
{
    const uint32_t packet = 0x80050000u | (on ? 0x29u : 0x28u);
    if (!cmd.begin(&packet, 1, nowUs())) {
        return -2;
    }
    int result = 0;
    do {
        IOSleep(1);
        result = cmd.poll(nowUs());
    } while (result == 0);
    return result;
}

int sendBacklightLevel(HoujiDsiCommand &cmd, uint32_t level)
{
    if (!cmd.brightness(level, nowUs())) {
        return -2;
    }
    int result = 0;
    do {
        IOSleep(1);
        result = cmd.poll(nowUs());
    } while (result == 0);
    return result;
}

void panelProbeThread(void *, wait_result_t)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(kDsi0Phys, kDsi0Size);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!map) {
        IOLog("HOUJI-PANEL: DSI0 map failed\n");
        thread_terminate(current_thread());
    }
    void *regs = reinterpret_cast<void *>(map->getVirtualAddress());
    const unsigned revision = dsiRead(regs, 0);
    const unsigned control = dsiRead(regs, 4);
    const unsigned clock = dsiRead(regs, 0x11c);
    IOLog("HOUJI-PANEL: DSI0 revision=%x control=%x clock=%x\n", revision, control, clock);
    if (revision != 0x20080000u || (control & 5u) != 5u || !clock) {
        IOLog("HOUJI-PANEL: unsupported DSI handoff, skipping writes\n");
        map->release();
        thread_terminate(current_thread());
    }

    HoujiDsiCommand command = {{regs, dsiRead, dsiWrite}, false, false, 0, 0, 0, 0, 0};
    unsigned handled = 0;
    bool panelOn = true;
    bool blDcsOff = false;
    unsigned dcs28Enabled = 1u;
    PE_parse_boot_argn("houji-bl-dcs28", &dcs28Enabled, sizeof(dcs28Enabled));

    IOLockLock(gPanelLock);
    gPanelEnabled = 1;
    IOLockUnlock(gPanelLock);

    for (;;) {
        uint32_t blPending = 0;
        uint32_t blCurSnap = 0xffffffffu;
        bool blWakeRamp = false;
        bool wakeDeadlineLog = false;
        uint32_t wakeTargetLog = 0;
        uint32_t wakeVisLog = 0;
        uint32_t wakeBlkLog = 0;
        uint64_t wakeDtTicks = 0;
        unsigned desired = 0;
        bool doPower = false;

        IOLockLock(gPanelLock);
        for (;;) {
            if (panelOn && (gBlReq & 0x80000000u)) {
                blPending = gBlReq;
                gBlReq = 0;
                blWakeRamp = gBlWakeRamping;
                blCurSnap = gBlCur;
                break;
            }
            if (panelOn && gBlWakeHold) {
                const uint64_t now = mach_absolute_time();
                const uint64_t waitNs = (gBlWakeVisCount >= 1u) ? kWakeFirstVisWaitNs : kWakeFailsafeWaitNs;
                const uint64_t baseTs = (gBlWakeVisCount >= 1u) ? gBlWakeFirstVisAt : gBlWakeAt;
                uint64_t deltaTicks = 0;
                nanoseconds_to_absolutetime(waitNs, &deltaTicks);
                const uint64_t deadline = baseTs + deltaTicks;
                if (now >= deadline) {
                    gBlWakeHold = false;
                    __atomic_store_n(&gBlWakePendingAtomic, 0u, __ATOMIC_RELEASE);
                    blPending = 0x80000000u | gBlWakeTarget;
                    blWakeRamp = gBlWakeRamping;
                    blCurSnap = gBlCur;
                    wakeDeadlineLog = true;
                    wakeTargetLog = gBlWakeTarget;
                    wakeVisLog = gBlWakeVisCount;
                    wakeBlkLog = gBlWakeBlackCount;
                    wakeDtTicks = now - gBlWakeAt;
                    break;
                }
                IOLockSleepDeadline(gPanelLock, &gPanelRequested,
                                    static_cast<AbsoluteTime>(deadline), THREAD_UNINT);
                continue;
            }
            desired = gPanelRequested;
            const bool awaitingFrame = (desired == 2 && !panelOn && gPanelReadyAt != gPanelWakeAt);
            if (desired != handled && !awaitingFrame) {
                doPower = true;
                break;
            }
            IOLockSleep(gPanelLock, &gPanelRequested, THREAD_UNINT);
        }
        IOLockUnlock(gPanelLock);

        if (wakeDeadlineLog) {
            IOLog("HOUJI-BL: wake-deadline release target=%u vis=%u blk=%u dt_ms=%llu\n",
                  wakeTargetLog, wakeVisLog, wakeBlkLog,
                  (unsigned long long)ticksToMs(wakeDtTicks));
        }

        if (blPending & 0x80000000u) {
            uint32_t level = blPending & 0xfffu;
            if (level == blCurSnap) {
                if (blWakeRamp) {
                    IOLockLock(gPanelLock);
                    gBlWakeRamping = false;
                    IOLockUnlock(gPanelLock);
                }
                continue;
            }

            /* Smooth ~200 ms iPhone-style exponential OLED lock-screen fade-out. */
            if (level == 0 && blCurSnap > HBL_MIN && blCurSnap <= HBL_MAX) {
                uint32_t next = (blCurSnap * 13u) >> 4;
                if (next >= HBL_MIN) {
                    level = next;
                    IOLockLock(gPanelLock);
                    if (gBlReq == 0) {
                        gBlReq = 0x80000000u; /* continue fade toward 0 unless wake arrived */
                    }
                    IOLockUnlock(gPanelLock);
                    IOSleep(10);
                } else {
                    level = 0;
                }
            } else if (blWakeRamp && level > 0 && level <= HBL_MAX) {
                /* Smooth perceptually-linear OLED wake-up ramp from HBL_MIN to target. */
                if (blCurSnap == 0) {
                    const uint32_t first = (level < static_cast<uint32_t>(HBL_MIN)) ? level : static_cast<uint32_t>(HBL_MIN);
                    if (first < level) {
                        const uint32_t target = level;
                        level = first;
                        IOLockLock(gPanelLock);
                        if (gBlReq == 0 && gBlWakeRamping) {
                            gBlReq = 0x80000000u | target;
                        }
                        IOLockUnlock(gPanelLock);
                    } else {
                        IOLockLock(gPanelLock);
                        gBlWakeRamping = false;
                        IOLockUnlock(gPanelLock);
                    }
                } else if (blCurSnap < level && blCurSnap <= HBL_MAX) {
                    const uint32_t stepMul = (blCurSnap * 11u) >> 3;
                    const uint32_t stepAdd = blCurSnap + 16u;
                    const uint32_t next = (stepMul > stepAdd) ? stepMul : stepAdd;
                    if (next < level) {
                        const uint32_t target = level;
                        level = next;
                        IOLockLock(gPanelLock);
                        if (gBlReq == 0 && gBlWakeRamping) {
                            gBlReq = 0x80000000u | target;
                        }
                        IOLockUnlock(gPanelLock);
                        IOSleep(8);
                    } else {
                        IOLockLock(gPanelLock);
                        gBlWakeRamping = false;
                        IOLockUnlock(gPanelLock);
                        IOSleep(8);
                    }
                } else {
                    IOLockLock(gPanelLock);
                    gBlWakeRamping = false;
                    IOLockUnlock(gPanelLock);
                }
            }

            if (level > 0u && blDcsOff) {
                int rc29 = -2;
                for (unsigned retry = 0; retry < 4 && rc29 == -2; ++retry) {
                    rc29 = sendDisplayPower(command, true);
                    if (rc29 == -2) IOSleep(8);
                }
                IOLog("HOUJI-BL: wake DCS=29 result=%d\n", rc29);
                if (rc29 == 1) {
                    blDcsOff = false;
                }
                if (command.failed) break;
            }
            const int rc = sendBacklightLevel(command, level);
            bool stillZero = false;
            if (rc == 1) {
                IOLockLock(gPanelLock);
                gBlCur = level;
                stillZero = (level == 0u && gBlReq == 0u && !gBlWakeHold);
                IOLockUnlock(gPanelLock);
            }
            if (rc != 1 || level == 0u || blCurSnap == 0xffffffffu || blVerboseLog()) {
                IOLog("HOUJI-BL: applied DCS=51 level=%u result=%d\n", level, rc);
            }
            if (stillZero) {
                __atomic_store_n(&gPanelBlankAtomic, 1u, __ATOMIC_RELEASE);
                houji_battery_set_display_blank(1);
                if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(1);
                if (panelOn && !blDcsOff && dcs28Enabled) {
                    int rc28 = -2;
                    for (unsigned retry = 0; retry < 4 && rc28 == -2; ++retry) {
                        rc28 = sendDisplayPower(command, false);
                        if (rc28 == -2) IOSleep(8);
                    }
                    IOLog("HOUJI-BL: blank DCS=28 result=%d\n", rc28);
                    if (rc28 == 1) {
                        blDcsOff = true;
                    }
                }
            }
            if (command.failed) break;
            continue;
        }

        if (doPower) {
            handled = desired;
            const bool nextOn = (desired == 2);
            if (nextOn == panelOn) continue;

            if (nextOn) {
                IOLog("HOUJI-PANEL: waking after a post-request framebuffer copy\n");
            }
            int result = -2;
            for (unsigned retry = 0; retry < 4 && result == -2; ++retry) {
                IOLockLock(gPanelLock);
                const unsigned curDesired = gPanelRequested;
                IOLockUnlock(gPanelLock);
                if (curDesired != desired) break;
                result = sendDisplayPower(command, nextOn);
                if (result == -2) IOSleep(10);
            }
            IOLog("HOUJI-PANEL: applied on=%u DCS=%x result=%d\n",
                  nextOn ? 1u : 0u, nextOn ? 0x29u : 0x28u, result);
            if (result == 1) {
                panelOn = nextOn;
                blDcsOff = !nextOn;
                __atomic_store_n(&gPanelBlankAtomic, nextOn ? 0u : 1u, __ATOMIC_RELEASE);
                houji_battery_set_display_blank(nextOn ? 0 : 1);
                if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(nextOn ? 0 : 1);
                /* Restore last user OLED brightness immediately after DCS 0x29 wake. */
                if (nextOn) {
                    IOLockLock(gPanelLock);
                    if (gBlCur <= HBL_MAX && !(gBlReq & 0x80000000u) && !gBlWakeHold) {
                        gBlReq = 0x80000000u | gBlCur;
                        gBlCur = 0xffffffffu;
                    }
                    IOLockUnlock(gPanelLock);
                }
            } else if (command.failed) {
                break;
            }
        }
    }

    IOLockLock(gPanelLock);
    gPanelEnabled = 0;
    gBlWakeHold = false;
    gBlWakeRamping = false;
    __atomic_store_n(&gBlWakePendingAtomic, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanelBlankAtomic, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(gPanelLock);
    map->release();
    thread_terminate(current_thread());
}
} // namespace

extern "C" void houji_panel_power_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("houji-panel-power", &enabled, sizeof(enabled)) || enabled != 1) {
        return;
    }
    if (!gPanelLock) {
        gPanelLock = IOLockAlloc();
        if (!gPanelLock) return;
    }
    thread_t thread = nullptr;
    const kern_return_t rc = kernel_thread_start(panelProbeThread, nullptr, &thread);
    IOLog("HOUJI-PANEL: probe thread=%d\n", (int)rc);
    if (rc == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    }
}

extern "C" void houji_panel_observe(uint32_t selector, const uint64_t *scalars, uint32_t scalarCount)
{
    if (selector != 12 || !scalars || scalarCount != 1 || scalars[0] > 1 || !gPanelLock) {
        return;
    }
    if (!__atomic_load_n(&gPanelEnabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    char name[32];
    name[0] = 0;
    proc_selfname(name, sizeof(name));
    if (strncmp(name, "backboardd", sizeof("backboardd")) != 0 ||
        (proc_selfcsflags() & kCSPlatformBinary) == 0) {
        return;
    }
    const unsigned desired = static_cast<unsigned>(scalars[0]) + 1u;
    /* Guard against backboardd's boot-time on=0 (~68.5s) so boot logo never blanks. */
    if (desired == 1 && mach_absolute_time() < kBootGuardTicks) {
        return;
    }
    IOLockLock(gPanelLock);
    if (desired != gPanelRequested) {
        if (desired == 2) {
            gPanelWakeAt = mach_absolute_time();
            /* Release blank clamp immediately on wake request so CPU/GPU/touch wake with zero lag. */
            __atomic_store_n(&gPanelBlankAtomic, 0u, __ATOMIC_RELEASE);
        }
        gPanelRequested = desired;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
        IOLockUnlock(gPanelLock);
        if (desired == 2) houji_cpu_hotplug_wake_hint();
        IOLog("HOUJI-PANEL: backboardd requested on=%u\n", desired - 1u);
        return;
    }
    IOLockUnlock(gPanelLock);
}

extern "C" void houji_panel_set_power_state(unsigned on)
{
    if (on > 1u || !gPanelLock) {
        return;
    }
    if (!__atomic_load_n(&gPanelEnabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    const unsigned desired = on + 1u;
    /* Guard against boot-time power-off so Apple logo / initial Lock Screen never blanks. */
    if (desired == 1 && mach_absolute_time() < kBootGuardTicks) {
        return;
    }
    IOLockLock(gPanelLock);
    if (desired != gPanelRequested) {
        if (desired == 2) {
            gPanelWakeAt = mach_absolute_time();
            __atomic_store_n(&gPanelBlankAtomic, 0u, __ATOMIC_RELEASE);
        }
        gPanelRequested = desired;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
        IOLockUnlock(gPanelLock);
        if (desired == 2) houji_cpu_hotplug_wake_hint();
        IOLog("HOUJI-PANEL: power-state requested on=%u\n", on);
        return;
    }
    IOLockUnlock(gPanelLock);
}

extern "C" void houji_panel_frame_presented(uint64_t startedAt, uint64_t copiedBytes)
{
    constexpr uint64_t kCanvasBytes = 1200ULL * 2670ULL * 4ULL;
    if (copiedBytes < kCanvasBytes || !gPanelLock) return;
    if (!__atomic_load_n(&gPanelEnabled, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&gPanelRequested, __ATOMIC_ACQUIRE) != 2) return;

    IOLockLock(gPanelLock);
    if (gPanelEnabled && gPanelRequested == 2 && gPanelWakeAt &&
        startedAt > gPanelWakeAt && gPanelReadyAt != gPanelWakeAt) {
        gPanelReadyAt = gPanelWakeAt;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
    }
    IOLockUnlock(gPanelLock);
}

extern "C" int houji_panel_wake_pending(void)
{
    return (__atomic_load_n(&gBlWakePendingAtomic, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" int houji_panel_is_blank(void)
{
    return (__atomic_load_n(&gPanelBlankAtomic, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" void houji_panel_wake_frame(uint64_t startedAt, int visible)
{
    (void)startedAt;
    if (!gPanelLock || __atomic_load_n(&gBlWakePendingAtomic, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    bool released = false;
    uint32_t target = 0;
    uint32_t vis = 0;
    uint32_t blk = 0;
    uint64_t dtTicks = 0;

    IOLockLock(gPanelLock);
    if (gBlWakeHold) {
        if (visible == 0) {
            /* Absorb black cutout frames while DCS 0x51 remains 0. */
            gBlWakeVisCount = 0;
            gBlWakeFirstVisAt = 0;
            ++gBlWakeBlackCount;
        } else {
            ++gBlWakeVisCount;
            if (gBlWakeVisCount == 1u) {
                gBlWakeFirstVisAt = mach_absolute_time();
                IOLockWakeup(gPanelLock, &gPanelRequested, false);
            } else {
                gBlWakeHold = false;
                __atomic_store_n(&gBlWakePendingAtomic, 0u, __ATOMIC_RELEASE);
                target = gBlWakeTarget;
                vis = gBlWakeVisCount;
                blk = gBlWakeBlackCount;
                dtTicks = mach_absolute_time() - gBlWakeAt;
                gBlReq = 0x80000000u | target;
                IOLockWakeup(gPanelLock, &gPanelRequested, false);
                released = true;
            }
        }
    }
    IOLockUnlock(gPanelLock);

    if (released) {
        IOLog("HOUJI-BL: wake-frame release target=%u vis=%u blk=%u dt_ms=%llu\n",
              target, vis, blk, (unsigned long long)ticksToMs(dtTicks));
    }
}

extern "C" int houji_panel_try_set_properties(OSObject *obj)
{
    if (!obj || !gPanelLock) return 0;
    OSDictionary *dict = OSDynamicCast(OSDictionary, obj);
    if (!dict) return 0;

    bool isNits = false;
    uint32_t rawVal = 0;
    uint32_t level = 0;

    if (OSObject *nitsObj = dict->getObject("brightness-nits")) {
        OSNumber *nitsNum = OSDynamicCast(OSNumber, nitsObj);
        if (!nitsNum) return 0;
        const int32_t nitsFixed = static_cast<int32_t>(nitsNum->unsigned32BitValue());
        isNits = true;
        rawVal = (nitsFixed > 0) ? static_cast<uint32_t>(nitsFixed) : 0u;
        level = nitsFixedToLevel(nitsFixed);
    } else if (OSObject *val = dict->getObject("brightness")) {
        OSNumber *num = OSDynamicCast(OSNumber, val);
        if (!num) {
            OSDictionary *sub = OSDynamicCast(OSDictionary, val);
            if (!sub) return 0;
            num = OSDynamicCast(OSNumber, sub->getObject("value"));
            if (!num) return 0;
        }
        uint32_t fraction = num->unsigned32BitValue();
        if (fraction > HBL_SCALE) fraction = HBL_SCALE;
        rawVal = fraction;
        if (fraction > 0) {
            level = (uint32_t)(((uint64_t)fraction * (uint64_t)fraction * HBL_MAX) >> 32);
            if (level < HBL_MIN) level = HBL_MIN;
        }
    } else {
        /* Acknowledge CoreBrightness auxiliary modern-backlight registry writes cleanly. */
        if (dict->getObject("DisplayBrightnessSliderPosition") ||
            dict->getObject("DisplayBrightnessNitsNVRAM") ||
            dict->getObject("DisplayBrightness") ||
            dict->getObject("brightness-nits-cap") ||
            dict->getObject("BLNitsCap") ||
            dict->getObject("PreStrobeConfigNits")) {
            return 1;
        }
        return 0;
    }

    const uint32_t nitsWhole = rawVal >> 16;
    const uint32_t nitsFrac = ((rawVal & 0xffffu) * 100u) >> 16;

    IOLockLock(gPanelLock);
    if (gBlBootHold) {
        gBlBootDeferred = 0x80000000u | level;
        IOLockUnlock(gPanelLock);
        if (isNits) {
            IOLog("HOUJI-BL: boot-hold deferred nits=%u.%02u -> level=%u\n",
                  nitsWhole, nitsFrac, level);
        } else {
            IOLog("HOUJI-BL: boot-hold deferred fraction=%u -> level=%u\n",
                  rawVal, level);
        }
        return 1;
    }
    if (level == 0) {
        gBlWakeHold = false;
        gBlWakeRamping = false;
        gBlWakeTarget = 0;
        gBlWakeVisCount = 0;
        gBlWakeFirstVisAt = 0;
        __atomic_store_n(&gBlWakePendingAtomic, 0u, __ATOMIC_RELEASE);
        gBlReq = 0x80000000u;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
        IOLockUnlock(gPanelLock);
        if (isNits) {
            IOLog("HOUJI-BL: set nits=%u.%02u -> level=0\n", nitsWhole, nitsFrac);
        } else {
            IOLog("HOUJI-BL: set fraction=%u -> level=0\n", rawVal);
        }
        return 1;
    }
    gBlManualAt = mach_absolute_time();
    const bool unblanked = (__atomic_exchange_n(&gPanelBlankAtomic, 0u, __ATOMIC_ACQ_REL) != 0u);
    if (gBlWakeHold) {
        gBlWakeTarget = level;
        IOLockUnlock(gPanelLock);
        if (unblanked) { houji_battery_set_display_blank(0);
        if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(0); houji_cpu_hotplug_wake_hint(); }
        IOLog("HOUJI-BL: wake-hold target=%u\n", level);
        return 1;
    }
    if (gBlCur == 0) {
        gBlWakeHold = true;
        gBlWakeRamping = true;
        gBlWakeTarget = level;
        gBlWakeAt = mach_absolute_time();
        gBlWakeFirstVisAt = 0;
        gBlWakeVisCount = 0;
        gBlWakeBlackCount = 0;
        gBlReq = 0;
        __atomic_store_n(&gBlWakePendingAtomic, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
        IOLockUnlock(gPanelLock);
        if (unblanked) { houji_battery_set_display_blank(0);
        if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(0); houji_cpu_hotplug_wake_hint(); }
        IOLog("HOUJI-BL: wake-hold target=%u\n", level);
        return 1;
    }
    if (level == gBlCur && !(gBlReq & 0x80000000u)) {
        IOLockUnlock(gPanelLock);
        if (unblanked) { houji_battery_set_display_blank(0);
        if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(0); houji_cpu_hotplug_wake_hint(); }
        return 1;
    }
    gBlReq = 0x80000000u | level;
    IOLockWakeup(gPanelLock, &gPanelRequested, false);
    IOLockUnlock(gPanelLock);
    if (unblanked) { houji_battery_set_display_blank(0);
        if (&houji_dpu_vblank_suspend) houji_dpu_vblank_suspend(0); houji_cpu_hotplug_wake_hint(); }
    if (blVerboseLog()) {
        if (isNits) {
            IOLog("HOUJI-BL: set nits=%u.%02u -> level=%u\n", nitsWhole, nitsFrac, level);
        } else {
            IOLog("HOUJI-BL: set fraction=%u -> level=%u\n", rawVal, level);
        }
    }
    return 1;
}

extern "C" void houji_panel_als_update(uint32_t lux)
{
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        PE_parse_boot_argn("houji-als", &gAlsEnabled, sizeof gAlsEnabled);
    }
    if (!gAlsEnabled || !gPanelLock || gBlBootHold || gBlWakeHold) return;
    if (__atomic_load_n(&gPanelBlankAtomic, __ATOMIC_ACQUIRE) != 0u) return;

    const uint64_t now = mach_absolute_time();
    if (gBlManualAt && ticksToMs(now - gBlManualAt) < 60000ULL) return;

    /* Exponential low-pass filter on lux (3/4 old + 1/4 new). */
    if (gAlsLuxSmooth == 0xffffffffu) gAlsLuxSmooth = lux;
    else gAlsLuxSmooth = (gAlsLuxSmooth * 3u + lux) / 4u;

    /* Smooth piecewise-logarithmic indoor/outdoor lux -> OLED backlight level curve. */
    uint32_t target = HBL_MIN;
    const uint32_t lx = gAlsLuxSmooth;
    if (lx <= 10u) {
        target = HBL_MIN + (lx * 180u) / 10u;
    } else if (lx <= 100u) {
        target = HBL_MIN + 180u + ((lx - 10u) * 520u) / 90u;
    } else if (lx <= 1000u) {
        target = HBL_MIN + 700u + ((lx - 100u) * 1400u) / 900u;
    } else if (lx <= 10000u) {
        target = HBL_MIN + 2100u + ((lx - 1000u) * (HBL_MAX - HBL_MIN - 2100u)) / 9000u;
    } else {
        target = HBL_MAX;
    }
    if (target < HBL_MIN) target = HBL_MIN;
    if (target > HBL_MAX) target = HBL_MAX;

    IOLockLock(gPanelLock);
    if (!gBlBootHold && !gBlWakeHold && __atomic_load_n(&gPanelBlankAtomic, __ATOMIC_ACQUIRE) == 0u) {
        const uint32_t cur = (gBlCur != 0xffffffffu) ? gBlCur : target;
        const uint32_t diff = (target > cur) ? (target - cur) : (cur - target);
        if (diff >= 48u) {
            /* Gentle ramp step (max +/-128 per update) for flicker-free OLED auto-brightness. */
            uint32_t next = target;
            if (target > cur + 128u) next = cur + 128u;
            else if (cur > target + 128u) next = cur - 128u;
            gBlReq = 0x80000000u | next;
            IOLockWakeup(gPanelLock, &gPanelRequested, false);
        }
    }
    IOLockUnlock(gPanelLock);
}

extern "C" void houji_panel_boot_ui_ready(void)
{
    if (!gPanelLock) return;
    IOLockLock(gPanelLock);
    if (!gBlBootHold) {
        IOLockUnlock(gPanelLock);
        return;
    }
    gBlBootHold = false;
    const uint32_t deferred = gBlBootDeferred;
    gBlBootDeferred = 0;
    if (deferred & 0x80000000u) {
        gBlReq = deferred;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
    }
    IOLockUnlock(gPanelLock);
    IOLog("HOUJI-BL: boot-hold released deferred=%u level=%u\n",
          (deferred & 0x80000000u) ? 1u : 0u, deferred & 0xfffu);
}
