/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room SM8650 (pineapple / Xiaomi 14 houji) camera hardware register definitions.
 * Verified against mainline Linux sm8650 clock/pinctrl/cci definitions, Xiaomi 14 DTB,
 * and Titan 880 CSID-Lite / VFE-Lite Bus Ver3 / TPG v1.4 hardware offsets. */
#ifndef HOUJI_CAMERA_REGS_H
#define HOUJI_CAMERA_REGS_H

#include <stdint.h>

namespace HoujiCam {

/* ---- SoC Physical Apertures ---- */
constexpr uint64_t kGccBase         = 0x00100000ULL;
constexpr uint64_t kGccSize         = 0x00060000ULL;
constexpr uint64_t kCpasBase        = 0x0ac13000ULL;
constexpr uint64_t kCpasSize        = 0x00001000ULL;
constexpr uint64_t kCamNocBase      = 0x0ac19000ULL; /* SM8650 CAMNOC QoS (houji.dtb reg-names="cam_camnoc", sz 0xac80) */
constexpr uint64_t kCamNocSize      = 0x0000b000ULL;
constexpr uint64_t kCci0Base        = 0x0ac15000ULL; /* M0=Tele S5KJN1+GT9764V+BU24618, M1=Wide OVX9000+AK7316 */
constexpr uint64_t kCci1Base        = 0x0ac16000ULL; /* M0=Ultra S5KJN1 */
constexpr uint64_t kCciSize         = 0x00001000ULL;
constexpr uint64_t kIfeLite0Base    = 0x0accb000ULL; /* Shared CSID-Lite0 (+0x000..+0x9ff) + VFE-Lite0 (+0x1000..+0x27ff) */
constexpr uint64_t kIfeLite0Size    = 0x00003000ULL;
constexpr uint64_t kIfeLite1Base    = 0x0acd0000ULL; /* Shared CSID-Lite1 (+0x000..+0x9ff) + VFE-Lite1 (+0x1000..+0x27ff) */
constexpr uint64_t kIfeLite1Size    = 0x00003000ULL;
static inline uint64_t ifeLitePhys(unsigned pipeIdx) { return pipeIdx ? kIfeLite1Base : kIfeLite0Base; }
constexpr uint64_t kCsiphyBase      = 0x0ace4000ULL; /* CSIPHY0..5 @ 0x0ace4000 + idx * 0x2000 (houji.dtb) */
constexpr uint64_t kCsiphyStride    = 0x00002000ULL;
constexpr uint64_t kCsiphySize      = 0x00002000ULL;
constexpr uint64_t kTpg13Base       = 0x0acf6000ULL; /* TPG13 v1.4.0 (phy-id=0) */

static inline uint64_t csiphyPhys(unsigned phyIdx) { return kCsiphyBase + static_cast<uint64_t>(phyIdx) * kCsiphyStride; }
constexpr uint64_t kTpg13Size       = 0x00001000ULL;
constexpr uint64_t kCamCcBase       = 0x0ade0000ULL;
constexpr uint64_t kCamCcSize       = 0x00020000ULL;
constexpr uint64_t kTlmmBase        = 0x0f100000ULL;
constexpr uint64_t kSmmuBase        = 0x15000000ULL;
constexpr uint64_t kSmmuSize        = 0x000d0000ULL;
constexpr uint64_t kRscDrvBase      = 0x17a20000ULL;
constexpr uint64_t kRscDrvSize      = 0x00010000ULL;
constexpr uint64_t kCmdDbBase       = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize       = 0x00020000ULL;

/* ---- APPS SMMU Stream IDs (houji.dtb msm_cam_smmu_ife: iommus = <0x52 0x800 0x20>) ---- */
constexpr uint16_t kCamIfeSid0      = 0x0800u;
constexpr uint16_t kCamIfeSid1      = 0x0820u;
constexpr uint32_t kSmmuSgfsr       = 0x0048u;
constexpr uint32_t kSmmuSgfsynr1    = 0x0054u;

/* ---- GCC Clocks (gcc-sm8650) ---- */
constexpr uint32_t kGccCameraAhbCbcr     = 0x26004u; /* critical */
constexpr uint32_t kGccQmipCamNrtAhbCbcr = 0x26008u; /* hwcg */
constexpr uint32_t kGccQmipCamRtAhbCbcr  = 0x2600cu; /* hwcg */
constexpr uint32_t kGccCameraHfAxiCbcr   = 0x26010u; /* halt_skip, hwcg */
constexpr uint32_t kGccCameraSfAxiCbcr   = 0x2601cu; /* halt_skip, hwcg */
constexpr uint32_t kGccCameraXoCbcr      = 0x26028u; /* critical */

/* ---- CAMCC Clocks & GDSC (camcc-sm8650) ---- */
constexpr uint32_t kCamCcPll0            = 0x00000u; /* Lucid OLE: 1200 MHz main, 600 MHz even, 400 MHz odd */

/* Lucid OLE PLL register layout (matches SM8650 PadIrisClock.c) */
constexpr uint32_t kPllMode              = 0x00u;
constexpr uint32_t kPllOpmode            = 0x04u;
constexpr uint32_t kPllLVal              = 0x10u;
constexpr uint32_t kPllAlpha             = 0x14u;
constexpr uint32_t kPllUserCtl           = 0x18u;
constexpr uint32_t kPllUserCtlU          = 0x1cu;
constexpr uint32_t kPllConfigCtl         = 0x20u;
constexpr uint32_t kPllConfigCtlU        = 0x24u;
constexpr uint32_t kPllConfigCtlU1       = 0x28u;
constexpr uint32_t kPllTestCtl           = 0x2cu;
constexpr uint32_t kPllTestCtlU          = 0x30u;
constexpr uint32_t kPllTestCtlU1         = 0x34u;
constexpr uint32_t kPllTestCtlU2         = 0x38u;

constexpr uint32_t kPllOutCtrl           = 1u << 0;
constexpr uint32_t kPllResetN            = 1u << 2;
constexpr uint32_t kPllLockDet           = 1u << 31;
constexpr uint32_t kPllStandby           = 0u;
constexpr uint32_t kPllRun               = 1u;
constexpr uint32_t kPllOutMask           = 7u; /* main | even | odd */
constexpr uint32_t kPllEnableVoteRun     = 1u << 25;
constexpr uint32_t kTrionPllCalVal       = 0x44u;

/* CAMCC critical CBCRs */
constexpr uint32_t kCamCcGdscCbcr        = 0x132ecu;
constexpr uint32_t kCamCcSleepCbcr       = 0x13308u;
constexpr uint32_t kCamCcDrvXoCbcr       = 0x13314u;
constexpr uint32_t kCamCcDrvAhbCbcr      = 0x13318u;

/* CAMCC Titan Top GDSC */
constexpr uint32_t kCamCcTitanTopGdscr   = 0x132bcu;
constexpr uint32_t kGdscCfgOff           = 0x04u;
constexpr uint32_t kGdscSwCollapse       = 1u << 0;
constexpr uint32_t kGdscHwControl        = 1u << 1;
constexpr uint32_t kGdscSwOverride       = 1u << 2;
constexpr uint32_t kGdscRetainFfEnable   = 1u << 11;
constexpr uint32_t kGdscWaitMask         = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscPwrUpComplete    = 1u << 16;
constexpr uint32_t kGdscPwrDnComplete    = 1u << 15;

/* CAMCC RCGs */
constexpr uint32_t kCamCcFastAhbRcg      = 0x10018u;
constexpr uint32_t kCamCcSlowAhbRcg      = 0x10034u;
constexpr uint32_t kCamCcCphyRxRcg       = 0x1104cu;
constexpr uint32_t kCamCcIfeLiteRcg      = 0x13000u;
constexpr uint32_t kCamCcIfeLiteCsidRcg  = 0x13028u;
constexpr uint32_t kCamCcIcpRcg          = 0x131a4u; /* 400 MHz = PLL0_OUT_ODD(400) / 1 (src=3, hid=1) */
constexpr uint32_t kCamCcCci0Rcg         = 0x131ccu;
constexpr uint32_t kCamCcCci1Rcg         = 0x131e8u;
constexpr uint32_t kCamCcCamnocAxiRtRcg  = 0x1325cu;
constexpr uint32_t kCamCcXoRcg           = 0x132d4u;
constexpr uint32_t kCamCcMclk0Rcg        = 0x15000u; /* Wide  */
constexpr uint32_t kCamCcMclk1Rcg        = 0x1501cu; /* Ultra */
constexpr uint32_t kCamCcMclk3Rcg        = 0x15054u; /* Tele  */
constexpr uint32_t kCamCcMclk4Rcg        = 0x15070u; /* Front */
constexpr uint32_t kCamCcCsi1PhyTimerRcg = 0x15104u; /* Tele  PHY1 */
constexpr uint32_t kCamCcCsi2PhyTimerRcg = 0x15124u; /* Ultra PHY2 */
constexpr uint32_t kCamCcCsi4PhyTimerRcg = 0x15164u; /* Front PHY4 */
constexpr uint32_t kCamCcCsi5PhyTimerRcg = 0x15184u; /* Wide  PHY5 */

/* CAMCC CBCRs */
constexpr uint32_t kCamCcIfeLiteCbcr     = 0x13018u;
constexpr uint32_t kCamCcCpasIfeLiteCbcr = 0x13024u;
constexpr uint32_t kCamCcIfeLiteCsidCbcr = 0x13040u;
constexpr uint32_t kCamCcIfeLiteCphyCbcr = 0x1304cu;
constexpr uint32_t kCamCcIfeLiteAhbCbcr  = 0x13050u;
constexpr uint32_t kCamCcIcpCbcr         = 0x131bcu; /* Required for SM8650 CPAS Q-channel handshake */
constexpr uint32_t kCamCcIcpAhbCbcr      = 0x131c8u;
constexpr uint32_t kCamCcCci0Cbcr        = 0x131e4u;
constexpr uint32_t kCamCcCci1Cbcr        = 0x13200u;
constexpr uint32_t kCamCcCpasAhbCbcr     = 0x13220u;
constexpr uint32_t kCamCcCpasFastAhbCbcr = 0x1322cu;
constexpr uint32_t kCamCcCamnocAxiRtCbcr = 0x13274u;
constexpr uint32_t kCamCcCamnocAxiNrtCbcr= 0x13284u;
constexpr uint32_t kCamCcCamnocDcdXoCbcr = 0x13290u;
constexpr uint32_t kCamCcCamnocXoCbcr    = 0x13294u;
constexpr uint32_t kCamCcQdssDebugXoCbcr = 0x132b8u;
constexpr uint32_t kCamCcCoreAhbCbcr     = 0x132d0u;
constexpr uint32_t kCamCcTitanShiftCbcr  = 0x1330cu;
constexpr uint32_t kCamCcMclk0Cbcr       = 0x15018u;
constexpr uint32_t kCamCcMclk1Cbcr       = 0x15034u;
constexpr uint32_t kCamCcMclk3Cbcr       = 0x1506cu;
constexpr uint32_t kCamCcMclk4Cbcr       = 0x15088u;
constexpr uint32_t kCamCcCsidCsiphyRxCbcr= 0x15100u;
constexpr uint32_t kCamCcCsi1PhyTimerCbcr= 0x1511cu;
constexpr uint32_t kCamCcCsiphy1Cbcr     = 0x15120u;
constexpr uint32_t kCamCcCsi2PhyTimerCbcr= 0x1513cu;
constexpr uint32_t kCamCcCsiphy2Cbcr     = 0x15140u;
constexpr uint32_t kCamCcCsi4PhyTimerCbcr= 0x1517cu;
constexpr uint32_t kCamCcCsiphy4Cbcr     = 0x15180u;
constexpr uint32_t kCamCcCsi5PhyTimerCbcr= 0x1519cu;
constexpr uint32_t kCamCcCsiphy5Cbcr     = 0x151a0u;

/* RCG2 / CBCR common bits */
constexpr uint32_t kRcgCmdUpdate         = 1u << 0;
constexpr uint32_t kRcgCmdRootEn         = 1u << 1;
constexpr uint32_t kRcgCmdRootOff        = 1u << 31;
constexpr uint32_t kRcgCfgOff            = 0x04u;
constexpr uint32_t kRcgCfgSrcShift       = 8u;
constexpr uint32_t kRcgCfgMask           = 0x1fu | (7u << 8) | (3u << 12) | (1u << 20);
constexpr uint32_t kCbcrEnable           = 1u << 0;
constexpr uint32_t kCbcrHwcg             = 1u << 1;
constexpr uint32_t kCbcrAres             = 1u << 2;
constexpr uint32_t kCbcrClkOff           = 1u << 31;

/* ---- TLMM GPIOs (Xiaomi 14 houji.dtb + pinctrl-sm8650) ---- */
constexpr uint32_t kTlmmEgpioPresent     = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable      = 1u << 12; /* 1 = APPS owns pin */
constexpr uint32_t kTlmmOutEnable        = 1u << 9;
constexpr uint32_t kTlmmOutHigh          = 1u << 1;
constexpr uint32_t kTlmmInBit            = 1u << 0;

constexpr unsigned kGpioFrontSda         = 4u;   /* Open-drain GPIO I2C (eGPIO->APPS) */
constexpr unsigned kGpioFrontScl         = 5u;   /* Open-drain GPIO I2C (eGPIO->APPS) */
constexpr unsigned kGpioFrontReset       = 7u;   /* func=0, eGPIO->APPS */
constexpr unsigned kGpioMclk0Wide        = 100u; /* func=1 */
constexpr unsigned kGpioMclk1Ultra       = 101u; /* func=1 */
constexpr unsigned kGpioMclk3Tele        = 103u; /* func=1 */
constexpr unsigned kGpioMclk4Front       = 104u; /* func=1 */
constexpr unsigned kGpioWideReset        = 108u; /* func=0 */
constexpr unsigned kGpioUltraReset       = 109u; /* func=0 */
constexpr unsigned kGpioTeleReset        = 110u; /* func=0 */
constexpr unsigned kGpioCci0M0Sda        = 113u; /* func=1 */
constexpr unsigned kGpioCci0M0Scl        = 114u; /* func=1 */
constexpr unsigned kGpioCci0M1Sda        = 115u; /* func=1 */
constexpr unsigned kGpioCci0M1Scl        = 116u; /* func=1 */
constexpr unsigned kGpioCci1M0Sda        = 117u; /* func=1 */
constexpr unsigned kGpioCci1M0Scl        = 118u; /* func=1 */
constexpr unsigned kGpioTeleAvddEn       = 125u; /* func=0, active-high 2.8V LDO EN */
constexpr unsigned kGpioUltraAvddEn      = 126u; /* func=0, active-high 2.8V LDO EN */
constexpr unsigned kGpioWideAvddEn       = 127u; /* func=0, active-high 2.8V LDO EN */

/* ---- Qualcomm CCI Register Offsets (SM8650 / v2) ---- */
constexpr uint32_t kCciHwVersion         = 0x000u;
constexpr uint32_t kCciResetCmd          = 0x004u;
constexpr uint32_t kCciResetCmdMask      = 0x0f73f3f7u;
constexpr uint32_t kCciResetCmdM0Mask    = 0x000003f1u;
constexpr uint32_t kCciResetCmdM1Mask    = 0x0003f001u;
constexpr uint32_t kCciQueueStart        = 0x008u;
constexpr uint32_t kCciHaltReq           = 0x034u;
constexpr uint32_t kCciHaltReqM0         = 1u << 0;
constexpr uint32_t kCciHaltReqM1         = 1u << 1;

static inline uint32_t cciSclCtl(unsigned m)       { return 0x100u + 0x100u * m; }
static inline uint32_t cciSdaCtl0(unsigned m)      { return 0x104u + 0x100u * m; }
static inline uint32_t cciSdaCtl1(unsigned m)      { return 0x108u + 0x100u * m; }
static inline uint32_t cciSdaCtl2(unsigned m)      { return 0x10cu + 0x100u * m; }
static inline uint32_t cciMiscCtl(unsigned m)      { return 0x110u + 0x100u * m; }
static inline uint32_t cciReadData(unsigned m)     { return 0x118u + 0x100u * m; }
static inline uint32_t cciReadBufLevel(unsigned m) { return 0x11cu + 0x100u * m; }
static inline uint32_t cciExecWordCnt(unsigned m, unsigned q) { return 0x300u + 0x200u * m + 0x100u * q; }
static inline uint32_t cciCurWordCnt(unsigned m, unsigned q)  { return 0x304u + 0x200u * m + 0x100u * q; }
static inline uint32_t cciLoadData(unsigned m, unsigned q)    { return 0x310u + 0x200u * m + 0x100u * q; }

constexpr uint32_t kCciMiscSclStretchEn  = 1u << 8;

constexpr uint32_t kCciIrqGlobalClear    = 0xc00u;
constexpr uint32_t kCciIrqMask0          = 0xc04u;
constexpr uint32_t kCciIrqClear0         = 0xc08u;
constexpr uint32_t kCciIrqStatus0        = 0xc0cu;

constexpr uint32_t kCciIrqM0RdDone       = 1u << 0;
constexpr uint32_t kCciIrqM0Q0Report     = 1u << 4;
constexpr uint32_t kCciIrqM0Q1Report     = 1u << 8;
constexpr uint32_t kCciIrqM1RdDone       = 1u << 12;
constexpr uint32_t kCciIrqM1Q0Report     = 1u << 16;
constexpr uint32_t kCciIrqM1Q1Report     = 1u << 20;
constexpr uint32_t kCciIrqRstDoneAck     = 1u << 24;
constexpr uint32_t kCciIrqM0HaltAck      = 1u << 25;
constexpr uint32_t kCciIrqM1HaltAck      = 1u << 26;
constexpr uint32_t kCciIrqM0ErrMask      = 0x18000ee6u;
constexpr uint32_t kCciIrqM1ErrMask      = 0x60ee6000u;

constexpr uint32_t kCciCmdSetParam       = 1u;
constexpr uint32_t kCciCmdReport         = 8u;
constexpr uint32_t kCciCmdWrite          = 9u;
constexpr uint32_t kCciCmdRead           = 10u;
constexpr uint32_t kCciCmdWriteNoStop    = 11u;
constexpr uint32_t kCciCmdReportIrqEn    = 1u << 8;

/* ---- TPG13 v1.4.0 Registers (base 0x0acf6000, verified against SM8650 cam_tpg104_reg) ---- */
constexpr uint32_t kTpgHwVersion         = 0x000u;
constexpr uint32_t kTpgHwStatus          = 0x004u;
constexpr uint32_t kTpgVc0GainCfg        = 0x060u;
constexpr uint32_t kTpgCtrl              = 0x064u;
constexpr uint32_t kTpgVc0Cfg0           = 0x068u;
constexpr uint32_t kTpgVc0LfsrSeed       = 0x06cu;
constexpr uint32_t kTpgVc0HbiCfg         = 0x070u;
constexpr uint32_t kTpgVc0VbiCfg         = 0x074u;
constexpr uint32_t kTpgVc0ColorBarsCfg   = 0x078u;
constexpr uint32_t kTpgVc0Dt0Cfg0        = 0x07cu;
constexpr uint32_t kTpgVc0Dt0Cfg1        = 0x080u;
constexpr uint32_t kTpgVc0Dt0Cfg2        = 0x084u;
constexpr uint32_t kTpgVc0Throttle       = 0x0acu;
constexpr uint32_t kTpgTopIrqStatus      = 0x1e0u;
constexpr uint32_t kTpgTopIrqMask        = 0x1e4u;
constexpr uint32_t kTpgTopIrqClear       = 0x1e8u;
constexpr uint32_t kTpgIrqCmd            = 0x1f0u;
constexpr uint32_t kTpgCtrlCmd           = 0x1f4u;
constexpr uint32_t kTpgCmdHwReset        = 1u << 0;
constexpr uint32_t kTpgCmdTestEn         = 1u << 4;

/* ---- CSID-Lite0 v880 Registers (base 0x0accb000 + 0x0000) ---- */
constexpr uint32_t kCsidHwVersion        = 0x000u;
constexpr uint32_t kCsidRstCfg           = 0x00cu;
constexpr uint32_t kCsidRstCmd           = 0x010u;
constexpr uint32_t kCsidIrqCmd           = 0x014u;
constexpr uint32_t kCsidRupAupCmd        = 0x018u;
constexpr uint32_t kCsidTopIrqStatus     = 0x07cu;
constexpr uint32_t kCsidTopIrqMask       = 0x080u;
constexpr uint32_t kCsidTopIrqClear      = 0x084u;
constexpr uint32_t kCsidBufDoneIrqStatus = 0x08cu;
constexpr uint32_t kCsidBufDoneIrqMask   = 0x090u;
constexpr uint32_t kCsidBufDoneIrqClear  = 0x094u;
constexpr uint32_t kCsidRxIrqStatus      = 0x09cu;
constexpr uint32_t kCsidRxIrqMask        = 0x0a0u;
constexpr uint32_t kCsidRxIrqClear       = 0x0a4u;
constexpr uint32_t kCsidRdi0IrqStatus    = 0x0ecu;
constexpr uint32_t kCsidRdi0IrqMask      = 0x0f0u;
constexpr uint32_t kCsidRdi0IrqClear     = 0x0f4u;
constexpr uint32_t kCsidRxCfg0           = 0x200u;
constexpr uint32_t kCsidRxCfg1           = 0x204u;
constexpr uint32_t kCsidRxShortPkt0      = 0x218u;
constexpr uint32_t kCsidRxLongPkt0       = 0x220u;
constexpr uint32_t kCsidRxTotalPkts      = 0x240u;
constexpr uint32_t kCsidRxStatsEcc       = 0x244u;
constexpr uint32_t kCsidRxTotalCrcErr    = 0x248u;
constexpr uint32_t kCsidRdi0Cfg0         = 0x500u;
constexpr uint32_t kCsidRdi0Ctrl         = 0x504u;
constexpr uint32_t kCsidRdi0FrmDropPat   = 0x508u;
constexpr uint32_t kCsidRdi0MultiVcdt    = 0x50cu;
constexpr uint32_t kCsidRdi0Cfg1         = 0x510u;
constexpr uint32_t kCsidRdi0ErrRecCfg0   = 0x514u;
constexpr uint32_t kCsidRdi0BytesPing    = 0x520u;
constexpr uint32_t kCsidRdi0BytesPong    = 0x524u;
constexpr uint32_t kCsidRdi0DbgCamif1    = 0x538u;
constexpr uint32_t kCsidRdi0DbgCamif0    = 0x53cu;
constexpr uint32_t kCsidRdi0PixDropPat   = 0x558u;
constexpr uint32_t kCsidRdi0LineDropPat  = 0x560u;
constexpr uint32_t kCsidRdi0DropPat2     = 0x568u;
constexpr uint32_t kCsidRdi0DropPer2     = 0x570u;

constexpr uint32_t kCsidTopRstDone       = 1u << 0;
constexpr uint32_t kCsidTopRxIrq         = 1u << 2;
constexpr uint32_t kCsidTopRdi0Irq       = 1u << 8;
constexpr uint32_t kCsidTopBufDone       = 1u << 13;
constexpr uint32_t kCsidBufDoneRdi0      = 1u << 1;
constexpr uint32_t kCsidRupRdi0          = 1u << 4;
constexpr uint32_t kCsidAupRdi0          = 1u << 20;
constexpr uint32_t kCsidRdi0Eof          = 1u << 3;
constexpr uint32_t kCsidRdi0Sof          = 1u << 4;
constexpr uint32_t kCsidRdi0RupDone      = 1u << 23;

/* ---- CPAS_TOP (0x0ac13000) Q-Channel & CAMNOC (0x0ac19000) QoS (SM8650 v880) ---- */
constexpr uint32_t kCpasHwVersion        = 0x000u;
constexpr uint32_t kCpasQchannelCtrl     = 0x05cu; /* BIT(0): force CAMNOC Q-channel ON */
constexpr uint32_t kCpasQchannelStatus   = 0x060u; /* BIT(0)=QACTIVE/ON, BIT(1)=QDENY */

constexpr uint32_t kCamNocRt0Urgency     = 0x9038u;
constexpr uint32_t kCamNocRt1Base        = 0x9230u; /* IFE_UBWC */
constexpr uint32_t kCamNocRt2Base        = 0x9430u; /* IFE_STATS */
constexpr uint32_t kCamNocRt3Base        = 0x9630u; /* IFE_PDAF_LINEAR_IFELITE */
constexpr uint32_t kCamNocRt4Base        = 0x9830u; /* IFE_RDI_SFE */
constexpr uint32_t kCamNocPrioLowOff     = 0x00u;
constexpr uint32_t kCamNocPrioHighOff    = 0x04u;
constexpr uint32_t kCamNocUrgencyOff     = 0x08u;
constexpr uint32_t kCamNocDangerLutOff   = 0x10u;
constexpr uint32_t kCamNocSafeLutOff     = 0x18u;

/* ---- VFE-Lite0 v880 Top (+0x1000) & Bus Ver3 (+0x1200 / WM0 +0x1400) ---- */
constexpr uint32_t kVfeTopHwVersion      = 0x1000u;
constexpr uint32_t kVfeTopGlobalReset    = 0x1004u;
constexpr uint32_t kVfeTopIrqCmd         = 0x1018u;
constexpr uint32_t kVfeTopIrqStatus0     = 0x101cu;
constexpr uint32_t kVfeTopIrqMask0       = 0x1024u;
constexpr uint32_t kVfeTopIrqClear0      = 0x102cu;
constexpr uint32_t kVfeTopDbg0           = 0x105cu;
constexpr uint32_t kVfeTopDbg1           = 0x1060u;
constexpr uint32_t kVfeTopDbg2           = 0x1064u;
constexpr uint32_t kVfeTopDbg3           = 0x1068u;
constexpr uint32_t kVfeTopDbg4           = 0x106cu;

constexpr uint32_t kVfeBusHwVersion      = 0x1200u;
constexpr uint32_t kVfeBusCgcOverride    = 0x1208u;
constexpr uint32_t kVfeBusIrqMask0       = 0x1218u;
constexpr uint32_t kVfeBusIrqClear0      = 0x1220u;
constexpr uint32_t kVfeBusIrqStatus0     = 0x1228u;
constexpr uint32_t kVfeBusIrqCmd         = 0x1230u;
constexpr uint32_t kVfeBusCompGrp0       = 0x1234u;
constexpr uint32_t kVfeBusImgSizeViol    = 0x12f0u;
constexpr uint32_t kVfeBusCcifViol       = 0x12f4u;
constexpr uint32_t kVfeBusTestBusCtrl    = 0x1394u;

constexpr uint32_t kVfeBusWm0Cfg         = 0x1400u;
constexpr uint32_t kVfeBusWm0ImageAddr   = 0x1404u; /* 256B-aligned PA >> 8 */
constexpr uint32_t kVfeBusWm0FrameIncr   = 0x1408u; /* frame_bytes >> 8 */
constexpr uint32_t kVfeBusWm0ImageCfg0   = 0x140cu;
constexpr uint32_t kVfeBusWm0ImageCfg2   = 0x1414u;
constexpr uint32_t kVfeBusWm0PackerCfg   = 0x1418u;
constexpr uint32_t kVfeBusWm0IrqSubPer   = 0x1430u;
constexpr uint32_t kVfeBusWm0IrqSubPat   = 0x1434u;
constexpr uint32_t kVfeBusWm0MmuPrefCfg  = 0x1460u;
constexpr uint32_t kVfeBusWm0MmuPrefMax  = 0x1464u;
constexpr uint32_t kVfeBusWm0BurstLimit  = 0x1468u;
constexpr uint32_t kVfeBusWm0AddrOffset  = 0x1470u; /* PA & 0xff */
constexpr uint32_t kVfeBusWm0ConsumedAddr= 0x1478u; /* verified cam_vfe_bus_ver3_print_wm_info +0x60 */
constexpr uint32_t kVfeBusWm0LastFrame   = 0x147cu; /* +0x64 */
constexpr uint32_t kVfeBusWm0FifoCnt     = 0x1480u; /* +0x68 */
constexpr uint32_t kVfeBusWm0CurrAddr    = 0x1484u; /* +0x6c */
constexpr uint32_t kVfeBusWm0DbgCfg      = 0x1488u; /* +0x70 = 0xb00 */
constexpr uint32_t kVfeBusWm0Dbg0        = 0x148cu; /* +0x74 */
constexpr uint32_t kVfeBusWm0Dbg1        = 0x1490u; /* +0x78 */
constexpr uint32_t kVfeWmCfgEn           = 1u << 0;
constexpr uint32_t kVfeWmCfgFrameMode    = 1u << 16;

/* ---- SM8650 CSIPHY v2.2.0 / v2.2.0-n3 Common & Status Registers ---- */
constexpr uint32_t kCsiphyCmnCtrl0       = 0x1000u; /* 0x01=reset, 0x02=2PH D-PHY run, 0x0e=3PH C-PHY run (+3048us) */
constexpr uint32_t kCsiphyCmnCtrl5       = 0x1014u; /* LANE_EN: 0xd5=4L D-PHY, 0x2a=3T C-PHY */
constexpr uint32_t kCsiphyCmnCtrl6       = 0x1018u; /* 0x02=SHOW_REV_ID, 0x01=normal, 0x00=stop */
constexpr uint32_t kCsiphyCmnCtrl7       = 0x101cu;
constexpr uint32_t kCsiphyCmnCtrl33      = 0x1084u;
constexpr uint32_t kCsiphyCmnCtrl35      = 0x108cu;
constexpr uint32_t kCsiphyCmnStatus12    = 0x10e0u; /* 4-byte HW_VERSION across +0..+12 */
constexpr uint32_t kCsiphyRefgenStatus   = 0x1184u; /* BIT(7)=REFGEN ready */
constexpr uint32_t kCsiphy2phStatus      = 0x0340u;
constexpr uint32_t kCsiphy3phTrio0Status = 0x0358u;
constexpr uint32_t kCsiphy3phTrio1Status = 0x0758u;
constexpr uint32_t kCsiphy3phTrio2Status = 0x0b58u;

/* CSIPHY register param_type flags (SM8650 cam_csiphy v2.2.0) */
constexpr uint16_t kCsiphyParamNormal    = 0x0001u;
constexpr uint16_t kCsiphyParamSettleLo  = 0x0004u;
constexpr uint16_t kCsiphyParamSettleHi  = 0x0008u;
constexpr uint16_t kCsiphyParamSkew      = 0x0040u;
constexpr uint16_t kCsiphyParamSkipMask  = 0x2400u; /* 0x400 / 0x2000 aux params */

/* Logical camera indices matching Xiaomi 14 DTB cell-index */
enum CamId : unsigned {
    kCamWide  = 0u, /* cam-sensor0: OVX9000, CCI0 M1, CSIPHY5 C-PHY */
    kCamFront = 1u, /* cam-sensor1: OV32B40, GPIO4/5 I2C, CSIPHY4 D-PHY */
    kCamUltra = 2u, /* cam-sensor2: S5KJN1,  CCI1 M0, CSIPHY2 D-PHY */
    kCamTele  = 3u, /* cam-sensor3: S5KJN1,  CCI0 M0, CSIPHY1 D-PHY */
    kCamCount = 4u,
};

enum CamBusId : unsigned {
    kBusCci0M0  = 0u,
    kBusCci0M1  = 1u,
    kBusCci1M0  = 2u,
    kBusFrontSw = 3u, /* Open-drain TLMM GPIO4(SDA)/GPIO5(SCL) */
};

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_REGS_H */
