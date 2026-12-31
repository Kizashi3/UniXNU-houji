/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room SM8650 (Xiaomi 14 houji) camera power, RPMh VRM, TLMM, GCC & CAMCC manager. */
#include "HoujiCameraPower.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>

extern "C" {
#include "QcomRpmh.h"
IOLock *houji_rpmh_tcs2_lock(void);
void houji_hw_lock(void);
void houji_hw_unlock(void);
}

namespace HoujiCam {

namespace {
constexpr uint32_t kRscTcsOffset = 0xd00u;
constexpr unsigned kOwnedTcs     = 2u;
constexpr uint32_t kArcNominal   = 256u;

struct RcgSpec { uint32_t off; uint8_t src; uint8_t hid; };
struct PhyClkSpec { uint8_t idx; uint32_t rcg, timerCbcr, phyCbcr; };

static const PhyClkSpec *findPhyClk(unsigned phyIdx)
{
    static const PhyClkSpec kSpecs[] = {
        { 1u, kCamCcCsi1PhyTimerRcg, kCamCcCsi1PhyTimerCbcr, kCamCcCsiphy1Cbcr },
        { 2u, kCamCcCsi2PhyTimerRcg, kCamCcCsi2PhyTimerCbcr, kCamCcCsiphy2Cbcr },
        { 4u, kCamCcCsi4PhyTimerRcg, kCamCcCsi4PhyTimerCbcr, kCamCcCsiphy4Cbcr },
        { 5u, kCamCcCsi5PhyTimerRcg, kCamCcCsi5PhyTimerCbcr, kCamCcCsiphy5Cbcr },
    };
    for (const auto &s : kSpecs) {
        if (s.idx == phyIdx) return &s;
    }
    return nullptr;
}
} // namespace

bool mapMmio(uint64_t phys, uint64_t size, MmioRegion &out)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    out.map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    mem->release();
    out.va = out.map ? static_cast<uintptr_t>(out.map->getVirtualAddress()) : 0;
    out.size = out.va ? size : 0;
    return out.va != 0;
}

void unmapMmio(MmioRegion &r) { r.map.reset(); r.va = 0; r.size = 0; }

uint32_t rd32(uintptr_t base, uint32_t off)
{
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

void wr32(uintptr_t base, uint32_t off, uint32_t val)
{
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void upd32(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val)
{
    wr32(base, off, (rd32(base, off) & ~mask) | (val & mask));
}

bool CameraPower::initRpmh()
{
    if (!rsc_.va && !mapMmio(kRscDrvBase, kRscDrvSize, rsc_)) return false;
    rscDrvId_ = rd32(rsc_.va, 0u);
    if (rscDrvId_ == 0xffffffffu || (rscDrvId_ & 0xff0000u) != 0x30000u) return false;

    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    MmioRegion dbw;
    bool ok = db && mapMmio(kCmdDbBase, kCmdDbSize, dbw);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
            const uint32_t w = rd32(dbw.va, i);
            memcpy(db + i, &w, 4u);
        }
        QcomRpmhResource res = {};
        if (qcom_cmd_db_find(db, kCmdDbSize, "mxc.lvl", &res) ||
            qcom_rpmh_level_index(&res, kArcNominal, &mxcIdx_)) ok = false;
        else mxcAddr_ = res.address;

        if (ok && (qcom_cmd_db_find(db, kCmdDbSize, "mmcx.lvl", &res) ||
                   qcom_rpmh_level_index(&res, kArcNominal, &mmcxIdx_))) ok = false;
        else if (ok) mmcxAddr_ = res.address;

        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "MM0", &res)) mm0Addr_ = res.address;
        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "MM1", &res)) mm1Addr_ = res.address;
        for (unsigned i = 0; ok && i < kVrmCount; ++i) {
            res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, rails_[i].name, &res)) {
                IOLog("HOUJI-CAM: cmd-db missing %s\n", rails_[i].name);
                ok = false;
            } else {
                rails_[i].addr = res.address;
            }
        }
    }
    unmapMmio(dbw);
    if (db) IOFreeData(db, kCmdDbSize);
    if (ok) {
        IOLog("HOUJI-CAM: cmd-db ok mxc=0x%x(%u) mmcx=0x%x(%u) MM0=0x%x MM1=0x%x\n",
              mxcAddr_, mxcIdx_, mmcxAddr_, mmcxIdx_, mm0Addr_, mm1Addr_);
    }
    return ok;
}

bool CameraPower::sendRpmhBatch(const uint32_t *addrs, const uint32_t *vals, unsigned count)
{
    if (!rsc_.va || !count || count > 4u) return false;
    const QcomRscLayout layout = qcom_rsc_layout(rscDrvId_);
    const uint32_t bit = 1u << kOwnedTcs;
    const uint32_t own = kRscTcsOffset + kOwnedTcs * layout.tcs_stride;

    IOLock *tcsLock = houji_rpmh_tcs2_lock();
    if (!tcsLock) return false;
    IOLockLock(tcsLock);

    bool complete = false;
    do {
        for (unsigned w = 0; w < 200u && rd32(rsc_.va, own + layout.status) != 1u; ++w) IODelay(50);
        if (rd32(rsc_.va, own + layout.status) != 1u) break;

        QcomRpmhWrite ops[24];
        unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, addrs, vals, count, ops, 24);
        if (!n) break;

        wr32(rsc_.va, kRscTcsOffset + layout.irq_clear, bit);
        for (unsigned i = 0; i < n; ++i) wr32(rsc_.va, kRscTcsOffset + ops[i].offset, ops[i].value);

        constexpr uint32_t kDoneMask = (1u << 16) | (1u << 8);
        for (unsigned w = 0; w < 2000u; ++w) {
            if (rd32(rsc_.va, own + layout.status) == 1u) {
                bool allOk = true;
                for (unsigned j = 0; j < count; ++j) {
                    const uint32_t cst = rd32(rsc_.va, own + j * layout.cmd_stride + layout.cmd_data + 4u);
                    if (cst == 0xffffffffu || (cst & kDoneMask) != kDoneMask) { allOk = false; break; }
                }
                if (allOk) { complete = true; break; }
            }
            IODelay(15);
        }

        wr32(rsc_.va, own + layout.control, 1u << 16);
        n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 24);
        for (unsigned i = 0; i < n; ++i) wr32(rsc_.va, kRscTcsOffset + ops[i].offset, ops[i].value);
        wr32(rsc_.va, own + layout.wait_for_cmpl, 0u);
        wr32(rsc_.va, kRscTcsOffset + layout.irq_clear, bit);
    } while (false);

    IOLockUnlock(tcsLock);
    return complete;
}

bool CameraPower::voteArcCore()
{
    uint32_t addrs[4], vals[4];
    unsigned cnt = 0;
    addrs[cnt] = mxcAddr_;  vals[cnt++] = mxcIdx_;
    addrs[cnt] = mmcxAddr_; vals[cnt++] = mmcxIdx_;
    if (mm1Addr_) { addrs[cnt] = mm1Addr_; vals[cnt++] = (1u << 30) | (1u << 29) | (1u << 14) | 1u; }
    if (mm0Addr_) { addrs[cnt] = mm0Addr_; vals[cnt++] = (1u << 30) | (1u << 29) | (0x2000u << 14) | 0x2000u; }
    const bool ok = sendRpmhBatch(addrs, vals, cnt);
    IOLog("HOUJI-CAM: RPMh ARC+BCM(%u) ok=%d\n", cnt, ok ? 1 : 0);
    return ok;
}

bool CameraPower::setVrmRail(VrmId id, bool on)
{
    if (id >= kVrmCount) return false;
    VrmRail &r = rails_[id];
    if (!r.addr) return false;

    if (on) {
        if (r.refCount++ > 0u) return true;
        uint32_t addrs[3], vals[3];
        unsigned cnt = 0;
        if (r.hasMode) { addrs[cnt] = r.addr + 8u; vals[cnt++] = r.mode; }
        addrs[cnt] = r.addr + 0u; vals[cnt++] = r.mv;
        addrs[cnt] = r.addr + 4u; vals[cnt++] = 1u;
        if (!sendRpmhBatch(addrs, vals, cnt)) {
            r.refCount--;
            IOLog("HOUJI-CAM: VRM ON fail %s\n", r.name);
            return false;
        }
        return true;
    }

    if (r.refCount == 0u || --r.refCount > 0u || r.neverOff) return true;
    const uint32_t addr = r.addr + 4u, val = 0u;
    return sendRpmhBatch(&addr, &val, 1u);
}

bool CameraPower::cbcrSet(uintptr_t base, uint32_t cbcr, bool on, bool skipHalt, bool clearHwcg)
{
    const uint32_t before = rd32(base, cbcr);
    if (before == 0xffffffffu) return false;
    if (!on) {
        wr32(base, cbcr, before & ~kCbcrEnable);
        if (skipHalt) { IODelay(20); return true; }
        for (unsigned i = 0; i < 400u && !(rd32(base, cbcr) & kCbcrClkOff); ++i) IODelay(5);
        return true;
    }

    uint32_t target = before | kCbcrEnable;
    if (clearHwcg) target &= ~kCbcrHwcg;
    wr32(base, cbcr, target);
    if (skipHalt) { IODelay(20); return true; }
    for (unsigned i = 0; i < 400u; ++i) {
        const uint32_t v = rd32(base, cbcr);
        if ((v & kCbcrClkOff) == 0u || ((v >> 28) & 7u) == 2u) return true;
        IODelay(5);
    }
    IOLog("HOUJI-CAM: CBCR timeout 0x%x val=0x%08x\n", cbcr, rd32(base, cbcr));
    return false;
}

bool CameraPower::rcgSet(uint32_t rcg, uint32_t src, uint32_t hidDiv)
{
    const uint32_t cfg = (src << kRcgCfgSrcShift) | (hidDiv & 0x1fu);
    upd32(camcc_.va, rcg, kRcgCmdRootEn, kRcgCmdRootEn);
    bool ok = false;
    for (unsigned i = 0; i < 500u; ++i) {
        if ((rd32(camcc_.va, rcg) & kRcgCmdRootOff) == 0u) { ok = true; break; }
        IODelay(1);
    }
    if (ok) {
        upd32(camcc_.va, rcg + kRcgCfgOff, kRcgCfgMask, cfg);
        upd32(camcc_.va, rcg, kRcgCmdUpdate, kRcgCmdUpdate);
        ok = false;
        for (unsigned i = 0; i < 500u; ++i) {
            if ((rd32(camcc_.va, rcg) & kRcgCmdUpdate) == 0u) { ok = true; break; }
            IODelay(1);
        }
    }
    upd32(camcc_.va, rcg, kRcgCmdRootEn, 0u);
    if (!ok) IOLog("HOUJI-CAM: RCG timeout 0x%x\n", rcg);
    return ok;
}

bool CameraPower::pll0ConfigureAndEnable()
{
    const uint32_t p = kCamCcPll0;
    const uint32_t curMode = rd32(camcc_.va, p + kPllMode);
    if ((rd32(camcc_.va, p + kPllOpmode) & kPllRun) && (curMode & kPllOutCtrl) && (curMode & kPllLockDet)) {
        return true;
    }

    static const struct { uint32_t off; uint32_t val; } kPllRegs[] = {
        { kPllLVal,        0x3eu | (kTrionPllCalVal << 16) | (kTrionPllCalVal << 24) },
        { kPllAlpha,       0x00008000u },
        { kPllConfigCtl,   0x20485699u },
        { kPllConfigCtlU,  0x00182261u },
        { kPllConfigCtlU1, 0x82aa299cu },
        { kPllUserCtl,     0x00008400u },
        { kPllUserCtlU,    0x00000005u },
        { kPllTestCtlU,    0x00000003u },
        { kPllTestCtlU1,   0x00009000u },
        { kPllTestCtlU2,   0x00000034u },
    };
    for (const auto &r : kPllRegs) wr32(camcc_.va, p + r.off, r.val);

    upd32(camcc_.va, p + kPllMode, kPllOutCtrl, 0u);
    wr32(camcc_.va, p + kPllOpmode, kPllStandby);
    upd32(camcc_.va, p + kPllMode, kPllResetN, kPllResetN);
    if (rd32(camcc_.va, p + kPllUserCtl) & kPllEnableVoteRun) return false;
    wr32(camcc_.va, p + kPllOpmode, kPllRun);

    bool locked = false;
    for (unsigned i = 0; i < 2000u; ++i) {
        if (rd32(camcc_.va, p + kPllMode) & kPllLockDet) { locked = true; break; }
        IODelay(1);
    }
    if (!locked) return false;
    upd32(camcc_.va, p + kPllUserCtl, kPllOutMask, kPllOutMask);
    upd32(camcc_.va, p + kPllMode, kPllOutCtrl, kPllOutCtrl);
    return true;
}

void CameraPower::pll0Disable()
{
    const uint32_t p = kCamCcPll0;
    if (rd32(camcc_.va, p + kPllUserCtl) & kPllEnableVoteRun) return;
    upd32(camcc_.va, p + kPllMode, kPllOutCtrl, 0u);
    IODelay(1);
    upd32(camcc_.va, p + kPllUserCtl, kPllOutMask, 0u);
    wr32(camcc_.va, p + kPllOpmode, kPllStandby);
}

bool CameraPower::gdscOn(uint32_t gdscr)
{
    upd32(camcc_.va, gdscr, kGdscHwControl | kGdscSwOverride | kGdscWaitMask,
          (2u << 20) | (2u << 16) | (0xfu << 12));
    upd32(camcc_.va, gdscr, kGdscSwCollapse, 0u);
    for (unsigned i = 0; i < 3000u; ++i) {
        if (rd32(camcc_.va, gdscr + kGdscCfgOff) & kGdscPwrUpComplete) {
            IODelay(1);
            upd32(camcc_.va, gdscr, kGdscRetainFfEnable, kGdscRetainFfEnable);
            return true;
        }
        IODelay(1);
    }
    return false;
}

void CameraPower::gdscOff(uint32_t gdscr)
{
    upd32(camcc_.va, gdscr, kGdscSwCollapse, kGdscSwCollapse);
    for (unsigned i = 0; i < 3000u && !(rd32(camcc_.va, gdscr + kGdscCfgOff) & kGdscPwrDnComplete); ++i) IODelay(1);
}

bool CameraPower::initGccCameraClocks()
{
    if (!gcc_.va && !mapMmio(kGccBase, kGccSize, gcc_)) return false;
    static const struct { uint32_t reg; uint8_t skip, clr; } kGcc[] = {
        { kGccCameraAhbCbcr,     1, 1 },
        { kGccCameraXoCbcr,      1, 0 },
        { kGccQmipCamNrtAhbCbcr, 0, 1 },
        { kGccQmipCamRtAhbCbcr,  0, 1 },
        { kGccCameraHfAxiCbcr,   1, 1 },
        { kGccCameraSfAxiCbcr,   1, 1 },
    };
    for (const auto &c : kGcc) cbcrSet(gcc_.va, c.reg, true, c.skip != 0, c.clr != 0);
    return true;
}

bool CameraPower::initCamCcClocks()
{
    if (!camcc_.va && !mapMmio(kCamCcBase, kCamCcSize, camcc_)) return false;
    static const uint32_t kPre[] = { kCamCcGdscCbcr, kCamCcSleepCbcr, kCamCcDrvXoCbcr, kCamCcDrvAhbCbcr };
    for (uint32_t r : kPre) cbcrSet(camcc_.va, r, true, true, false);

    if (!gdscOn(kCamCcTitanTopGdscr) || !pll0ConfigureAndEnable()) return false;

    static const RcgSpec kRcgs[] = {
        { kCamCcXoRcg, 0, 1 }, { kCamCcSlowAhbRcg, 2, 14 }, { kCamCcFastAhbRcg, 2, 3 },
        { kCamCcCamnocAxiRtRcg, 3, 1 }, /* 400 MHz = PLL0_OUT_ODD(400) / 1 per camcc-sm8650.c */
        { kCamCcCci0Rcg, 2, 31 }, { kCamCcCci1Rcg, 2, 31 },
    };
    for (const auto &r : kRcgs) if (!rcgSet(r.off, r.src, r.hid)) return false;

    cbcrSet(camcc_.va, kCamCcTitanShiftCbcr, true, true, false);
    cbcrSet(camcc_.va, kCamCcCoreAhbCbcr, true, true, false);
    static const uint32_t kCbcrs[] = {
        kCamCcCpasAhbCbcr, kCamCcCpasFastAhbCbcr, kCamCcQdssDebugXoCbcr,
        kCamCcCamnocXoCbcr, kCamCcCamnocDcdXoCbcr, kCamCcCamnocAxiRtCbcr,
        kCamCcCamnocAxiNrtCbcr, kCamCcCci0Cbcr, kCamCcCci1Cbcr,
    };
    for (uint32_t r : kCbcrs) if (!cbcrSet(camcc_.va, r, true, false, true)) return false;

    IOLog("HOUJI-CAM: CAMCC ready gdsc=0x%08x camnoc=0x%x/%x cpas=0x%x cci=0x%x/%x\n",
          rd32(camcc_.va, kCamCcTitanTopGdscr + kGdscCfgOff),
          rd32(camcc_.va, kCamCcCamnocAxiRtCbcr), rd32(camcc_.va, kCamCcCamnocAxiNrtCbcr),
          rd32(camcc_.va, kCamCcCpasAhbCbcr), rd32(camcc_.va, kCamCcCci0Cbcr), rd32(camcc_.va, kCamCcCci1Cbcr));
    return true;
}

bool CameraPower::cpasQchannelHandshake(bool on)
{
    if (!camcc_.va) return false;
    if (!cpas_.va && !mapMmio(kCpasBase, kCpasSize, cpas_)) return false;

    rcgSet(kCamCcIcpRcg, 3u, 1u);
    cbcrSet(camcc_.va, kCamCcIcpAhbCbcr, true, false, true);
    cbcrSet(camcc_.va, kCamCcIcpCbcr, true, false, true);

    wr32(cpas_.va, kCpasQchannelCtrl, on ? 1u : 0u);
    const uint32_t mask = on ? 1u : 3u, expect = on ? 1u : 0u;
    bool ok = false;
    for (unsigned i = 0; i < 250u; ++i) {
        if ((rd32(cpas_.va, kCpasQchannelStatus) & mask) == expect) { ok = true; break; }
        IODelay(200);
    }
    const uint32_t postStat = rd32(cpas_.va, kCpasQchannelStatus);

    cbcrSet(camcc_.va, kCamCcIcpCbcr, false, true);
    cbcrSet(camcc_.va, kCamCcIcpAhbCbcr, false, true);
    rcgSet(kCamCcIcpRcg, 0u, 1u);

    cpasQchannelOn_ = on && ok;
    IOLog("HOUJI-CAM: CPAS qchannel %s ok=%d stat=0x%x\n", on ? "ON" : "OFF", ok ? 1 : 0, postStat);
    return ok;
}

bool CameraPower::programCamNocQos()
{
    if (!camnoc_.va && !mapMmio(kCamNocBase, kCamNocSize, camnoc_)) return false;
    wr32(camnoc_.va, kCamNocRt0Urgency, 0x00000004u);
    static const struct { uint32_t base, urg; } kRt[] = {
        { kCamNocRt1Base, 0x1e40u }, { kCamNocRt2Base, 0x1c40u },
        { kCamNocRt3Base, 0x1c40u }, { kCamNocRt4Base, 0x1e40u },
    };
    for (const auto &p : kRt) {
        wr32(camnoc_.va, p.base + kCamNocPrioLowOff,   0x65555544u);
        wr32(camnoc_.va, p.base + kCamNocPrioHighOff,  0x66666666u);
        wr32(camnoc_.va, p.base + kCamNocUrgencyOff,   p.urg);
        wr32(camnoc_.va, p.base + kCamNocDangerLutOff, 0xffffff00u);
        wr32(camnoc_.va, p.base + kCamNocSafeLutOff,   0x0000000fu);
    }
    return true;
}

bool CameraPower::enableIfeLiteClocks()
{
    if (!subsystemReady_) return false;
    if (ifeLiteClksOn_) return true;
    if (!cpasQchannelOn_) cpasQchannelHandshake(true);
    programCamNocQos();

    /* 480 MHz = PLL0_MAIN(1200 MHz, src=1) / 2.5 (hid=4) per houji.dtb nominal/svs spec */
    static const uint32_t kRcgs[] = { kCamCcCphyRxRcg, kCamCcIfeLiteRcg, kCamCcIfeLiteCsidRcg };
    for (uint32_t r : kRcgs) if (!rcgSet(r, 1u, 4u)) return false;

    static const uint32_t kBranches[] = {
        kCamCcIfeLiteAhbCbcr, kCamCcIfeLiteCbcr, kCamCcCpasIfeLiteCbcr,
        kCamCcIfeLiteCsidCbcr, kCamCcIfeLiteCphyCbcr, kCamCcCsidCsiphyRxCbcr,
    };
    for (uint32_t r : kBranches) if (!cbcrSet(camcc_.va, r, true, false, true)) return false;
    ifeLiteClksOn_ = true;
    return true;
}

void CameraPower::disableIfeLiteClocks()
{
    if (!camcc_.va || !ifeLiteClksOn_) return;
    static const uint32_t kBranches[] = {
        kCamCcCsidCsiphyRxCbcr, kCamCcIfeLiteCphyCbcr, kCamCcIfeLiteCsidCbcr,
        kCamCcCpasIfeLiteCbcr, kCamCcIfeLiteCbcr, kCamCcIfeLiteAhbCbcr,
    };
    for (uint32_t r : kBranches) cbcrSet(camcc_.va, r, false, true);
    static const uint32_t kRcgs[] = { kCamCcIfeLiteCsidRcg, kCamCcIfeLiteRcg, kCamCcCphyRxRcg };
    for (uint32_t r : kRcgs) rcgSet(r, 0u, 1u);
    ifeLiteClksOn_ = false;
}

bool CameraPower::enableCsiphyPowerAndClocks(unsigned phyIdx)
{
    const PhyClkSpec *s = findPhyClk(phyIdx);
    if (!subsystemReady_ || !camcc_.va || !s) return false;
    if (csiphyOn_[phyIdx]) return true;

    if (!setVrmRail(kVrmLdoI3, true)) return false;
    if (!setVrmRail(kVrmLdoI2, true)) { setVrmRail(kVrmLdoI3, false); return false; }
    IODelay(500);

    if (!rcgSet(s->rcg, 1u, 5u) ||
        !cbcrSet(camcc_.va, s->timerCbcr, true, false, true) ||
        !cbcrSet(camcc_.va, s->phyCbcr, true, false, true)) {
        cbcrSet(camcc_.va, s->phyCbcr, false, true);
        cbcrSet(camcc_.va, s->timerCbcr, false, true);
        rcgSet(s->rcg, 0u, 1u);
        setVrmRail(kVrmLdoI2, false);
        setVrmRail(kVrmLdoI3, false);
        return false;
    }
    csiphyOn_[phyIdx] = true;
    return true;
}

void CameraPower::disableCsiphyPowerAndClocks(unsigned phyIdx)
{
    const PhyClkSpec *s = findPhyClk(phyIdx);
    if (!camcc_.va || !s || !csiphyOn_[phyIdx]) return;
    cbcrSet(camcc_.va, s->phyCbcr, false, true);
    cbcrSet(camcc_.va, s->timerCbcr, false, true);
    rcgSet(s->rcg, 0u, 1u);
    setVrmRail(kVrmLdoI2, false);
    setVrmRail(kVrmLdoI3, false);
    csiphyOn_[phyIdx] = false;
}

void CameraPower::shutdownCamCcClocks()
{
    if (!camcc_.va) return;
    for (unsigned p = 0; p < 6u; ++p) if (csiphyOn_[p]) disableCsiphyPowerAndClocks(p);
    disableIfeLiteClocks();
    if (cpasQchannelOn_) cpasQchannelHandshake(false);

    static const uint32_t kOff[] = {
        kCamCcMclk0Cbcr, kCamCcMclk1Cbcr, kCamCcMclk3Cbcr, kCamCcMclk4Cbcr,
        kCamCcCci0Cbcr, kCamCcCci1Cbcr, kCamCcCamnocAxiNrtCbcr, kCamCcCamnocAxiRtCbcr,
        kCamCcCamnocDcdXoCbcr, kCamCcCamnocXoCbcr, kCamCcQdssDebugXoCbcr,
        kCamCcCpasFastAhbCbcr, kCamCcCpasAhbCbcr, kCamCcCoreAhbCbcr, kCamCcTitanShiftCbcr,
    };
    for (uint32_t r : kOff) cbcrSet(camcc_.va, r, false, true);

    static const uint32_t kPark[] = {
        kCamCcCci0Rcg, kCamCcCci1Rcg, kCamCcCamnocAxiRtRcg, kCamCcFastAhbRcg, kCamCcSlowAhbRcg,
    };
    for (uint32_t r : kPark) rcgSet(r, 0u, 1u);
    pll0Disable();
    gdscOff(kCamCcTitanTopGdscr);
}

uintptr_t CameraPower::mapPin(unsigned gpio)
{
    for (unsigned i = 0; i < pinCount_; ++i) if (pinNums_[i] == gpio) return pins_[i].va;
    if (pinCount_ >= 24u) return 0;
    if (!mapMmio(kTlmmBase + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000u, pins_[pinCount_])) return 0;
    pinNums_[pinCount_] = gpio;
    return pins_[pinCount_++].va;
}

void CameraPower::setPinFunc(unsigned gpio, unsigned func, unsigned driveCode, unsigned pullCode)
{
    uintptr_t p = mapPin(gpio);
    if (!p) return;
    const uint32_t old = rd32(p, 0u);
    uint32_t next = ((func & 0xfu) << 2) | ((driveCode & 0x7u) << 6) | (pullCode & 0x3u);
    if (old & kTlmmEgpioPresent) next |= kTlmmEgpioPresent | kTlmmEgpioEnable;
    wr32(p, 0u, next);
}

void CameraPower::setPinOutput(unsigned gpio, bool high, unsigned driveCode)
{
    uintptr_t p = mapPin(gpio);
    if (!p) return;
    const uint32_t old = rd32(p, 0u);
    wr32(p, 4u, high ? kTlmmOutHigh : 0u);
    uint32_t next = kTlmmOutEnable | ((driveCode & 0x7u) << 6);
    if (old & kTlmmEgpioPresent) next |= kTlmmEgpioPresent | kTlmmEgpioEnable;
    wr32(p, 0u, next);
}

bool CameraPower::initSubsystem()
{
    if (subsystemReady_) return true;
    if (!initRpmh() || !voteArcCore() || !initGccCameraClocks() || !initCamCcClocks()) return false;

    static const uint8_t kCciPins[] = {
        kGpioCci0M0Sda, kGpioCci0M0Scl, kGpioCci0M1Sda, kGpioCci0M1Scl, kGpioCci1M0Sda, kGpioCci1M0Scl,
    };
    for (uint8_t g : kCciPins) setPinFunc(g, 1u, 0u, 0u);

    static const uint8_t kLowPins[] = {
        kGpioWideReset, kGpioFrontReset, kGpioUltraReset, kGpioTeleReset,
        kGpioWideAvddEn, kGpioUltraAvddEn, kGpioTeleAvddEn,
    };
    for (uint8_t g : kLowPins) setPinOutput(g, false);

    subsystemReady_ = true;
    return true;
}

void CameraPower::shutdownSubsystem()
{
    for (unsigned i = 0; i < kCamCount; ++i) {
        if (sensorOn_[i]) powerDownSensor(static_cast<CamId>(i));
    }
    shutdownCamCcClocks();
    subsystemReady_ = false;
    IOLog("HOUJI-CAM: subsystem cleanly powered down\n");
}

void CameraPower::setMclk(CamId cam, bool on)
{
    static const struct { uint32_t rcg, cbcr; uint8_t gpio; } kMclk[kCamCount] = {
        { kCamCcMclk0Rcg, kCamCcMclk0Cbcr, kGpioMclk0Wide  },
        { kCamCcMclk4Rcg, kCamCcMclk4Cbcr, kGpioMclk4Front },
        { kCamCcMclk1Rcg, kCamCcMclk1Cbcr, kGpioMclk1Ultra },
        { kCamCcMclk3Rcg, kCamCcMclk3Cbcr, kGpioMclk3Tele  },
    };
    if (cam >= kCamCount) return;
    const auto &m = kMclk[cam];
    if (on) {
        setPinFunc(m.gpio, 1u, 0u, 0u);
        rcgSet(m.rcg, 0u, 1u);
        cbcrSet(camcc_.va, m.cbcr, true);
    } else {
        cbcrSet(camcc_.va, m.cbcr, false, true);
        setPinOutput(m.gpio, false);
    }
}

bool CameraPower::powerUpSensor(CamId cam)
{
    if (!subsystemReady_ || cam >= kCamCount) return false;
    if (sensorOn_[cam]) return true;

    struct SensorPwr {
        uint8_t resetGpio, avddGpio; /* 0 = VRM VANA instead of GPIO */
        uint8_t vaf, vana, vio, vdig; /* kVrmCount = none */
        bool s5kOrder;
    };
    static const SensorPwr kPwr[kCamCount] = {
        { kGpioWideReset,  kGpioWideAvddEn,  kVrmLdoM6, kVrmCount, kVrmLdoB10, kVrmLdoM2, false },
        { kGpioFrontReset, 0u,               kVrmCount, kVrmLdoM3, kVrmLdoM5,  kVrmLdoM1, false },
        { kGpioUltraReset, kGpioUltraAvddEn, kVrmCount, kVrmCount, kVrmLdoB10, kVrmLdoC2, true  },
        { kGpioTeleReset,  kGpioTeleAvddEn,  kVrmLdoM7, kVrmCount, kVrmLdoB10, kVrmLdoE1, true  },
    };
    const auto &p = kPwr[cam];

    setPinOutput(p.resetGpio, false);
    if (!setVrmRail(kVrmBobB2, true)) return false;
    IOSleep(2);

    bool ok = true;
    if (p.vaf < kVrmCount)  { ok = setVrmRail(static_cast<VrmId>(p.vaf), true);  IOSleep(1); }
    if (ok && p.s5kOrder) {
        ok = setVrmRail(static_cast<VrmId>(p.vio), true);  IOSleep(1);
        if (ok) { ok = setVrmRail(static_cast<VrmId>(p.vdig), true); IOSleep(5); }
        if (ok) {
            setPinOutput(p.avddGpio, true); IOSleep(3);
            setPinOutput(p.resetGpio, true); IOSleep(5);
            setMclk(cam, true); IOSleep(10);
        }
    } else if (ok) {
        if (p.avddGpio) {
            setPinOutput(p.avddGpio, true);
            IOSleep(3);
            if (cam == kCamWide) {
                uintptr_t pv = mapPin(p.avddGpio);
                if (pv) IOLog("HOUJI-CAM: Wide VANA gpio%u cfg=0x%08x inout=0x%08x\n",
                              p.avddGpio, rd32(pv, 0u), rd32(pv, 4u));
            }
        } else {
            ok = setVrmRail(static_cast<VrmId>(p.vana), true);
            IOSleep(1);
        }
        if (ok) { ok = setVrmRail(static_cast<VrmId>(p.vio), true); IOSleep(1); }
        if (ok) { ok = setVrmRail(static_cast<VrmId>(p.vdig), true); IOSleep(2); }
        if (ok) {
            setMclk(cam, true); IOSleep(2);
            setPinOutput(p.resetGpio, true); IOSleep(6);
        }
    }

    if (!ok) {
        sensorOn_[cam] = true;
        powerDownSensor(cam);
        return false;
    }
    sensorOn_[cam] = true;
    return true;
}

void CameraPower::powerDownSensor(CamId cam)
{
    if (cam >= kCamCount || !sensorOn_[cam]) return;

    struct SensorPwr { uint8_t resetGpio, avddGpio, vaf, vana, vio, vdig; bool s5kOrder; };
    static const SensorPwr kPwr[kCamCount] = {
        { kGpioWideReset,  kGpioWideAvddEn,  kVrmLdoM6, kVrmCount, kVrmLdoB10, kVrmLdoM2, false },
        { kGpioFrontReset, 0u,               kVrmCount, kVrmLdoM3, kVrmLdoM5,  kVrmLdoM1, false },
        { kGpioUltraReset, kGpioUltraAvddEn, kVrmCount, kVrmCount, kVrmLdoB10, kVrmLdoC2, true  },
        { kGpioTeleReset,  kGpioTeleAvddEn,  kVrmLdoM7, kVrmCount, kVrmLdoB10, kVrmLdoE1, true  },
    };
    const auto &p = kPwr[cam];

    setMclk(cam, false);
    IOSleep(1);
    setPinOutput(p.resetGpio, false);
    IOSleep(1);
    if (p.s5kOrder) {
        setPinOutput(p.avddGpio, false);
        IOSleep(8);
        setVrmRail(static_cast<VrmId>(p.vdig), false); IOSleep(1);
        setVrmRail(static_cast<VrmId>(p.vio), false);  IOSleep(1);
        if (p.vaf < kVrmCount) { setVrmRail(static_cast<VrmId>(p.vaf), false); IOSleep(1); }
    } else {
        setVrmRail(static_cast<VrmId>(p.vdig), false);
        setVrmRail(static_cast<VrmId>(p.vio), false);
        if (p.avddGpio) setPinOutput(p.avddGpio, false);
        else setVrmRail(static_cast<VrmId>(p.vana), false);
        if (p.vaf < kVrmCount) { setVrmRail(static_cast<VrmId>(p.vaf), false); IOSleep(1); }
    }
    setVrmRail(kVrmBobB2, false);
    IOSleep(2);
    sensorOn_[cam] = false;
}

} // namespace HoujiCam
