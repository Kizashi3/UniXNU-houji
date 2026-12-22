// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, Qualcomm SM8650) USB DWC3 Device Controller behind Apple's native iOS 18.6.2 (22G100) stack.
// Subclasses AppleUSBXDCI (com.apple.driver.AppleUSBXDCI) so IOUSBDeviceFamily, AppleUSBDeviceMux,
// configd USBDeviceConfiguration, usbmuxd, and lockdownd run unmodified.
//
// SM8650 / houji hardware facts verified from live Xiaomi 14 FDT + mainline Linux v6.12
// (sm8650.dtsi, gcc-sm8650.c, tcsrcc-sm8650.c, phy-qcom-snps-eusb2.c, phy-qcom-qmp-combo.c):
//   - DWC3 core 0x0a600000, Apple window 0x0a60c000, QSCRATCH 0x0a6f8800, GIC SPI 133 (INTID 165)
//   - GCC 0x00100000, TCSR 0x01ff1000 (+0x108 USB3 clkref, +0x118 USB2 clkref)
//   - eUSB2 PHY 0x088e3000, QMP USB3/DP Combo PHY 0x088e8000 (no PS5169 retimer on houji)
//   - Orientation GPIO: TLMM 0x0f100000 GPIO 29 (usb3phy_portselect_gpio)
//   - PM8550B eUSB2 repeater: SPMI v7 0x0c400000 SID 7 peripheral 0xfd
//   - APPS SMMU 0x15000000 SID 0x40 (dma-coherent Stage-1 identity map 2..64 GiB)
//   - RPMh RSC DRV2 0x17a20000 TCS 2, cmd-db 0x81c60000:
//       ldoi1=880mV, ldoi3=1200mV, ldob15=1800mV, ldob5=3104mV, ldog3=912mV, xo.lvl=3, SN2=2500MB/s

#include "OriginalUsbXdciABI.h"
#include "QcomEusb2Phy.h"
#include "QcomQmpUsb3.h"
#include "QcomRpmh.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);

// Diagnostic stats array (matches UniXNU QcomDwc3 layout):
// [0] stage (<0 = failed stage), [1] GSNPSID, [2] GHWPARAMS0, [3] GHWPARAMS3, [4] GHWPARAMS7,
// [5] GDSC USB30, [6] GDSC PHY, [7] SMMU slot | bank << 16, [8] repeater status | apid << 16,
// [9] RPMh rails mask | 0x80000000 if SN2 OK, [10] VBUS HS override reg,
// [11] interrupts, [12] powerOn calls, [13] powerOff calls, [14] controllerReset rc,
// [15] DSTS at powerOn, [16] DCFG after reset, [17] GCTL after reset, [18] GUSB2PHYCFG after reset,
// [19] start result, [20] power state request rc, [21] kext load rc,
// [22] GSBUSCFG0, [23] GSBUSCFG1, [24] GUCTL1, [25] SMMU GFSR, [26] DSTS, [27] DALEPENA,
// [28] GEVNTCOUNT, [29] DEPCMD EP0 OUT, [30] SMMU CB FSR, [31] GEVNTSIZ,
// [33] QMP PCS status, [34] orientation GPIO, [35] role transitions | device<<16,
// [36] LTSSM states seen bitmask, [37] GDBGLTSSM, [38] GUSB3PIPECTL, [39] cycle step.
volatile uint32_t native_usb_stats[54];
}

namespace {

constexpr uint64_t kCore        = 0x0a600000ULL;
constexpr uint64_t kAppleWindow = kCore + 0xc000ULL;
constexpr uint64_t kQscratch    = kCore + 0xf8800ULL;
constexpr uint64_t kGcc         = 0x00100000ULL;
constexpr uint64_t kTcsr        = 0x01ff1000ULL;   // SM8650: +0x108 USB3 clkref, +0x118 USB2 clkref
constexpr uint64_t kPhy         = 0x088e3000ULL;
constexpr uint64_t kQmp         = 0x088e8000ULL;
constexpr uint64_t kTlmm        = 0x0f100000ULL;
constexpr uint64_t kSmmu        = 0x15000000ULL;
constexpr uint64_t kRsc         = 0x17a20000ULL;
constexpr uint64_t kCmdDb       = 0x81c60000ULL;

constexpr uint32_t kCmdDbSize   = 0x20000u;
constexpr uint32_t kIrq         = 133u + 32u;      // GIC SPI 133 -> INTID 165
constexpr uint32_t kSid         = 0x40u;           // USB30_PRIM stream ID on SM8650
constexpr uint32_t kOrientGpio  = 29u;             // Xiaomi 14 usb3phy_portselect_gpio
constexpr unsigned kOwnedTcs    = 2u;              // SM8650 ACTIVE_TCS=3 (TCS 1 used by ADSP/Touch)

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

Region gGcc, gScratch, gPhy, gTcsrMap, gSmmu;
IOLock *gHwLock;
bool gSuperSpeed;
bool gAllowSuperSpeed = true;
int gFlipOverride = -1;
bool gAlwaysOn = false;

inline void stage(int value) {
    native_usb_stats[0] = static_cast<uint32_t>(value);
}

inline void barrier() {
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10u; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}

bool gccUpdate32(volatile uint32_t *reg, uint32_t clear, uint32_t set) {
    if (!reg) return false;
    if (gHwLock) IOLockLock(gHwLock);
    const uint32_t v = (*reg & ~clear) | set;
    *reg = v;
    barrier();
    if (gHwLock) IOLockUnlock(gHwLock);
    return true;
}

// RPMh power rails for SM8650 Xiaomi 14 (eUSB2 PHY, PM8550B repeater, QMP USB3 PHY, XO, SN2 NoC).
bool powerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    bool ok = mapRegion(dbw, kCmdDb, kCmdDbSize) && mapRegion(rsc, kRsc, 0x10000);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = dbw.va[i / 4];
            memcpy(db + i, &w, 4);
        }
        const uint32_t drvId = rsc.va[0];
        const QcomRscLayout layout = qcom_rsc_layout(drvId);
        const uint32_t tcsBase = 0xd00u + kOwnedTcs * layout.tcs_stride;
        const uint32_t tcsBit = 1u << kOwnedTcs;

        // Do NOT set IRQ_ENABLE bit for TCS 2: GIC SPI 5 is owned by HoujiAdspTransport (TCS 1 only).
        // Poll TCS status + CMD0 status (ISSUED|COMPL) directly, matching HoujiTouchSpi.
        auto send = [&](uint32_t address, uint32_t value) -> bool {
            if (!waitBits(rsc.va + (tcsBase + layout.status) / 4, 1u, 1u, 20)) {
                IOLog("HOUJI USB: rpmh tcs%u busy before addr=%#x status=%#x\n",
                      kOwnedTcs, address, rsc.va[(tcsBase + layout.status) / 4]);
                return false;
            }
            rsc.va[(0xd00u + layout.irq_clear) / 4] = tcsBit;
            barrier();
            QcomRpmhWrite writes[16];
            const unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, &address, &value, 1, writes, 16);
            if (!n) return false;
            for (unsigned i = 0; i < n; ++i) {
                rsc.va[(0xd00u + writes[i].offset) / 4] = writes[i].value;
                barrier();
            }
            bool done = false;
            const uint32_t cmdStatusOff = tcsBase + layout.cmd_data + 4u;
            const uint32_t cmdDoneMask = (1u << 8) | (1u << 16);
            for (unsigned i = 0; i < 500; ++i) {
                const uint32_t st  = rsc.va[(tcsBase + layout.status) / 4];
                const uint32_t cst = rsc.va[cmdStatusOff / 4];
                if (st && st != 0xffffffffu && cst != 0xffffffffu && (cst & cmdDoneMask) == cmdDoneMask) {
                    done = true;
                    break;
                }
                IODelay(100);
            }
            if (!done) {
                IOLog("HOUJI USB: rpmh tcs%u timeout addr=%#x val=%#x st=%#x cst=%#x irq=%#x\n",
                      kOwnedTcs, address, value,
                      rsc.va[(tcsBase + layout.status) / 4],
                      rsc.va[cmdStatusOff / 4],
                      rsc.va[(0xd00u + layout.irq_status) / 4]);
                return false;
            }
            const unsigned m = qcom_rpmh_finish(&layout, kOwnedTcs, writes, 16);
            for (unsigned i = 0; i < m; ++i) {
                rsc.va[(0xd00u + writes[i].offset) / 4] = writes[i].value;
                barrier();
            }
            return true;
        };

        static const struct {
            const char *name;
            uint32_t mv;
        } rails[] = {
            {"ldoi1",  880},   // pm_v8_l1: eUSB2 PHY vdd
            {"ldoi3",  1200},  // pm_v8_l3: eUSB2 PHY vdda12 + QMP core
            {"ldob15", 1800},  // pm_humu_l15: PM8550B repeater vdd18
            {"ldob5",  3104},  // pm_humu_l5: PM8550B repeater vdd3
            {"ldog3",  912},   // pm_v6g_l3: QMP USB3 PHY vdd
        };
        for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]) && ok; ++i) {
            QcomRpmhResource res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, rails[i].name, &res)) {
                IOLog("HOUJI USB: cmd-db missing rail '%s'\n", rails[i].name);
                ok = false;
                break;
            }
            ok = send(res.address + 8u, 7u) &&
                 send(res.address, rails[i].mv) &&
                 send(res.address + 4u, 1u);
            if (ok) native_usb_stats[9] = native_usb_stats[9] | (1u << i);
        }

        QcomRpmhResource res = {};
        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "xo.lvl", &res)) {
            ok = send(res.address, 3u);
        } else if (ok) {
            IOLog("HOUJI USB: cmd-db missing 'xo.lvl'\n");
            ok = false;
        }

        // SN2 carries qnm_aggre1_noc: 2500 MB/s peak bandwidth vote.
        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "SN2", &res)) {
            uint32_t vote = 0x400u;
            if (res.level_count >= 3 && (res.levels[0] | (static_cast<uint32_t>(res.levels[1]) << 16)) && res.levels[2]) {
                const uint64_t unit = res.levels[0] | (static_cast<uint32_t>(res.levels[1]) << 16);
                const uint64_t x = (((2500000ULL * res.levels[2] + 15ULL) / 16ULL) * 1000ULL + unit - 1ULL) / unit;
                vote = x < 1 ? 1u : (x > 0x3fff ? 0x3fffu : static_cast<uint32_t>(x));
            }
            ok = send(res.address, (1u << 30) | (1u << 29) | (vote << 14) | vote);
            if (ok) native_usb_stats[9] = native_usb_stats[9] | 0x80000000u;
        } else if (ok) {
            IOLog("HOUJI USB: cmd-db missing 'SN2'\n");
            ok = false;
        }
        IOLog("HOUJI USB: powerRails ok=%d drvId=%#x mask=%#x\n", ok ? 1 : 0, drvId, native_usb_stats[9]);
    }
    if (dbw.map) dbw.map->release();
    if (rsc.map) rsc.map->release();
    IOFreeData(db, kCmdDbSize);
    return ok;
}

bool gdsc(uint32_t offset, unsigned statIndex) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 1u, 1u << 11)) return false;   // SW_COLLAPSE=0, RETAIN_FF_ENABLE=1
    const bool ok = waitBits(reg, 0x80000000u, 0x80000000u, 100);
    native_usb_stats[statIndex] = *reg;
    return ok;
}

bool branch(uint32_t offset) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 0u, 1u)) return false;
    return waitBits(reg, 0x80000000u, 0u, 100);
}

bool rcg(uint32_t cmd, uint32_t cfg) {
    volatile uint32_t *c = gGcc.va + cmd / 4;
    if ((c[1] & 0x71fu) == cfg) return true;
    c[1] = (c[1] & ~0x71fu) | cfg;
    barrier();
    c[0] = c[0] | 1u;
    barrier();
    return waitBits(c, 1u, 0u, 10);
}

bool clocksAndResets() {
    // gcc-sm8650.c: USB30_PRIM_BCR 0x39000, QUSB2PHY_PRIM_BCR 0x12000.
    volatile uint32_t *core = gGcc.va + 0x39000 / 4;
    volatile uint32_t *phy  = gGcc.va + 0x12000 / 4;
    *core = *core | 1u; barrier(); IODelay(20);
    *core = *core & ~1u; barrier();
    // Master 200 MHz from GPLL0 (source 1, half-div 5), mock UTMI 19.2 MHz from XO.
    if (!rcg(0x3902c, (1u << 8) | 5u) || !rcg(0x39044, 0u)) return false;
    if (!branch(0x39088) || !branch(0x39018) || !branch(0x3908c) || !branch(0x39024) || !branch(0x39028)) return false;
    // SM8650 TCSR_USB2_CLKREF_EN (+0x118) and TCSR_USB3_CLKREF_EN (+0x108).
    gTcsrMap.va[0x118 / 4] = gTcsrMap.va[0x118 / 4] | 1u;
    gTcsrMap.va[0x108 / 4] = gTcsrMap.va[0x108 / 4] | 1u;
    barrier();
    *phy = *phy | 1u; barrier(); IODelay(150);
    *phy = *phy & ~1u; barrier();
    return true;
}

// SPMI arbiter v7 (spmi@c400000, EE 0) for PM8550B eUSB2 repeater (SID 7, periph 0xfd).
struct Spmi {
    volatile uint32_t *core, *cnfg, *obs, *chn;
    int apid;
};

inline uint32_t spmiCmd(uint8_t op, uint8_t addr) {
    return (static_cast<uint32_t>(op) << 27) | (static_cast<uint32_t>(addr) << 4);
}

bool spmiWait(volatile uint32_t *ch) {
    for (unsigned i = 0; i < 100; ++i) {
        const uint32_t status = ch[2];
        if (status) return status == 1u;
        IODelay(10);
    }
    return false;
}

bool spmiRead(const Spmi &s, uint8_t addr, uint8_t *out) {
    volatile uint32_t *ch = s.obs + (0x20u * static_cast<uint32_t>(s.apid)) / 4;
    ch[0] = spmiCmd(1, addr);
    if (!spmiWait(ch)) return false;
    *out = static_cast<uint8_t>(ch[6]);
    return true;
}

bool spmiWrite(const Spmi &s, uint8_t addr, uint8_t value) {
    volatile uint32_t *ch = s.chn + (0x1000u * static_cast<uint32_t>(s.apid)) / 4;
    ch[4] = value;
    barrier();
    ch[0] = spmiCmd(0, addr);
    return spmiWait(ch);
}

bool repeater(bool init, bool host) {
    Region core = {}, cnfg = {}, obs = {}, chn = {};
    if (!mapRegion(core, 0x0c400000ULL, 0x3000) || !mapRegion(cnfg, 0x0c42d000ULL, 0x2000)) {
        if (core.map) core.map->release();
        if (cnfg.map) cnfg.map->release();
        return false;
    }
    Spmi s = {core.va, cnfg.va, nullptr, nullptr, -1};
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t map = core.va[(0x2000u + 4u * i) / 4];
        if (((map >> 8) & 0xfffu) != 0x7fdu) continue;   // SID 7, peripheral 0xfd
        const int owner = static_cast<int>(cnfg.va[i] & 7u);
        if (s.apid < 0 || owner == 0) s.apid = static_cast<int>(i);
    }
    bool ok = s.apid >= 0 &&
              mapRegion(obs, 0x0c440000ULL, 0x20ULL * static_cast<uint32_t>(s.apid + 1)) &&
              mapRegion(chn, 0x0c500000ULL, 0x1000ULL * static_cast<uint32_t>(s.apid + 1));
    if (ok) {
        s.obs = obs.va;
        s.chn = chn.va;
        if (init) {
            ok = spmiWrite(s, kQcomRepeaterEnable, kQcomRepeaterEnableBit);
            for (const auto &t : kQcomRepeaterTune) {
                ok = ok && spmiWrite(s, t.offset, t.value);
            }
        }
        const uint8_t force = host ? static_cast<uint8_t>(1u << 6) : 0u;
        ok = ok && spmiWrite(s, kQcomRepeaterForceEn5, force) &&
                   spmiWrite(s, kQcomRepeaterForceVal5, force);
        if (init) {
            IODelay(50);
            uint8_t status = 0;
            ok = ok && spmiRead(s, kQcomRepeaterStatus, &status);
            native_usb_stats[8] = status | (static_cast<uint32_t>(s.apid) << 16);
            IOLog("HOUJI USB: repeater apid=%d status=%#x ok=%d\n", s.apid, status, (ok && (status & kQcomRepeaterOk)) ? 1 : 0);
            ok = ok && ((status & kQcomRepeaterOk) != 0);
        }
    } else {
        IOLog("HOUJI USB: repeater apid=%d count=%u not found/mapped\n", s.apid, count);
    }
    Region *regions[] = {&core, &cnfg, &obs, &chn};
    for (Region *r : regions) {
        if (r->map) r->map->release();
    }
    return ok;
}

void phyInit() {
    for (const auto &w : kQcomEusb2Init) {
        volatile uint32_t *reg = gPhy.va + w.offset / 4;
        *reg = (*reg & ~static_cast<uint32_t>(w.mask)) | w.value;
        barrier();
    }
}

// dwc3_qcom_select_utmi_clk: fallback when QMP PIPE clock is not running (USB 2.0 HS only).
void selectUtmiClock() {
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg | 1u | (1u << 3); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
}

void vbusOverride(bool on) {
    volatile uint32_t *ss = gScratch.va + 0x30 / 4;
    volatile uint32_t *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = 1u << 24;
    const uint32_t hsBits = (1u << 20) | (1u << 28);
    if (on) {
        *ss = *ss | ssBits;
        *hs = *hs | hsBits;
    } else {
        *ss = *ss & ~ssBits;
        *hs = *hs & ~hsBits;
    }
    barrier();
    native_usb_stats[10] = *hs;
}

// QMP USB3/DP combo PHY at 0x088e8000 in USB3-only mode (identical sm8550_usb3_*_tbl on SM8650).
bool qmpInit(bool reverse) {
    Region phy = {};
    if (!mapRegion(phy, kQmp, 0x3000)) return false;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(phy.va);
    auto rd = [&](uint32_t o) { return *reinterpret_cast<volatile uint32_t *>(base + o); };
    auto wr = [&](uint32_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier(); };

    volatile uint32_t *reset  = gGcc.va + 0x50000 / 4;
    volatile uint32_t *common = gGcc.va + 0x50008 / 4;
    *reset = *reset | 1u; *common = *common | 1u; barrier(); IODelay(20);
    *reset = *reset & ~1u; *common = *common & ~1u; barrier();

    bool ok = rcg(0x39070, 0u) && branch(0x39060) && branch(0x39064);
    if (ok) {
        gccUpdate32(gGcc.va + 0x3906c / 4, 3u, 0u);  // PIPE clock from PHY
        gccUpdate32(gGcc.va + 0x39068 / 4, 0u, 1u);  // USB30_PRIM_PIPE_CLK enable
        wr(kQmpComPower, rd(kQmpComPower) | 1u);
        wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) | 0xfu);
        wr(kQmpComTypec, (1u << 1) | (reverse ? 1u : 0u));
        wr(kQmpComMode, 1u);                         // USB3_MODE
        wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) & ~0xcu);
        wr(kQmpComSwi, rd(kQmpComSwi) & ~3u);
        wr(kQmpComReset, rd(kQmpComReset) & ~1u);
        wr(kQmpPowerDown, rd(kQmpPowerDown) | 1u);
        for (const auto &w : kQmpUsb3Init) {
            wr(w.offset, w.value);
        }
        wr(kQmpReset, rd(kQmpReset) & ~1u);
        wr(kQmpStart, rd(kQmpStart) | 3u);
        ok = false;
        for (unsigned i = 0; i < 1000 && !ok; ++i) {
            ok = !(rd(kQmpStatus) & (1u << 6));
            if (!ok) IODelay(200);
        }
        native_usb_stats[33] = rd(kQmpStatus);
    }
    phy.map->release();
    return ok;
}

bool readOrientation() {
    if (gFlipOverride >= 0) return gFlipOverride != 0;
    Region tlmm = {};
    // GPIO 29 is at offset 0x1d000 + 4 -> map 0x20000 bytes!
    if (!mapRegion(tlmm, kTlmm, 0x20000)) return false;
    const bool reverse = (tlmm.va[(kOrientGpio * 0x1000u + 4u) / 4] & 1u) != 0;
    tlmm.map->release();
    return reverse;
}

bool superSpeedInit() {
    if (!gAllowSuperSpeed) {
        IOLog("HOUJI USB: SuperSpeed disabled by usb-ss=0 (using UTMI HS)\n");
        return false;
    }
    const bool reverse = readOrientation();
    native_usb_stats[34] = reverse ? 1u : 0u;
    const bool ok = qmpInit(reverse);
    IOLog("HOUJI USB: QMP init ok=%d reverse=%d pcs_status=%#x\n",
          ok ? 1 : 0, reverse ? 1 : 0, native_usb_stats[33]);
    return ok;
}

// Coherent Stage-1 identity map (2..64 GiB, Normal WB Inner Shareable) for DWC3 SID 0x40.
// Disjoint from UFS (bank 0, slot 0), DPU (bank 3, slot 3), Wi-Fi PCIe (bank 69, slot 1), and shared bypass (bank 70).
IOBufferMemoryDescriptor *gSmmuTable;
unsigned gSmmuBank, gSmmuPages;
constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28, kCbTcr = 0x30,
                   kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58, kCbTlbiAsid = 0x610,
                   kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;

bool smmuIdentity() {
    if (!mapRegion(gSmmu, kSmmu, 0xd0000)) return false;
    const uint32_t idr0 = gSmmu.va[0x20 / 4];
    const uint32_t idr1 = gSmmu.va[0x24 / 4];
    const uint32_t idr2 = gSmmu.va[0x28 / 4];
    unsigned groups = idr0 & 255u;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t oas = (idr2 >> 4) & 7u;
    if ((idr1 >> 31) || !groups || banks < 4u || banks > 128u || pages > 128u || (pages + banks) * 4096u > 0xd0000u) {
        IOLog("HOUJI USB: unsupported SMMU geometry idr0=%#x idr1=%#x idr2=%#x\n", idr0, idr1, idr2);
        return false;
    }

    uint64_t used[2] = {};
    unsigned slotHigh = 0xffffffffu;
    unsigned slotLow  = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800u + 4u * i) / 4];
        if (!(smr & 0x80000000u)) {
            if (i >= 16u && slotHigh == 0xffffffffu) slotHigh = i;
            if (slotLow == 0xffffffffu) slotLow = i;
            continue;
        }
        const uint32_t s2cr = gSmmu.va[(0xc00u + 4u * i) / 4];
        if (((smr ^ kSid) & 0xffffu & ~((smr >> 16) & 0x7fffu)) == 0) {
            IOLog("HOUJI USB: SID 0x%x already mapped at slot %u smr=%#x s2cr=%#x\n", kSid, i, smr, s2cr);
            return false;
        }
        if (((s2cr >> 16) & 3u) == 0) {
            used[(s2cr & 127u) / 64u] |= 1ULL << ((s2cr & 127u) % 64u);
        }
    }
    const unsigned slot = (slotHigh != 0xffffffffu) ? slotHigh : slotLow;
    if (slot == 0xffffffffu) return false;

    // Reserve top two banks: banks-1 (70, shared bypass) and banks-2 (69, WCN7850 Wi-Fi PCIe).
    unsigned bank = 0xffffffffu;
    for (unsigned b = banks - 2u; b-- > 8u;) {
        if ((used[b / 64u] >> (b % 64u)) & 1ULL) continue;
        if (gSmmu.va[(pages + b) * 1024u] & 1u) continue;
        bank = b;
        break;
    }
    if (bank == 0xffffffffu) {
        IOLog("HOUJI USB: no free SMMU context bank (banks=%u)\n", banks);
        return false;
    }

    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) return false;
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ=28 -> 64 GiB VA, L1 1 GiB blocks for 2..64 GiB: AF(10), ISH(9:8=3), AP=RW(6=1), Block(0=1), AttrIdx=0.
    for (uint64_t i = 2; i < 64; ++i) {
        table[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
    }
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table); at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    barrier();

    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024u;
    gSmmu.va[(0x1800u + 4u * bank) / 4] = 1u;                                       // CBA2R: VA64
    gSmmu.va[(0x1000u + 4u * bank) / 4] = (1u << 16) | (0xfu << 12) | (3u << 8);    // CBAR: S1 + S2 bypass
    cb[kCbTcr2 / 4]  = oas | (7u << 15);                                            // PAsize=IDR2.OAS (36b on SM8650), SEP=7
    cb[kCbTcr / 4]   = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);      // T0SZ=28, WB ISH walks, 4K, EPD1
    cb[kCbTtbr0 / 4] = static_cast<uint32_t>(tablePa);
    cb[kCbTtbr0 / 4 + 1] = static_cast<uint32_t>(tablePa >> 32);
    cb[kCbTtbr1 / 4] = 0u;
    cb[kCbTtbr1 / 4 + 1] = 0u;
    cb[kCbMair0 / 4] = 0xffu;                                                       // Attr 0: Normal WB RWA
    cb[kCbMair1 / 4] = 0u;
    barrier();
    cb[kCbTlbiAsid / 4] = 0u;
    cb[kCbTlbSync / 4]  = 0u;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);         // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00u + 4u * slot) / 4] = bank;
    barrier();
    gSmmu.va[(0x800u + 4u * slot) / 4] = 0x80000000u | kSid;
    barrier();

    native_usb_stats[7] = slot | (bank << 16);
    gSmmuBank = bank;
    gSmmuPages = pages;
    const bool ok = (cb[kCbSctlr / 4] & 1u) &&
                    ((gSmmu.va[(0xc00u + 4u * slot) / 4] & 255u) == bank) &&
                    (gSmmu.va[(0x800u + 4u * slot) / 4] == (0x80000000u | kSid));
    IOLog("HOUJI USB: smmu ok=%d slot=%u bank=%u oas=%u ttbr0=%#llx sctlr=%#x\n",
          ok ? 1 : 0, slot, bank, oas, static_cast<unsigned long long>(tablePa), cb[kCbSctlr / 4]);
    return ok;
}

}  // namespace

// Device-controller provider nub supplying the 0x0a60c000 MMIO window and GIC SPI 133 (INTID 165).
class QcomDwc3Nub;
static QcomDwc3Nub *volatile gActiveNub;
static bool gLineAttached;

class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;

    static void primary(void *) {
        QcomDwc3Nub *self = gActiveNub;
        native_usb_stats[11] = native_usb_stats[11] + 1u;
        if (self && self->action) {
            self->action(self->target, self->refcon, self, 0);
        }
    }

    void unmask() {
        if (gActiveNub == this) {
            armcpu_spi_mask(kIrq, !enabled);
        }
    }

public:
    static void route(QcomDwc3Nub *nub) {
        armcpu_spi_mask(kIrq, true);
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        if (nub) nub->unmask();
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (action) return kIOReturnNoResources;
        target = owner;
        refcon = context;
        action = handler;
        enabled = false;
        __asm__ volatile("dmb ish" ::: "memory");
        if (!gLineAttached) {
            uint32_t rb = 0;
            uint64_t rt = 0;
            const int rc = armcpu_spi_attach(kIrq, false, primary, nullptr, &rb, &rt);
            IOLog("HOUJI USB: armcpu_spi_attach(%u) rc=%#x rb=%#x rt=%#llx\n",
                  kIrq, static_cast<unsigned>(rc), rb, static_cast<unsigned long long>(rt));
            if (rc != kIOReturnSuccess) {
                action = nullptr;
                return kIOReturnNoResources;
            }
            gLineAttached = true;
        }
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        action = nullptr;
        target = nullptr;
        refcon = nullptr;
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = true;
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

// AppleUSBXDCI subclass targeting 22G100 (iOS 18.6.2) exact ivar offsets and vtable slots.
class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)

    uint32_t read(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + kXdciVaOffset))[offset / 4];
    }

    void write(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + kXdciVaOffset))[offset / 4] = value;
        barrier();
    }

public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + kXdciMapOffset) = map;
        *reinterpret_cast<uint64_t *>(self + kXdciVaOffset) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }

    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }

    IOReturn XDCI_POWER_ON() override {
        native_usb_stats[12] = native_usb_stats[12] + 1u;
        vbusOverride(true);
        native_usb_stats[15] = read(0x70c);
        IOLog("HOUJI USB: XDCI_POWER_ON #%u dsts=%#x dcfg=%#x\n",
              native_usb_stats[12], native_usb_stats[15], read(0x700));
        return kIOReturnSuccess;
    }

    IOReturn XDCI_POWER_OFF() override {
        native_usb_stats[13] = native_usb_stats[13] + 1u;
        vbusOverride(false);
        IOLog("HOUJI USB: XDCI_POWER_OFF #%u\n", native_usb_stats[13]);
        return kIOReturnSuccess;
    }

    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + kXdciParametersOffset);
        fields[0] = 1u;
        fields[1] = 0u;
        fields[2] = 4u;
        fields[3] = 4u;
    }

    IOReturn XDCI_CONTROLLER_RESET() override {
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = static_cast<uint32_t>(result);
        if (result != kIOReturnSuccess) {
            IOLog("HOUJI USB: XDCI_CONTROLLER_RESET failed rc=%#x\n", static_cast<unsigned>(result));
            return result;
        }
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + kXdciParametersOffset);
        const uint32_t gctl = read(0x110);
        fields[1] = gctl >> 19;
        write(0x110, (gctl & ~(3u << 12)) | (2u << 12));   // PRTCAPDIR = Device (2)

        const uint32_t hw0 = read(0x140);
        const uint32_t hw6 = read(0x158);
        const uint32_t hw7 = read(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = (ram2 * mdwidth / 8u > 40u) ? ((ram2 * mdwidth / 8u - 40u) / 1024u) : 1u;
        fields[2] = (nump > 16u) ? 16u : (nump ? nump : 1u);
        native_usb_stats[2] = hw0;
        native_usb_stats[3] = read(0x14c);
        native_usb_stats[4] = hw7;

        // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk: eUSB2 PHY clock stays enabled.
        write(0x200, read(0x200) & ~((1u << 6) | (1u << 8)));
        write(0x2c0, read(0x2c0) & ~(1u << 17));
        if (!gSuperSpeed) {
            write(0x700, read(0x700) & ~7u);  // Force High-Speed in DCFG.DEVSPD
        }
        native_usb_stats[16] = read(0x700);
        native_usb_stats[17] = read(0x110);
        native_usb_stats[18] = read(0x200);
        IOLog("HOUJI USB: XDCI_CONTROLLER_RESET ok dcfg=%#x gctl=%#x phy2=%#x nump=%u ss=%d\n",
              native_usb_stats[16], native_usb_stats[17], native_usb_stats[18],
              fields[2], gSuperSpeed ? 1 : 0);
        return result;
    }

    IOReturn cable(bool connected) {
        return changePowerStateTo(connected ? 4u : 0u);
    }

    uint32_t XDCI_PERIODIC_USAGE() override {
        return (*reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + kXdciPeriodicUsageOffset) != 0) ? 1u : 0u;
    }

    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

namespace {

bool bringUp() {
    uint32_t ssArg = 1u;
    if (PE_parse_boot_argn("usb-ss", &ssArg, sizeof(ssArg))) {
        gAllowSuperSpeed = (ssArg != 0);
    }
    int flipArg = -1;
    if (PE_parse_boot_argn("usb-flip", &flipArg, sizeof(flipArg))) {
        gFlipOverride = (flipArg != 0) ? 1 : 0;
    }
    uint32_t alwaysOn = 0u;
    if (PE_parse_boot_argn("usb-always-on", &alwaysOn, sizeof(alwaysOn))) {
        gAlwaysOn = (alwaysOn != 0);
    }

    if (!gHwLock) gHwLock = IOLockAlloc();
    stage(1);
    if (!mapRegion(gGcc, kGcc, 0x1f0000) ||
        !mapRegion(gTcsrMap, kTcsr, 0x1000) ||
        !mapRegion(gPhy, kPhy, 0x1000) ||
        !mapRegion(gScratch, kQscratch & ~0xfffULL, 0x1000)) {
        stage(-1);
        return false;
    }
    gScratch.va += (kQscratch & 0xfffu) / 4;

    stage(2);
    if (!powerRails()) { stage(-2); return false; }

    stage(3);
    if (!gdsc(0x50018, 6) || !gdsc(0x39004, 5)) { stage(-3); return false; }

    stage(4);
    if (!clocksAndResets()) { stage(-4); return false; }

    stage(5);
    if (!smmuIdentity()) { stage(-5); return false; }

    stage(6);
    if (!repeater(true, false)) { stage(-6); return false; }

    stage(7);
    phyInit();
    IOSleep(2);
    gSuperSpeed = superSpeedInit();
    if (!gSuperSpeed) selectUtmiClock();

    stage(8);
    Region window = {};
    if (!mapRegion(window, kAppleWindow, 0x1000)) { stage(-8); return false; }
    const uint32_t id = window.va[0x120 / 4];
    native_usb_stats[1] = id;
    window.map->release();
    const uint32_t idHi = id & 0xffff0000u;
    if (idHi != 0x55330000u && idHi != 0x33310000u && idHi != 0x33320000u) {
        IOLog("HOUJI USB: unexpected GSNPSID=%#x\n", id);
        stage(-9);
        return false;
    }
    IOLog("HOUJI USB: bringUp OK GSNPSID=%#x ss=%d gdsc=%#x/%#x\n",
          id, gSuperSpeed ? 1 : 0, native_usb_stats[5], native_usb_stats[6]);
    stage(9);
    return true;
}

enum Role { kRoleNone = 0, kRoleDevice = 1 };

QcomDwc3Xdci *gController;
QcomDwc3Nub *gDeviceNub;
IOLock *gRoleLock;
int gVbusOn = -1;
int gRoleWanted = kRoleNone;
int gRoleApplied = kRoleNone;

void wantRole(int role) {
    if (!gRoleLock) return;
    IOLockLock(gRoleLock);
    gRoleWanted = role;
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
    IOLockUnlock(gRoleLock);
}

void cableChanged() {
    const int role = (gAlwaysOn || gVbusOn > 0) ? kRoleDevice : kRoleNone;
    wantRole(role);
}

void followOrientation() {
    if (!gSuperSpeed) return;
    const uint32_t reverse = readOrientation() ? 1u : 0u;
    if (reverse != native_usb_stats[34]) {
        gSuperSpeed = superSpeedInit();
        if (!gSuperSpeed) selectUtmiClock();
    }
}

void leaveDevice() {
    IOService::getResourceService()->removeProperty("AppleUSBCableType");
    const uint32_t before = native_usb_stats[13];
    native_usb_stats[20] = static_cast<uint32_t>(gController->cable(false));
    for (unsigned i = 0; i < 200 && native_usb_stats[13] == before; ++i) IOSleep(10);
}

void enterDevice() {
    followOrientation();
    QcomDwc3Nub::route(gDeviceNub);
    IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
    native_usb_stats[20] = static_cast<uint32_t>(gController->cable(true));
    IOLog("HOUJI USB: enterDevice pm_rc=%#x\n", native_usb_stats[20]);
}

void roleThread(void *, wait_result_t) {
    for (;;) {
        IOLockLock(gRoleLock);
        while (gRoleWanted == gRoleApplied) {
            IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
        }
        const int role = gRoleWanted;
        IOLockUnlock(gRoleLock);

        if (gRoleApplied == kRoleDevice) {
            leaveDevice();
            gRoleApplied = kRoleNone;
        }
        if (role == kRoleDevice) {
            enterDevice();
            gRoleApplied = kRoleDevice;
        }
        native_usb_stats[35] = ((native_usb_stats[35] & 0xffffu) + 1u) | (static_cast<uint32_t>(gRoleApplied == kRoleDevice) << 16);
    }
}

}  // namespace

extern "C" void houji_dwc3_vbus(int online) {
    const int next = online ? 1 : 0;
    if (gVbusOn != next) {
        IOLog("HOUJI USB: vbus transition %d -> %d\n", gVbusOn, next);
        gVbusOn = next;
        cableChanged();
    }
}

extern "C" bool houji_dwc3_bring_up(void) {
    return bringUp();
}

extern "C" void houji_dwc3_publish(void) {
    do {
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000);
        const OSObject *rangeObj = range;
        OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero || !platform) {
            OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero); OSSafeReleaseNULL(nub);
            stage(-12);
            break;
        }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", const_cast<char *>("standardMuxOnly"), 16);
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) {
            OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero); OSSafeReleaseNULL(nub);
            stage(-13);
            break;
        }
        nub->registerService();
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(zero);

        stage(10);
        QcomDwc3Xdci *controller = OSTypeAlloc(QcomDwc3Xdci);
        if (!controller || !controller->init()) {
            OSSafeReleaseNULL(controller);
            stage(-14);
            break;
        }
        if (!controller->attach(nub)) {
            OSSafeReleaseNULL(controller);
            stage(-15);
            break;
        }
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        if (!started) {
            controller->detach(nub);
            OSSafeReleaseNULL(controller);
            stage(-16);
            break;
        }

        stage(11);
        gController = controller;
        gDeviceNub = nub;
        gActiveNub = nub;

        gRoleLock = IOLockAlloc();
        thread_t thread = nullptr;
        if (!gRoleLock || kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {
            stage(-17);
            break;
        }
        thread_deallocate(thread);
        __atomic_thread_fence(__ATOMIC_RELEASE);

        // If battery ADSP hasn't reported VBUS yet, assume USB host attached on boot.
        if (gVbusOn < 0) gVbusOn = 1;
        cableChanged();
        stage(12);
        IOLog("HOUJI USB: published usb-drd0 + QcomDwc3Xdci (stage=12)\n");
    } while (false);
}

extern "C" void houji_dwc3_diag(bool cycle) {
    Region window = {};
    if (!mapRegion(window, kAppleWindow, 0x1000) || !gSmmu.va) return;
    const uint32_t pages = gSmmuPages;
    const uint32_t bank  = gSmmuBank;
    uint32_t prints = 0;
    for (uint32_t tick = 0;; ++tick) {
        const uint32_t ltssm = window.va[0x164 / 4];
        native_usb_stats[36] = native_usb_stats[36] | (1u << ((ltssm >> 22) & 15u));
        native_usb_stats[37] = ltssm;
        // Sample every 2 s (400 ticks * 5 ms); log every 2 s for first 20 prints, then every 10 s.
        if ((tick % 400u) == 0u) {
            native_usb_stats[22] = window.va[0x100 / 4];
            native_usb_stats[23] = window.va[0x104 / 4];
            native_usb_stats[24] = window.va[0x11c / 4];
            native_usb_stats[25] = gSmmu.va[0x48 / 4];
            native_usb_stats[26] = window.va[0x70c / 4];
            native_usb_stats[27] = window.va[0x720 / 4];
            native_usb_stats[28] = window.va[0x40c / 4];
            native_usb_stats[29] = window.va[0x80c / 4];
            native_usb_stats[30] = gSmmu.va[(pages + bank) * 1024u + 0x58 / 4];
            native_usb_stats[31] = window.va[0x408 / 4];
            native_usb_stats[38] = window.va[0x2c0 / 4];
            if (prints < 20u || (prints % 5u) == 0u) {
                IOLog("HOUJI USB DIAG: st=%d irq=%u on/off=%u/%u dsts=%#x dalep=%#x evcnt=%#x evsiz=%#x ep0=%#x ltssm=%#x(m=%#x) pipe=%#x gfsr=%#x cbfsr=%#x\n",
                      static_cast<int>(native_usb_stats[0]),
                      native_usb_stats[11], native_usb_stats[12], native_usb_stats[13],
                      native_usb_stats[26], native_usb_stats[27], native_usb_stats[28], native_usb_stats[31],
                      native_usb_stats[29], native_usb_stats[37], native_usb_stats[36], native_usb_stats[38],
                      native_usb_stats[25], native_usb_stats[30]);
            }
            ++prints;
        }
        if (cycle && tick == 16000u) { wantRole(kRoleNone); native_usb_stats[39] = 1u; }
        if (cycle && tick == 18000u) { wantRole(kRoleDevice); native_usb_stats[39] = 2u; }
        IOSleep(5);
    }
}
