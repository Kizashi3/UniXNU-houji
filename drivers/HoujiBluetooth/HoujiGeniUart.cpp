/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8650 (pineapple) GCC_QUPV3_WRAP2_S6 clock and DFS/RCG2 driver for Xiaomi 14 (houji).
 * Verified against Linux v6.12 drivers/clk/qcom/gcc-sm8650.c and houji-stock.dts.
 * Shares QUP2 vote register 0x52010 with Audio CS35L41 I2C (QUP2_SE0 = BIT(4));
 * clock-off ONLY clears BIT(10) (S6) and NEVER clears bits 0..4. */

#include "HoujiGeniUart.h"
#include "qbt_geni.h"
#include "HoujiSmmuBypass.h"

#include <IOKit/IOLib.h>
#include <sys/errno.h>

extern "C" {
void houji_hw_lock(void);
void houji_hw_unlock(void);
}

namespace {

constexpr uint64_t kGccBase       = 0x00100000ULL;
constexpr uint32_t kGccGpll0Mode  = 0x00000u; /* bit 31 = GPLL0_LOCK */
constexpr uint32_t kGccGpll0Vote  = 0x52020u; /* bit 0  = GPLL0 enable (SM8650!) */
constexpr uint32_t kGccWrap2Vote  = 0x52010u; /* bits 0..3 = core/ahb/2x, bit 4 = S0 (Audio), bit 10 = S6 (BT) */
constexpr uint32_t kWrap2CoreBits = 0x0fu;
constexpr uint32_t kWrap2S6Bit    = 1u << 10;
constexpr uint32_t kWrap2S6Cbcr   = 0x1e754u;
constexpr uint32_t kWrap2S6Rcg    = 0x1e760u;
constexpr uint32_t kCbcrClkOff    = 1u << 31;
constexpr uint32_t kSeGeniClkSel  = 0x7cu;

constexpr uint32_t kWrap2CoreHalts[] = { 0x2328cu, 0x23290u, 0x23294u, 0x232a4u };

/* gcc-sm8650.c parent_map_10: BI_TCXO=0 (19.2M), GPLL0_MAIN=1 (600M), GPLL0_EVEN=6 (300M). */
constexpr uint32_t kSrcTcxo      = 0u;
constexpr uint32_t kSrcGpll0Main = 1u;
constexpr uint32_t kSrcGpll0Even = 6u;

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t srcRateHz(unsigned src) {
    switch (src) {
    case kSrcTcxo:      return 19200000ULL;
    case kSrcGpll0Main: return 600000000ULL;
    case kSrcGpll0Even: return 300000000ULL;
    default:            return 0ULL;
    }
}

uint64_t dfsLevelHz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    const unsigned src  = (cfg >> 8) & 7u;
    const unsigned mode = (cfg >> 12) & 3u;
    const unsigned hid  = cfg & 0x1fu;
    uint64_t prate = srcRateHz(src);
    if (!prate) return 0ULL;
    if (hid) {
        prate *= 2ULL;
        prate /= (hid + 1u);
    }
    if (mode) {
        const uint32_t m = mreg & 0xffffu;
        const uint32_t n = ((~nreg) & 0xffffu) + m;
        if (n) {
            prate *= m;
            prate /= n;
        }
    }
    return prate;
}

bool rateMatchesBaud(uint64_t sourceHz, uint32_t baud, unsigned oversampling, uint64_t *outErrPpm) {
    if (!sourceHz || !baud || (oversampling != 16u && oversampling != 32u)) return false;
    const uint64_t target = (uint64_t)baud * oversampling;
    const uint64_t div = (sourceHz + target / 2ULL) / target;
    if (!div || div > 4095ULL) return false;
    const uint64_t actual = sourceHz / div;
    const uint64_t diff = (actual > target) ? (actual - target) : (target - actual);
    if (diff * 100ULL > target) return false;
    if (outErrPpm) *outErrPpm = (diff * 1000000ULL) / target;
    return true;
}

struct RcgPlan {
    uint32_t baud;
    uint32_t sourceHz;
    uint32_t src;
    uint32_t hid;  /* 2*div - 1: 1 => /1 */
    uint16_t m;
    uint16_t n;
};

/* Exact 0.000% baud-error SM8650 RCG2 plans (from gcc-sm8650.c ftbl_gcc_qupv3_wrap2_s6_clk_src + 3.2M). */
constexpr RcgPlan kDirectPlans[] = {
    {  115200u,  7372800u, kSrcGpll0Even, 1u,  384u, 15625u },
    { 2000000u, 32000000u, kSrcGpll0Even, 1u,    8u,    75u },
    { 3000000u, 48000000u, kSrcGpll0Even, 1u,    4u,    25u },
    { 3200000u, 51200000u, kSrcGpll0Even, 1u,   64u,   375u },
    { 4000000u, 64000000u, kSrcGpll0Even, 1u,   16u,    75u },
};

bool programDirectRcg(uintptr_t rcg, const RcgPlan &p) {
    const uint32_t mode = p.n ? (2u << 12) : 0u; /* dual-edge MND when n != 0 */
    const uint32_t cfg  = (p.hid & 0x1fu) | ((p.src & 7u) << 8) | mode;
    if (p.n) {
        const uint32_t notNMinusM = (~(uint32_t)(p.n - p.m)) & 0xffffu;
        const uint32_t not2D      = (~(uint32_t)p.n) & 0xffffu;
        wr32(rcg, 0x08u, p.m);
        wr32(rcg, 0x0cu, notNMinusM);
        wr32(rcg, 0x10u, not2D);
    }
    wr32(rcg, 0x04u, cfg);
    wr32(rcg, 0x00u, rd32(rcg, 0x00u) | 1u); /* CMD_UPDATE */
    for (unsigned i = 0; i < 1000u; ++i) {
        if (!(rd32(rcg, 0x00u) & 1u)) return true;
        IODelay(1);
    }
    return false;
}

} // namespace

bool houji_geni_map_mmio(uint64_t pa, size_t size, HoujiMmioRegion &out) {
    out.mem = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(pa), size, kIODirectionInOut);
    if (!out.mem) return false;
    out.map = out.mem->map(kIOMapInhibitCache);
    if (!out.map) {
        out.mem->release();
        out.mem = nullptr;
        return false;
    }
    out.va = static_cast<uintptr_t>(out.map->getVirtualAddress());
    return out.va != 0;
}

void houji_geni_unmap_mmio(HoujiMmioRegion &reg) {
    if (reg.map) { reg.map->release(); reg.map = nullptr; }
    if (reg.mem) { reg.mem->release(); reg.mem = nullptr; }
    reg.va = 0;
}

bool houji_geni_clock_init(HoujiGeniClockState &clk) {
    if (clk.mapped) return true;
    if (!houji_geni_map_mmio(kGccBase,           0x1000u, clk.gccLow) ||
        !houji_geni_map_mmio(kGccBase + 0x1e000, 0x1000u, clk.gcc1e)  ||
        !houji_geni_map_mmio(kGccBase + 0x23000, 0x1000u, clk.gcc23)  ||
        !houji_geni_map_mmio(kGccBase + 0x52000, 0x1000u, clk.gccVote)) {
        houji_geni_unmap_mmio(clk.gccLow);
        houji_geni_unmap_mmio(clk.gcc1e);
        houji_geni_unmap_mmio(clk.gcc23);
        houji_geni_unmap_mmio(clk.gccVote);
        return false;
    }
    clk.mapped = true;
    clk.lastDfsLevel = 0u;
    clk.lastSourceHz = 0u;
    clk.lastBaud = 0u;

    const uintptr_t rcg = clk.gcc1e.va + (kWrap2S6Rcg & 0xfffu);
    const uint32_t cmd = rd32(rcg, 0x00u);
    clk.dfsEnabled = (cmd & 2u) != 0u;
    for (unsigned l = 0; l < 8u; ++l) {
        clk.dfsHz[l] = clk.dfsEnabled
            ? dfsLevelHz(rd32(rcg, 0x1cu + 4u * l), rd32(rcg, 0x5cu + 4u * l), rd32(rcg, 0x9cu + 4u * l))
            : 0ULL;
    }
    IOLog("HOUJI-BT: GCC QUP2_S6 rcg_cmd=0x%x dfs=%d rates=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
          cmd, clk.dfsEnabled ? 1 : 0,
          clk.dfsHz[0], clk.dfsHz[1], clk.dfsHz[2], clk.dfsHz[3],
          clk.dfsHz[4], clk.dfsHz[5], clk.dfsHz[6], clk.dfsHz[7]);
    return true;
}

bool houji_geni_clock_set(HoujiGeniClockState &clk, bool enable) {
    if (!clk.mapped) return false;
    if (enable) {
        houji_hw_lock();
        wr32(clk.gccVote.va, kGccGpll0Vote & 0xfffu, rd32(clk.gccVote.va, kGccGpll0Vote & 0xfffu) | 1u);
        houji_hw_unlock();
        for (unsigned i = 0; i < 10000u && !(rd32(clk.gccLow.va, kGccGpll0Mode) & (1u << 31)); ++i)
            IODelay(10);

        houji_hw_lock();
        wr32(clk.gccVote.va, kGccWrap2Vote & 0xfffu,
             rd32(clk.gccVote.va, kGccWrap2Vote & 0xfffu) | kWrap2CoreBits | kWrap2S6Bit);
        houji_hw_unlock();

        bool ok = false;
        for (unsigned i = 0; i < 2000u && !ok; ++i) {
            ok = true;
            for (uint32_t reg : kWrap2CoreHalts) {
                const uint32_t v = rd32(clk.gcc23.va, reg & 0xfffu);
                if ((v & kCbcrClkOff) && !(v & 2u)) ok = false;
            }
            const uint32_t s6 = rd32(clk.gcc1e.va, kWrap2S6Cbcr & 0xfffu);
            if ((s6 & kCbcrClkOff) && !(s6 & 2u)) ok = false;
            if (!ok) IODelay(10);
        }
        return ok;
    }

    /* Gate OFF ONLY S6 (BIT(10)); NEVER touch bits 0..4 (Wrap2 core/AHB + Audio S0). */
    houji_hw_lock();
    wr32(clk.gccVote.va, kGccWrap2Vote & 0xfffu,
         rd32(clk.gccVote.va, kGccWrap2Vote & 0xfffu) & ~kWrap2S6Bit);
    houji_hw_unlock();
    return true;
}

uint32_t houji_geni_pick_fast_baud(const HoujiGeniClockState &clk, unsigned oversampling, uint32_t requested) {
    const uint32_t order[] = { 3200000u, 3000000u, 4000000u, 2000000u, 115200u };
    if (requested) {
        if (!clk.dfsEnabled) {
            for (const auto &p : kDirectPlans) {
                if (p.baud == requested) return requested;
            }
        } else {
            for (unsigned l = 0; l < 8u; ++l) {
                if (rateMatchesBaud(clk.dfsHz[l], requested, oversampling, nullptr)) return requested;
            }
        }
    }
    if (!clk.dfsEnabled) {
        /* 3,000,000 baud (48 MHz = 300M * 4/25) is Qualcomm's standard SM8650 QUP2_S6 UART rate. */
        return 3000000u;
    }
    for (uint32_t cand : order) {
        for (unsigned l = 0; l < 8u; ++l) {
            uint64_t errPpm = 0;
            if (rateMatchesBaud(clk.dfsHz[l], cand, oversampling, &errPpm) && errPpm <= 2000ULL) {
                return cand;
            }
        }
    }
    return 115200u;
}

int houji_geni_configure_baud(HoujiGeniClockState &clk, uintptr_t seVa, struct qbt_geni *g,
                              uint32_t baud, unsigned oversampling) {
    if (!clk.mapped || !seVa || !g) return -EINVAL;
    uint32_t sourceHz = 0u;
    unsigned dfsLevel = 0u;

    if (clk.dfsEnabled) {
        uint64_t bestErr = UINT64_MAX;
        unsigned bestIdx = 0xffu;
        for (unsigned l = 0; l < 8u; ++l) {
            uint64_t errPpm = 0;
            if (!rateMatchesBaud(clk.dfsHz[l], baud, oversampling, &errPpm)) continue;
            if (errPpm < bestErr || (errPpm == bestErr && bestIdx != 0xffu && clk.dfsHz[l] < clk.dfsHz[bestIdx])) {
                bestErr = errPpm;
                bestIdx = l;
            }
        }
        if (bestIdx == 0xffu) {
            IOLog("HOUJI-BT: no DFS level matches baud=%u osr=%u\n", baud, oversampling);
            return -ERANGE;
        }
        dfsLevel = bestIdx;
        sourceHz = static_cast<uint32_t>(clk.dfsHz[bestIdx]);
    } else {
        const RcgPlan *plan = nullptr;
        for (const auto &p : kDirectPlans) {
            if (p.baud == baud) { plan = &p; break; }
        }
        if (!plan) {
            IOLog("HOUJI-BT: no direct RCG plan for baud=%u\n", baud);
            return -EINVAL;
        }
        const uintptr_t rcg = clk.gcc1e.va + (kWrap2S6Rcg & 0xfffu);
        if (!programDirectRcg(rcg, *plan)) {
            IOLog("HOUJI-BT: RCG2 CMD_UPDATE timeout for baud=%u\n", baud);
            return -ETIMEDOUT;
        }
        dfsLevel = 0u;
        sourceHz = plan->sourceHz;
    }

    int rc = qbt_geni_set_rate(g, baud, sourceHz, oversampling);
    if (rc != 0) {
        IOLog("HOUJI-BT: qbt_geni_set_rate(baud=%u, src=%u, osr=%u) failed rc=%d\n",
              baud, sourceHz, oversampling, rc);
        return rc;
    }
    /* qbt_geni_set_rate writes G_CLK_SEL=0; restore DFS index when DFS is enabled! */
    wr32(seVa, kSeGeniClkSel, dfsLevel);
    clk.lastDfsLevel = dfsLevel;
    clk.lastSourceHz = sourceHz;
    clk.lastBaud = baud;
    IOLog("HOUJI-BT: UART rate set baud=%u src=%u osr=%u dfs=%d sel=%u mclk=0x%x\n",
          baud, sourceHz, oversampling, clk.dfsEnabled ? 1 : 0, dfsLevel, rd32(seVa, 0x48u));
    return 0;
}

void houji_geni_restore_clk_sel(const HoujiGeniClockState &clk, uintptr_t seVa) {
    if (clk.dfsEnabled && seVa) {
        wr32(seVa, kSeGeniClkSel, clk.lastDfsLevel);
    }
}
