/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room SM8650 CSIPHY v2.2.0 (2PH D-PHY) & v2.2.0-n3 (3PH C-PHY) bring-up & teardown. */
#include "HoujiCameraCsiphy.h"
#include "HoujiCameraRegs.h"

#include <IOKit/IOLib.h>

namespace HoujiCam {

bool CameraCsiphy::start(CameraPower &pwr, const CameraTables &tbl, unsigned phyIdx,
                         bool isCphy, uint16_t settleCnt, bool enableSkew)
{
    if (active_) stop(pwr);
    const CamTblHeader *hdr = tbl.header();
    if (!hdr) return false;

    if (!pwr.enableCsiphyPowerAndClocks(phyIdx)) {
        IOLog("HOUJI-CAM: CSIPHY%u power/clocks FAILED\n", phyIdx);
        return false;
    }

    if (!mapMmio(csiphyPhys(phyIdx), kCsiphySize, phy_)) {
        IOLog("HOUJI-CAM: CSIPHY%u MMIO map failed\n", phyIdx);
        pwr.disableCsiphyPowerAndClocks(phyIdx);
        return false;
    }

    phyIdx_ = phyIdx;
    isCphy_ = isCphy;

    /* 1. Enter CSIPHY reset (0x1000 = 0x01, 10 us; SM8650 v2.2.0 has no 0x1184 REFGEN poll) */
    wr32(phy_.va, kCsiphyCmnCtrl0, 0x01u);
    IODelay(10);

    /* 2. Read HW version from v2.2.0 version reg (0x1028) & SHOW_REV_ID (CTRL6=2 -> 0x10e0..0x10ec) */
    const uint32_t ver1028 = rd32(phy_.va, 0x1028u);
    const uint32_t r1184   = rd32(phy_.va, kCsiphyRefgenStatus);
    wr32(phy_.va, kCsiphyCmnCtrl6, 0x02u);
    hwVer_ = (rd32(phy_.va, kCsiphyCmnStatus12 + 0u) & 0xffu) |
             ((rd32(phy_.va, kCsiphyCmnStatus12 + 4u) & 0xffu) << 8) |
             ((rd32(phy_.va, kCsiphyCmnStatus12 + 8u) & 0xffu) << 16) |
             ((rd32(phy_.va, kCsiphyCmnStatus12 + 12u) & 0xffu) << 24);

    /* 4. Lane enable: 0xd5 = 4-lane D-PHY (LN0..3 + CLK), 0x2a = 3-trio C-PHY (TRIO0..2) */
    const uint32_t laneEn = isCphy ? 0x2au : 0xd5u;
    wr32(phy_.va, kCsiphyCmnCtrl5, laneEn);

    /* 5. Common registers (csiphy_common_reg_2_2_0; 3PH C-PHY requires CMN_CTRL35 0x108c = 0x0e for TRIO0..2) */
    uint32_t cnt = 0;
    const CamTblPhyReg *cmn = tbl.phySlice(hdr->phyCommon, &cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t v = cmn[i].val;
        if (isCphy && cmn[i].addr == kCsiphyCmnCtrl35) v = 0x0eu;
        wr32(phy_.va, cmn[i].addr, v);
        if (cmn[i].delayUs) IODelay(cmn[i].delayUs);
    }
    IODelay(10);

    /* 6. Mode-specific register sequence */
    if (!isCphy) {
        /* 2PH D-PHY (csiphy_2ph_v2_2_0_reg) */
        const CamTblPhyReg *regs = tbl.phySlice(hdr->phy2ph, &cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            const CamTblPhyReg &r = regs[i];
            if (r.paramType == kCsiphyParamSkew && !enableSkew) {
                continue; /* Preserve 0x94/0x494/0x894/0xc94 = 0x07 when deskew is disabled */
            }
            uint32_t v = r.val;
            if (r.paramType == kCsiphyParamSettleLo)      v = settleCnt & 0xffu;
            else if (r.paramType == kCsiphyParamSettleHi) v = (settleCnt >> 8) & 0xffu;
            wr32(phy_.va, r.addr, v);
            if (r.delayUs) IODelay(r.delayUs);
        }
    } else {
        /* 3PH C-PHY N3: datarate_220_3p5Gsps_n3 FIRST, then csiphy_3ph_v2_2_0_reg */
        const CamTblPhyReg *dr = tbl.phySlice(hdr->phy3phRate3p5, &cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            const CamTblPhyReg &r = dr[i];
            if (r.paramType & kCsiphyParamSkipMask) continue;
            uint32_t v = r.val;
            if (r.paramType == kCsiphyParamSettleLo)      v = settleCnt & 0xffu;
            else if (r.paramType == kCsiphyParamSettleHi) v = (settleCnt >> 8) & 0xffu;
            wr32(phy_.va, r.addr, v);
            if (r.delayUs) IODelay(r.delayUs);
        }

        const CamTblPhyReg *regs3 = tbl.phySlice(hdr->phy3ph, &cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            wr32(phy_.va, regs3[i].addr, regs3[i].val);
            if (regs3[i].delayUs) IODelay(regs3[i].delayUs);
        }
    }

    /* 7. IRQ mask setup (csiphy_irq_reg_2_2_0) */
    const CamTblPhyReg *irqs = tbl.phySlice(hdr->phyIrq, &cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        wr32(phy_.va, irqs[i].addr, irqs[i].val);
        if (irqs[i].delayUs) IODelay(irqs[i].delayUs);
    }

    /* 8. Release from reset: 2PH D-PHY = 0x02, 3PH C-PHY = 0x0e + 3048 us (csiphy_reset_exit_reg_2_2_0) */
    if (isCphy) {
        wr32(phy_.va, kCsiphyCmnCtrl0, 0x0eu);
        IODelay(3048);
    } else {
        wr32(phy_.va, kCsiphyCmnCtrl0, 0x02u);
        IODelay(100);
    }

    active_ = true;
    IOLog("HOUJI-CAM: CSIPHY%u %s UP v1028=0x%08x rev=0x%08x r1184=0x%x lane=0x%02x settle=%u skew=%d\n",
          phyIdx, isCphy ? "3PH-CPHY" : "2PH-DPHY", ver1028, hwVer_, r1184, laneEn, settleCnt, enableSkew ? 1 : 0);
    return true;
}

#ifdef HOUJI_CAM_SELFTEST
void CameraCsiphy::logStatus(const char *tag) const
{
    if (!active_ || !phy_.va) return;
    const uint32_t irq0 = rd32(phy_.va, 0x10b0u);
    if (isCphy_) {
        const uint32_t t0 = rd32(phy_.va, kCsiphy3phTrio0Status) & 0x1fu;
        const uint32_t t1 = rd32(phy_.va, kCsiphy3phTrio1Status) & 0x1fu;
        const uint32_t t2 = rd32(phy_.va, kCsiphy3phTrio2Status) & 0x1fu;
        IOLog("HOUJI-CAM: %s CSIPHY%u 3PH trios=0x%x/0x%x/0x%x irq0=0x%x\n", tag, phyIdx_, t0, t1, t2, irq0);
    } else {
        const uint32_t st = rd32(phy_.va, kCsiphy2phStatus);
        IOLog("HOUJI-CAM: %s CSIPHY%u 2PH status=0x%08x irq0=0x%x\n", tag, phyIdx_, st, irq0);
    }
}

#endif

void CameraCsiphy::stop(CameraPower &pwr)
{
    if (!active_) return;
    if (phy_.va) {
        wr32(phy_.va, kCsiphyCmnCtrl33, 0x00u);
        wr32(phy_.va, kCsiphyCmnCtrl35, 0x00u);
        IODelay(10);
        wr32(phy_.va, kCsiphyCmnCtrl7, 0x00u);
        wr32(phy_.va, kCsiphyCmnCtrl6, 0x00u);
        wr32(phy_.va, kCsiphyCmnCtrl5, 0x00u);
        wr32(phy_.va, kCsiphyCmnCtrl0, 0x01u);
        IODelay(10);
        unmapMmio(phy_);
    }
    pwr.disableCsiphyPowerAndClocks(phyIdx_);
    active_ = false;
}

} // namespace HoujiCam
