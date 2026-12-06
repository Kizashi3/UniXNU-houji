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
void houji_panel_frame_presented(uint64_t startedAt, uint64_t copiedBytes);
int houji_panel_try_set_properties(OSObject *obj);
void houji_panel_boot_ui_ready(void);
void houji_battery_set_display_blank(int blank);
}

namespace {
constexpr uint64_t kDsi0Phys = 0x0ae94000ULL;
constexpr uint64_t kDsi0Size = 0x4000ULL;
constexpr uint64_t kBootGuardTicks = 0x67000000ULL; /* ~90s @ 19.2MHz / ~72s @ 24MHz */
constexpr uint64_t kCSPlatformBinary = 0x04000000ULL;

IOLock *gPanelLock = nullptr;
unsigned gPanelEnabled = 0;
unsigned gPanelRequested = 0; /* 0=none, 1=off, 2=on */
uint64_t gPanelWakeAt = 0;
uint64_t gPanelReadyAt = 0;

uint32_t gBlReq = 0;          /* bit 31 = pending, bits 11:0 = target level */
uint32_t gBlCur = 0xffffffffu;
bool gBlBootHold = true;      /* hold constant boot brightness until Lock Screen presents */
uint32_t gBlBootDeferred = 0; /* bit 31 = deferred level pending */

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

    IOLockLock(gPanelLock);
    gPanelEnabled = 1;
    IOLockUnlock(gPanelLock);

    for (;;) {
        uint32_t blPending = 0;
        unsigned desired = 0;
        bool doPower = false;

        IOLockLock(gPanelLock);
        for (;;) {
            if (panelOn && (gBlReq & 0x80000000u)) {
                blPending = gBlReq;
                gBlReq = 0;
                break;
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

        if (blPending & 0x80000000u) {
            uint32_t level = blPending & 0xfffu;
            if (level == gBlCur) continue;

            /* Smooth ~200 ms iPhone-style exponential OLED lock-screen fade-out. */
            if (level == 0 && gBlCur > HBL_MIN && gBlCur <= HBL_MAX) {
                uint32_t next = (gBlCur * 13u) >> 4;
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
            }

            const int rc = sendBacklightLevel(command, level);
            if (rc == 1) {
                gBlCur = level;
            }
            IOLog("HOUJI-BL: applied DCS=51 level=%u result=%d\n", level, rc);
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
                houji_battery_set_display_blank(nextOn ? 0 : 1);
                /* Restore last user OLED brightness immediately after DCS 0x29 wake. */
                if (nextOn && gBlCur <= HBL_MAX) {
                    IOLockLock(gPanelLock);
                    if (!(gBlReq & 0x80000000u)) {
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
        }
        gPanelRequested = desired;
        IOLockWakeup(gPanelLock, &gPanelRequested, false);
        IOLockUnlock(gPanelLock);
        IOLog("HOUJI-PANEL: backboardd requested on=%u\n", desired - 1u);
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

extern "C" int houji_panel_try_set_properties(OSObject *obj)
{
    if (!obj || !gPanelLock) return 0;
    OSDictionary *dict = OSDynamicCast(OSDictionary, obj);
    if (!dict) return 0;
    OSObject *val = dict->getObject("brightness");
    if (!val) return 0;
    OSNumber *num = OSDynamicCast(OSNumber, val);
    if (!num) {
        OSDictionary *sub = OSDynamicCast(OSDictionary, val);
        if (!sub) return 0;
        num = OSDynamicCast(OSNumber, sub->getObject("value"));
        if (!num) return 0;
    }
    uint32_t fraction = num->unsigned32BitValue();
    if (fraction > HBL_SCALE) fraction = HBL_SCALE;
    uint32_t level = 0;
    if (fraction > 0) {
        level = (uint32_t)(((uint64_t)fraction * (uint64_t)fraction * HBL_MAX) >> 32);
        if (level < HBL_MIN) level = HBL_MIN;
    }
    IOLockLock(gPanelLock);
    if (gBlBootHold) {
        gBlBootDeferred = 0x80000000u | level;
        IOLockUnlock(gPanelLock);
        IOLog("HOUJI-BL: boot-hold deferred fraction=%u -> level=%u\n", fraction, level);
        return 1;
    }
    gBlReq = 0x80000000u | level;
    IOLockWakeup(gPanelLock, &gPanelRequested, false);
    IOLockUnlock(gPanelLock);
    IOLog("HOUJI-BL: set fraction=%u -> level=%u\n", fraction, level);
    return 1;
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
