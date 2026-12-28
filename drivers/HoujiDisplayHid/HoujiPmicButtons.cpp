#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
void thread_deallocate(thread_t thread);
IOReturn houji_native_touch_consumer_report(uint8_t mask);
void houji_pmic_buttons_start(void);
int houji_panel_is_blank(void);
void houji_cpu_hotplug_wake_hint(void);
void houji_sensors_note_power_press(void);
int houji_sensors_rtw_suppress_power(int panel_blank);
}

static volatile uint32_t gHoujiSpmiBusLock = 0;

extern "C" void houji_spmi_lock(void)
{
    for (uint32_t i = 0; i < 50000u; ++i) {
        if (__atomic_exchange_n(&gHoujiSpmiBusLock, 1u, __ATOMIC_ACQUIRE) == 0u) return;
        IODelay(1);
    }
}

extern "C" void houji_spmi_unlock(void)
{
    __atomic_store_n(&gHoujiSpmiBusLock, 0u, __ATOMIC_RELEASE);
}

namespace {
constexpr uint64_t kCore = 0x0c400000ULL;
constexpr uint64_t kCoreSize = 0x4000ULL;
constexpr uint64_t kConfigBase = 0x0c42c000ULL;
constexpr uint64_t kConfigOffset = 0x1000ULL; /* 0x0c42d000 - 0x0c42c000 */
constexpr uint64_t kConfigSize = 0x4000ULL;
constexpr uint64_t kObserver = 0x0c440000ULL;
constexpr uint64_t kObserverSize = 0x8000ULL;

constexpr unsigned kPonPpid = 0x013u;
constexpr unsigned kGpioPpid = 0x18du;
constexpr unsigned kRtcPpid = 0x061u;

constexpr unsigned kPower = 1u;
constexpr unsigned kVolumeUp = 2u;
constexpr unsigned kVolumeDown = 4u;
constexpr unsigned kPeriodMs = 10u;
constexpr unsigned kBlankPeriodMs = 10u;

/* Calibrated against TWRP probe at 2026-11-27 11:56:45 +08:00 (03:56:45 UTC). */
constexpr uint64_t kRtcEpochOffset = 1795420969ULL;

IOMemoryMap *mapMmio(uint64_t phys, uint64_t size, bool readOnly)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
    if (readOnly) opts |= kIOMapReadOnly;
    IOMemoryMap *map = mem->map(opts);
    mem->release();
    return map;
}

unsigned findApid(volatile uint32_t *core, volatile uint32_t *config,
                  unsigned apids, unsigned ppid)
{
    unsigned result = apids;
    for (unsigned i = 0; i < apids; ++i) {
        const unsigned map = core[0x2000 / 4 + i];
        if ((map & 0x010fff00u) == (0x01000000u | (ppid << 8)) &&
            (config[i] & 7u) == 0u) {
            if (result != apids) return apids;
            result = i;
        }
    }
    return result;
}

unsigned findApidAnyOwner(volatile uint32_t *core, unsigned apids, unsigned ppid)
{
    for (unsigned i = 0; i < apids; ++i) {
        const unsigned map = core[0x2000 / 4 + i];
        if ((map & 0x010fff00u) == (0x01000000u | (ppid << 8))) {
            return i;
        }
    }
    return apids;
}

int readStatusByte(volatile uint32_t *observer, unsigned apid)
{
    houji_spmi_lock();
    volatile uint32_t *channel = observer + 8 * apid;
    /* EE0 observer EXT_READL, 1 byte of INT_RT_STS (0x10). No PMIC register writes. */
    channel[0] = (1u << 27) | (0x10u << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    int res = -2;
    for (unsigned i = 0; i < 200; ++i) {
        const unsigned status = channel[2];
        if (status & 1u) {
            res = (status & 0xeu) ? -1 : (int)(channel[6] & 0xffu);
            break;
        }
        IODelay(2);
    }
    houji_spmi_unlock();
    return res;
}

void syncHardwareRtc(volatile uint32_t *core, volatile uint32_t *observer, unsigned apids)
{
    const unsigned rtcApid = findApidAnyOwner(core, apids, kRtcPpid);
    if (rtcApid >= apids) {
        IOLog("HOUJI-RTC: probe fail apid=%u status=0xdead\n", rtcApid);
        return;
    }
    volatile uint32_t *channel = observer + 8 * rtcApid;
    /* EXT_READL 4 bytes (count-1=3) from RTC_RW reg 0x48..0x4B. */
    channel[0] = (1u << 27) | (0x48u << 4) | 3u;
    __asm__ volatile("dsb sy" ::: "memory");
    unsigned status = 0xffffu;
    for (unsigned i = 0; i < 100; ++i) {
        status = channel[2];
        if (status & 1u) break;
        IODelay(2);
    }
    if (!(status & 1u) || (status & 0xeu)) {
        IOLog("HOUJI-RTC: probe fail apid=%u status=0x%x\n", rtcApid, status);
        return;
    }
    const uint32_t rtc = channel[6];
    const uint64_t unixSecs = (uint64_t)rtc + kRtcEpochOffset;
    clock_set_calendar_microtime((clock_sec_t)unixSecs, 0);
    IOLog("HOUJI-RTC: apid=%u rtc=%u unix=%llu\n", rtcApid, rtc, (unsigned long long)unixSecs);
}

void sampleKeys(void *, wait_result_t)
{
    IOSleep(2000);
    IOMemoryMap *coreMap = mapMmio(kCore, kCoreSize, true);
    IOMemoryMap *cfgMap = mapMmio(kConfigBase, kConfigSize, true);
    IOMemoryMap *obsMap = nullptr;
    if (!coreMap || !cfgMap) {
        IOLog("HOUJI-PMICBTN: core/config mapping failed\n");
        goto cleanup;
    }
    {
        volatile uint32_t *hw = reinterpret_cast<volatile uint32_t *>(coreMap->getVirtualAddress());
        const unsigned version = hw[0];
        const unsigned apids = hw[1] & 0x7ffu;
        if (version < 0x70000000u || version >= 0x80000000u || apids == 0 || apids > 1024) {
            IOLog("HOUJI-PMICBTN: unexpected arbiter version=%x apids=%u\n", version, apids);
            goto cleanup;
        }
        volatile uint32_t *mapping = reinterpret_cast<volatile uint32_t *>(
            cfgMap->getVirtualAddress() + kConfigOffset);
        const unsigned pon = findApid(hw, mapping, apids, kPonPpid);
        const unsigned gpio = findApid(hw, mapping, apids, kGpioPpid);
        IOLog("HOUJI-PMICBTN: count=%u pon-apid=%u gpio-apid=%u\n", apids, pon, gpio);

        obsMap = mapMmio(kObserver, kObserverSize, false);
        if (!obsMap) {
            IOLog("HOUJI-PMICBTN: observer mapping failed\n");
            goto cleanup;
        }
        volatile uint32_t *obs = reinterpret_cast<volatile uint32_t *>(obsMap->getVirtualAddress());

        /* Calibrate wall clock immediately from PMK8550 hardware RTC. */
        syncHardwareRtc(hw, obs, apids);

        if (pon == apids || gpio == apids) {
            goto cleanup;
        }

        /* Allow IOHIDEventDriver to finish attaching before emitting key reports. */
        IOSleep(14000);

        unsigned previous = 0, prevPhysical = 0, repeats = 0, reported = 0;
        bool armed = false, suppressPower = false;
        for (;;) {
            const int ponStatus = readStatusByte(obs, pon);
            const int gpioStatus = ponStatus < 0 ? -3 : readStatusByte(obs, gpio);
            if (ponStatus < 0 || gpioStatus < 0) {
                static unsigned obsErrs = 0;
                if (++obsErrs <= 16u || (obsErrs % 100u) == 0u) {
                    IOLog("HOUJI-PMICBTN: transient observer error #%u pon=%d gpio=%d\n", obsErrs, ponStatus, gpioStatus);
                }
                IOSleep(50);
                continue;
            }
            const unsigned state = ((ponStatus & 0x80) ? kPower : 0u) |
                                   ((gpioStatus & 1) ? 0u : kVolumeUp) |
                                   ((ponStatus & 0x40) ? kVolumeDown : 0u);
            if (armed) {
                const bool pwrRising = ((state & kPower) != 0u) && ((prevPhysical & kPower) == 0u);
                if (pwrRising) {
                    houji_sensors_note_power_press();
                    const int isBlank = houji_panel_is_blank();
                    if (houji_sensors_rtw_suppress_power(isBlank)) {
                        suppressPower = true;
                        IOLog("HOUJI-PMICBTN: suppressed redundant kPower press within RTW wake window (blank=%d)\n", isBlank);
                    }
                } else if ((state & kPower) == 0u) {
                    suppressPower = false;
                }
            }
            prevPhysical = state;
            const unsigned effState = suppressPower ? (state & ~kPower) : state;

            if (previous != effState) {
                previous = effState;
                repeats = 0;
            } else if (repeats < 1) {
                ++repeats;
            }
            if (!armed) {
                if (repeats == 1 && effState == 0) {
                    armed = true;
                    IOLog("HOUJI-PMICBTN: ready (10ms prio=81 instant-press + RTW-interlock), kPower=1 kVolumeUp=2 kVolumeDown=4\n");
                }
            } else if (reported != effState) {
                /* PM8550 PON_HLOS (KPDPWR/RESIN) and PMIC GPIO already hardware-debounce presses.
                 * Report press edges on the very first sample for instant short-tap response, and
                 * require 1 extra 10ms confirmation tick on release so quick taps always emit a
                 * clean >= 20ms HID pulse without mechanical release bounce. */
                const bool hasNewPress = (effState & ~reported) != 0u;
                if (hasNewPress || repeats == 1) {
                    if ((effState & kPower) && houji_panel_is_blank()) {
                        houji_cpu_hotplug_wake_hint();
                    }
                    const IOReturn status = houji_native_touch_consumer_report((uint8_t)effState);
                    IOLog("HOUJI-PMICBTN: old=%x new=%x HID-return=%x\n",
                          reported, effState, (unsigned)status);
                    if (status != kIOReturnSuccess) {
                        IOSleep(50);
                        continue;
                    }
                    reported = effState;
                }
            }
            IOSleep((houji_panel_is_blank() && effState == 0u && reported == 0u) ? kBlankPeriodMs : kPeriodMs);
        }
        if (reported && houji_native_touch_consumer_report(0) != kIOReturnSuccess) {
            IOLog("HOUJI-PMICBTN: final key release failed\n");
        }
    }

cleanup:
    if (obsMap) obsMap->release();
    if (cfgMap) cfgMap->release();
    if (coreMap) coreMap->release();
    IOLog("HOUJI-PMICBTN: sampling ended\n");
    thread_terminate(current_thread());
}
} // namespace

extern "C" void houji_pmic_buttons_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("houji-pmic-buttons", &enabled, sizeof(enabled)) || enabled != 1) {
        return;
    }
    thread_t thread = nullptr;
    const kern_return_t rc = kernel_thread_start_priority(sampleKeys, nullptr, 81, &thread);
    IOLog("HOUJI-PMICBTN: thread=%d\n", (int)rc);
    if (rc == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    }
}
