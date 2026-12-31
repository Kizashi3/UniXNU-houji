/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room SM8650 polled Qualcomm CCI0/CCI1 master + Front GPIO4/5 open-drain I2C transport. */
#include "HoujiCameraCci.h"
#include "HoujiCameraTables.h"

#include <IOKit/IOLib.h>
#include <string.h>

namespace HoujiCam {

namespace {
struct CciTiming {
    uint16_t thigh, tlow, tsuSto, tsuSta, thdDat, thdSta, tbuf, trdhld, tsp;
};

/* Verified from houji.dts & mainline i2c-qcom-cci.c for 37.5 MHz CCI source clock */
constexpr CciTiming kTiming400k = { 0x26u, 0x38u, 0x28u, 0x28u, 0x16u, 0x23u, 0x3eu, 0x06u, 0x03u };
constexpr CciTiming kTiming1M   = { 0x10u, 0x16u, 0x11u, 0x12u, 0x10u, 0x0fu, 0x18u, 0x03u, 0x03u };

constexpr unsigned kSwDelayUs   = 2u; /* ~200 kHz open-drain I2C */
} // namespace

void CameraBus::clearCciIrq(unsigned idx, uint32_t mask)
{
    wr32(cci_[idx].va, kCciIrqClear0, mask);
    wr32(cci_[idx].va, kCciIrqGlobalClear, 1u);
}

void CameraBus::programCciTiming(unsigned idx, unsigned master, bool fastPlus)
{
    const CciTiming &t = fastPlus ? kTiming1M : kTiming400k;
    const uintptr_t base = cci_[idx].va;
    wr32(base, cciSclCtl(master),  (static_cast<uint32_t>(t.thigh) << 16) | t.tlow);
    wr32(base, cciSdaCtl0(master), (static_cast<uint32_t>(t.tsuSto) << 16) | t.tsuSta);
    wr32(base, cciSdaCtl1(master), (static_cast<uint32_t>(t.thdDat) << 16) | t.thdSta);
    wr32(base, cciSdaCtl2(master), t.tbuf);
    wr32(base, cciMiscCtl(master), kCciMiscSclStretchEn | (static_cast<uint32_t>(t.trdhld) << 4) | t.tsp);
}

bool CameraBus::waitCciIrq(unsigned idx, uint32_t doneMask, uint32_t errMask, uint32_t *outStatus)
{
    const uintptr_t base = cci_[idx].va;
    for (unsigned i = 0; i < 4000u; ++i) {
        const uint32_t st = rd32(base, kCciIrqStatus0);
        if (st & (doneMask | errMask)) {
            clearCciIrq(idx, st);
            if (outStatus) *outStatus = st;
            return (st & errMask) == 0u;
        }
        IODelay(i < 60u ? 2u : 10u);
    }
    const uint32_t st = rd32(base, kCciIrqStatus0);
    if (st) clearCciIrq(idx, st);
    if (outStatus) *outStatus = st;
    return false;
}

bool CameraBus::resetAndInitCci(unsigned idx, bool fastPlus)
{
    const uintptr_t base = cci_[idx].va;
    cciHwVer_[idx] = rd32(base, kCciHwVersion);

    const uint32_t irqMask =
        kCciIrqM0RdDone | kCciIrqM0Q0Report | kCciIrqM0Q1Report |
        kCciIrqM1RdDone | kCciIrqM1Q0Report | kCciIrqM1Q1Report |
        kCciIrqRstDoneAck | kCciIrqM0HaltAck | kCciIrqM1HaltAck |
        kCciIrqM0ErrMask | kCciIrqM1ErrMask;
    wr32(base, kCciIrqMask0, irqMask);
    clearCciIrq(idx, 0xffffffffu);

    /* Single-write CCI reset (proven on SM8650 CCI0/1 hw=0x10070000 in boot137a) */
    wr32(base, kCciResetCmd, kCciResetCmdMask);
    uint32_t st = 0;
    const bool ok = waitCciIrq(idx, kCciIrqRstDoneAck, 0u, &st);
    if (!ok) {
        IOLog("HOUJI-CAM: CCI%u reset timeout hw=0x%08x st=0x%08x\n", idx, cciHwVer_[idx], st);
        return false;
    }

    programCciTiming(idx, 0u, fastPlus);
    programCciTiming(idx, 1u, fastPlus);
    cciReady_[idx] = true;
    IOLog("HOUJI-CAM: CCI%u ready hw=0x%08x speed=%s\n", idx, cciHwVer_[idx], fastPlus ? "1MHz" : "400kHz");
    return true;
}

void CameraBus::recoverCciMaster(unsigned idx, unsigned master)
{
    const uintptr_t base = cci_[idx].va;
    const uint32_t haltReq = master ? kCciHaltReqM1 : kCciHaltReqM0;
    const uint32_t haltAck = master ? kCciIrqM1HaltAck : kCciIrqM0HaltAck;
    const uint32_t rstMask = master ? kCciResetCmdM1Mask : kCciResetCmdM0Mask;
    uint32_t st = 0;

    wr32(base, kCciHaltReq, haltReq);
    waitCciIrq(idx, haltAck, 0u, &st);
    wr32(base, kCciResetCmd, rstMask);
    waitCciIrq(idx, kCciIrqRstDoneAck, 0u, &st);
    programCciTiming(idx, master, fastPlus_);
}

bool CameraBus::initCci(bool fastPlus)
{
    fastPlus_ = fastPlus;
    if (!cci_[0].va && !mapMmio(kCci0Base, kCciSize, cci_[0])) return false;
    if (!cci_[1].va && !mapMmio(kCci1Base, kCciSize, cci_[1])) return false;
    const bool ok0 = resetAndInitCci(0u, fastPlus);
    const bool ok1 = resetAndInitCci(1u, fastPlus);
    return ok0 && ok1;
}

/* ---- Front Camera Open-Drain TLMM I2C (GPIO4=SDA, GPIO5=SCL) ---- */
void CameraBus::swLine(uintptr_t pinVa, uint32_t hiCfg, uint32_t loCfg, bool high)
{
    if (high) {
        wr32(pinVa, 0u, hiCfg); /* OE=0 (Hi-Z input, pulled high by 1.8V rail) */
    } else {
        wr32(pinVa, 4u, 0u);    /* OUT=0 */
        wr32(pinVa, 0u, loCfg); /* OE=1 (driven low) */
    }
}

bool CameraBus::swLevel(uintptr_t pinVa)
{
    return (rd32(pinVa, 4u) & kTlmmInBit) != 0u;
}

void CameraBus::swStart()
{
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    IODelay(kSwDelayUs);
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, false);
    IODelay(kSwDelayUs);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
    IODelay(kSwDelayUs);
}

void CameraBus::swStop()
{
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, false);
    IODelay(kSwDelayUs);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    IODelay(kSwDelayUs);
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    IODelay(kSwDelayUs);
}

bool CameraBus::swWriteByte(uint8_t byte)
{
    for (int b = 7; b >= 0; --b) {
        swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, ((byte >> b) & 1u) != 0u);
        IODelay(kSwDelayUs);
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
        /* Wait briefly if slave clock-stretches */
        for (unsigned w = 0; w < 50u && !swLevel(swSclVa_); ++w) IODelay(1);
        IODelay(kSwDelayUs);
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
    }
    /* Release SDA and sample ACK (LOW = ACK) */
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    IODelay(kSwDelayUs);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    for (unsigned w = 0; w < 50u && !swLevel(swSclVa_); ++w) IODelay(1);
    IODelay(kSwDelayUs);
    const bool ack = !swLevel(swSdaVa_);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
    IODelay(kSwDelayUs);
    return ack;
}

uint8_t CameraBus::swReadByte(bool sendAck)
{
    uint8_t v = 0;
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    for (int b = 7; b >= 0; --b) {
        IODelay(kSwDelayUs);
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
        for (unsigned w = 0; w < 50u && !swLevel(swSclVa_); ++w) IODelay(1);
        IODelay(kSwDelayUs);
        if (swLevel(swSdaVa_)) v |= static_cast<uint8_t>(1u << b);
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
    }
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, !sendAck); /* ACK=LOW, NACK=HIGH */
    IODelay(kSwDelayUs);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    IODelay(kSwDelayUs);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    IODelay(kSwDelayUs);
    return v;
}

void CameraBus::swUnwedge()
{
    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    for (unsigned i = 0; i < 9u; ++i) {
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, false);
        IODelay(kSwDelayUs);
        swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
        IODelay(kSwDelayUs);
        if (swLevel(swSdaVa_)) break;
    }
    swStop();
}

bool CameraBus::initFrontSwI2c(CameraPower &pwr)
{
    swSdaVa_ = pwr.mapPin(kGpioFrontSda);
    swSclVa_ = pwr.mapPin(kGpioFrontScl);
    if (!swSdaVa_ || !swSclVa_) return false;

    const uint32_t oldSda = rd32(swSdaVa_, 0u);
    const uint32_t oldScl = rd32(swSclVa_, 0u);
    const uint32_t egpioSda = (oldSda & kTlmmEgpioPresent) ? (kTlmmEgpioPresent | kTlmmEgpioEnable) : 0u;
    const uint32_t egpioScl = (oldScl & kTlmmEgpioPresent) ? (kTlmmEgpioPresent | kTlmmEgpioEnable) : 0u;

    /* func=0 (GPIO), 2mA drive (0), pull-up (3) when Hi-Z input, OE=1 + OUT=0 when driving low */
    swSdaHiCfg_ = egpioSda | 3u;
    swSdaLoCfg_ = egpioSda | kTlmmOutEnable;
    swSclHiCfg_ = egpioScl | 3u;
    swSclLoCfg_ = egpioScl | kTlmmOutEnable;

    swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    IODelay(20);

    bool sdaHi = swLevel(swSdaVa_);
    bool sclHi = swLevel(swSclVa_);
    if (!sdaHi || !sclHi) {
        swUnwedge();
        sdaHi = swLevel(swSdaVa_);
        sclHi = swLevel(swSclVa_);
    }
    swReady_ = sdaHi && sclHi;
    IOLog("HOUJI-CAM: Front SW-I2C(GPIO4/5) cfg=0x%x/0x%x idle=(sda=%d scl=%d) ready=%d\n",
          rd32(swSdaVa_, 0u), rd32(swSclVa_, 0u), sdaHi ? 1 : 0, sclHi ? 1 : 0, swReady_ ? 1 : 0);
    return swReady_;
}

void CameraBus::releaseFrontSwI2c()
{
    if (swSdaVa_) swLine(swSdaVa_, swSdaHiCfg_, swSdaLoCfg_, true);
    if (swSclVa_) swLine(swSclVa_, swSclHiCfg_, swSclLoCfg_, true);
    swReady_ = false;
}

bool CameraBus::swReadRaw(uint8_t addr7, const uint8_t *regBuf, unsigned regBytes, uint8_t *out, unsigned len)
{
    if (!swReady_ || !out || !len) return false;
    swStart();
    if (!swWriteByte(static_cast<uint8_t>((addr7 << 1) | 0u))) {
        swStop();
        if (errLogged_ < 16u) { errLogged_++; IOLog("HOUJI-CAM: Front SW-I2C NACK addrW=0x%02x\n", addr7); }
        return false;
    }
    for (unsigned i = 0; i < regBytes; ++i) {
        if (!swWriteByte(regBuf[i])) {
            swStop();
            if (errLogged_ < 16u) { errLogged_++; IOLog("HOUJI-CAM: Front SW-I2C NACK reg[%u] addr=0x%02x\n", i, addr7); }
            return false;
        }
    }
    /* Repeated START for read */
    swStart();
    if (!swWriteByte(static_cast<uint8_t>((addr7 << 1) | 1u))) {
        swStop();
        if (errLogged_ < 16u) { errLogged_++; IOLog("HOUJI-CAM: Front SW-I2C NACK addrR=0x%02x\n", addr7); }
        return false;
    }
    for (unsigned i = 0; i < len; ++i) {
        out[i] = swReadByte(i + 1u < len);
    }
    swStop();
    return true;
}

bool CameraBus::swWriteRaw(uint8_t addr7, const uint8_t *payload, unsigned len)
{
    if (!swReady_ || !payload || !len) return false;
    swStart();
    if (!swWriteByte(static_cast<uint8_t>((addr7 << 1) | 0u))) {
        swStop();
        return false;
    }
    for (unsigned i = 0; i < len; ++i) {
        if (!swWriteByte(payload[i])) {
            swStop();
            return false;
        }
    }
    swStop();
    return true;
}

void CameraBus::shutdown()
{
    releaseFrontSwI2c();
    unmapMmio(cci_[0]);
    unmapMmio(cci_[1]);
    cciReady_[0] = cciReady_[1] = false;
}

bool CameraBus::cciReadRaw(unsigned idx, unsigned master, uint8_t addr7,
                           const uint8_t *regBuf, unsigned regBytes, uint8_t *out, unsigned len)
{
    if (idx >= 2u || master >= 2u || !cciReady_[idx] || !len || len > 12u || regBytes > 4u) return false;
    const uintptr_t base = cci_[idx].va;
    const unsigned q = 1u;
    const uint32_t doneMask = master ? kCciIrqM1RdDone : kCciIrqM0RdDone;
    const uint32_t errMask  = master ? kCciIrqM1ErrMask : kCciIrqM0ErrMask;

    if (rd32(base, cciCurWordCnt(master, q)) != 0u) {
        recoverCciMaster(idx, master);
    }

    const uint32_t stale = rd32(base, kCciIrqStatus0) & (doneMask | errMask);
    if (stale) clearCciIrq(idx, stale);

    wr32(base, cciLoadData(master, q), kCciCmdSetParam | (static_cast<uint32_t>(addr7 & 0x7fu) << 4));

    if (regBytes > 0u) {
        uint8_t load[8] = {};
        load[0] = static_cast<uint8_t>(kCciCmdWriteNoStop | ((regBytes & 0xfu) << 4));
        for (unsigned i = 0; i < regBytes; ++i) load[1u + i] = regBuf[i];
        const unsigned total = 1u + regBytes;
        for (unsigned j = 0; j < total; j += 4u) {
            const uint32_t w = static_cast<uint32_t>(load[j]) |
                               (static_cast<uint32_t>(load[j + 1u]) << 8) |
                               (static_cast<uint32_t>(load[j + 2u]) << 16) |
                               (static_cast<uint32_t>(load[j + 3u]) << 24);
            wr32(base, cciLoadData(master, q), w);
        }
    }

    wr32(base, cciLoadData(master, q), kCciCmdRead | (len << 4));

    const uint32_t words = rd32(base, cciCurWordCnt(master, q));
    wr32(base, cciExecWordCnt(master, q), words);
    wr32(base, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    if (!waitCciIrq(idx, doneMask, errMask, &st)) {
        if (errLogged_ < 16u) {
            errLogged_++;
            IOLog("HOUJI-CAM: CCI%u M%u read fail addr=0x%02x st=0x%08x\n", idx, master, addr7, st);
        }
        recoverCciMaster(idx, master);
        return false;
    }

    uint32_t wordsRead = rd32(base, cciReadBufLevel(master));
    const uint32_t wordsExp = len / 4u + 1u;
    if (wordsRead < wordsExp) {
        recoverCciMaster(idx, master);
        return false;
    }

    unsigned outIdx = 0;
    bool first = true;
    while (wordsRead-- > 0u) {
        const uint32_t w = rd32(base, cciReadData(master));
        for (unsigned b = 0; b < 4u && outIdx < len; ++b) {
            if (first) { first = false; continue; }
            out[outIdx++] = static_cast<uint8_t>((w >> (b * 8u)) & 0xffu);
        }
    }
    return outIdx == len;
}

bool CameraBus::cciWriteRaw(unsigned idx, unsigned master, uint8_t addr7,
                            const uint8_t *payload, unsigned len)
{
    if (idx >= 2u || master >= 2u || !cciReady_[idx] || !len || len > 11u) return false;
    const uintptr_t base = cci_[idx].va;
    const unsigned q = 0u;
    const uint32_t doneMask = master ? kCciIrqM1Q0Report : kCciIrqM0Q0Report;
    const uint32_t errMask  = master ? kCciIrqM1ErrMask : kCciIrqM0ErrMask;

    if (rd32(base, cciCurWordCnt(master, q)) != 0u) {
        recoverCciMaster(idx, master);
    }

    const uint32_t stale = rd32(base, kCciIrqStatus0) & (doneMask | errMask);
    if (stale) clearCciIrq(idx, stale);

    wr32(base, cciLoadData(master, q), kCciCmdSetParam | (static_cast<uint32_t>(addr7 & 0x7fu) << 4));

    uint8_t load[16] = {};
    load[0] = static_cast<uint8_t>(kCciCmdWrite | ((len & 0xfu) << 4));
    for (unsigned i = 0; i < len; ++i) load[1u + i] = payload[i];
    const unsigned total = 1u + len;
    for (unsigned j = 0; j < total; j += 4u) {
        const uint32_t w = static_cast<uint32_t>(load[j]) |
                           (static_cast<uint32_t>(load[j + 1u]) << 8) |
                           (static_cast<uint32_t>(load[j + 2u]) << 16) |
                           (static_cast<uint32_t>(load[j + 3u]) << 24);
        wr32(base, cciLoadData(master, q), w);
    }

    wr32(base, cciLoadData(master, q), kCciCmdReport | kCciCmdReportIrqEn);

    const uint32_t words = rd32(base, cciCurWordCnt(master, q));
    wr32(base, cciExecWordCnt(master, q), words);
    wr32(base, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    if (!waitCciIrq(idx, doneMask, errMask, &st)) {
        if (errLogged_ < 16u) {
            errLogged_++;
            IOLog("HOUJI-CAM: CCI%u M%u write fail addr=0x%02x st=0x%08x\n", idx, master, addr7, st);
        }
        recoverCciMaster(idx, master);
        return false;
    }
    return true;
}

bool CameraBus::readReg(CamBusId bus, uint8_t addr7, uint16_t reg, unsigned regBytes, uint8_t *out, unsigned len)
{
    if (!out || !len || (regBytes != 1u && regBytes != 2u)) return false;
    uint8_t regBuf[2];
    if (regBytes == 1u) {
        regBuf[0] = static_cast<uint8_t>(reg & 0xffu);
    } else {
        regBuf[0] = static_cast<uint8_t>((reg >> 8) & 0xffu);
        regBuf[1] = static_cast<uint8_t>(reg & 0xffu);
    }

    switch (bus) {
    case kBusCci0M0:  return cciReadRaw(0u, 0u, addr7, regBuf, regBytes, out, len);
    case kBusCci0M1:  return cciReadRaw(0u, 1u, addr7, regBuf, regBytes, out, len);
    case kBusCci1M0:  return cciReadRaw(1u, 0u, addr7, regBuf, regBytes, out, len);
    case kBusFrontSw: return swReadRaw(addr7, regBuf, regBytes, out, len);
    default: return false;
    }
}

bool CameraBus::writeReg(CamBusId bus, uint8_t addr7, uint16_t reg, unsigned regBytes, const uint8_t *data, unsigned len)
{
    if ((regBytes != 1u && regBytes != 2u) || regBytes + len > 11u) return false;
    uint8_t buf[12];
    if (regBytes == 1u) {
        buf[0] = static_cast<uint8_t>(reg & 0xffu);
    } else {
        buf[0] = static_cast<uint8_t>((reg >> 8) & 0xffu);
        buf[1] = static_cast<uint8_t>(reg & 0xffu);
    }
    for (unsigned i = 0; i < len; ++i) buf[regBytes + i] = data[i];

    switch (bus) {
    case kBusCci0M0:  return cciWriteRaw(0u, 0u, addr7, buf, regBytes + len);
    case kBusCci0M1:  return cciWriteRaw(0u, 1u, addr7, buf, regBytes + len);
    case kBusCci1M0:  return cciWriteRaw(1u, 0u, addr7, buf, regBytes + len);
    case kBusFrontSw: return swWriteRaw(addr7, buf, regBytes + len);
    default: return false;
    }
}

#ifdef HOUJI_CAM_ENABLE_TELE_OIS
bool CameraBus::cciFlushQ0(unsigned idx, unsigned master, uint8_t addr7, uint16_t curReg, unsigned off)
{
    const uintptr_t base = cci_[idx].va;
    const uint32_t doneMask = master ? kCciIrqM1Q0Report : kCciIrqM0Q0Report;
    const uint32_t errMask  = master ? kCciIrqM1ErrMask : kCciIrqM0ErrMask;
    wr32(base, cciLoadData(master, 0u), kCciCmdReport | kCciCmdReportIrqEn);
    wr32(base, cciExecWordCnt(master, 0u), rd32(base, cciCurWordCnt(master, 0u)));
    wr32(base, kCciQueueStart, 1u << (master * 2u));
    uint32_t st = 0;
    if (!waitCciIrq(idx, doneMask, errMask, &st)) {
        if (errLogged_ < 16u) {
            errLogged_++;
            IOLog("HOUJI-CAM: CCI%u M%u burst write fail addr=0x%02x reg=0x%04x off=%u st=0x%08x\n",
                  idx, master, addr7, curReg, off, st);
        }
        recoverCciMaster(idx, master);
        return false;
    }
    return true;
}

bool CameraBus::cciWriteBurst16(unsigned idx, unsigned master, uint8_t addr7,
                                uint16_t reg, const uint8_t *data, unsigned len, bool addrInc)
{
    if (idx >= 2u || master >= 2u || !cciReady_[idx] || !data || !len) return false;
    const uintptr_t base = cci_[idx].va;
    const unsigned q = 0u;
    const uint32_t doneMask = master ? kCciIrqM1Q0Report : kCciIrqM0Q0Report;
    const uint32_t errMask  = master ? kCciIrqM1ErrMask : kCciIrqM0ErrMask;

    /* Always chunk into <=128-byte bursts (<=38 words < 64-word Q0 FIFO) so SM8650 CCI never
     * flushes Q0 mid-burst while en_seq_write (0xF9) is open. */
    const unsigned kMaxBatch = 128u;
    unsigned off = 0u;

    while (off < len) {
        const unsigned batch = (len - off > kMaxBatch) ? kMaxBatch : (len - off);
        const uint16_t curReg = addrInc ? static_cast<uint16_t>(reg + off) : reg;

        if (rd32(base, cciCurWordCnt(master, q)) != 0u) {
            recoverCciMaster(idx, master);
        }
        const uint32_t stale = rd32(base, kCciIrqStatus0) & (doneMask | errMask);
        if (stale) clearCciIrq(idx, stale);

        wr32(base, cciLoadData(master, q), kCciCmdSetParam | (static_cast<uint32_t>(addr7 & 0x7fu) << 4));

        /* Pack [curReg_hi, curReg_lo, data[off .. off+batch-1]] into 11-byte CCI write packets */
        const unsigned totalBytes = 2u + batch;
        unsigned pos = 0u;
        while (pos < totalBytes) {
            const unsigned rem = totalBytes - pos;
            const unsigned pkt = (rem > 11u) ? 11u : rem;
            const bool more = (pos + pkt < totalBytes);
            const unsigned nwords = (1u + pkt + 3u) / 4u;
            if (rd32(base, cciCurWordCnt(master, q)) + nwords + 1u >= 60u) {
                if (!cciFlushQ0(idx, master, addr7, curReg, off)) return false;
            }
            uint8_t load[16] = {};
            load[0] = static_cast<uint8_t>(kCciCmdWrite | (more ? 0xf0u : ((pkt & 0xfu) << 4)));
            for (unsigned i = 0u; i < pkt; ++i) {
                const unsigned bi = pos + i;
                if (bi == 0u) load[1u + i] = static_cast<uint8_t>((curReg >> 8) & 0xffu);
                else if (bi == 1u) load[1u + i] = static_cast<uint8_t>(curReg & 0xffu);
                else load[1u + i] = data[off + (bi - 2u)];
            }
            for (unsigned j = 0u; j < nwords * 4u; j += 4u) {
                const uint32_t w = static_cast<uint32_t>(load[j]) |
                                   (static_cast<uint32_t>(load[j + 1u]) << 8) |
                                   (static_cast<uint32_t>(load[j + 2u]) << 16) |
                                   (static_cast<uint32_t>(load[j + 3u]) << 24);
                wr32(base, cciLoadData(master, q), w);
            }
            pos += pkt;
        }

        if (!cciFlushQ0(idx, master, addr7, curReg, off)) return false;
        off += batch;
    }
    return true;
}

bool CameraBus::writeBurst16(CamBusId bus, uint8_t addr7, uint16_t reg, const uint8_t *data, unsigned len, bool addrInc)
{
    switch (bus) {
    case kBusCci0M0: return cciWriteBurst16(0u, 0u, addr7, reg, data, len, addrInc);
    case kBusCci0M1: return cciWriteBurst16(0u, 1u, addr7, reg, data, len, addrInc);
    case kBusCci1M0: return cciWriteBurst16(1u, 0u, addr7, reg, data, len, addrInc);
    default: return false;
    }
}

#endif /* HOUJI_CAM_ENABLE_TELE_OIS */

bool CameraBus::cciWriteRegBatch(unsigned idx, unsigned master, uint8_t addr7,
                                 const CamTblSensorReg *regs, uint32_t count)
{
    if (idx >= 2u || master >= 2u || !cciReady_[idx] || !regs || !count || count > 18u) return false;
    const uintptr_t base = cci_[idx].va;
    const unsigned q = 0u;
    const uint32_t doneMask = master ? kCciIrqM1Q0Report : kCciIrqM0Q0Report;
    const uint32_t errMask  = master ? kCciIrqM1ErrMask : kCciIrqM0ErrMask;

    if (rd32(base, cciCurWordCnt(master, q)) != 0u) {
        recoverCciMaster(idx, master);
    }
    const uint32_t stale = rd32(base, kCciIrqStatus0) & (doneMask | errMask);
    if (stale) clearCciIrq(idx, stale);

    wr32(base, cciLoadData(master, q), kCciCmdSetParam | (static_cast<uint32_t>(addr7 & 0x7fu) << 4));
    for (uint32_t i = 0; i < count; ++i) {
        const CamTblSensorReg &r = regs[i];
        const unsigned dlen = (r.dataBytes == 2u) ? 2u : 1u;
        const unsigned len  = 2u + dlen;
        uint8_t load[8] = {};
        load[0] = static_cast<uint8_t>(kCciCmdWrite | ((len & 0xfu) << 4));
        load[1] = static_cast<uint8_t>((r.addr >> 8) & 0xffu);
        load[2] = static_cast<uint8_t>(r.addr & 0xffu);
        if (dlen == 2u) {
            load[3] = static_cast<uint8_t>((r.val >> 8) & 0xffu);
            load[4] = static_cast<uint8_t>(r.val & 0xffu);
        } else {
            load[3] = static_cast<uint8_t>(r.val & 0xffu);
        }
        const unsigned nwords = (len + 4u) / 4u;
        for (unsigned widx = 0; widx < nwords; ++widx) {
            uint32_t w = 0u;
            memcpy(&w, load + widx * 4u, 4u);
            wr32(base, cciLoadData(master, q), w);
        }
    }
    wr32(base, cciLoadData(master, q), kCciCmdReport | kCciCmdReportIrqEn);

    const uint32_t words = rd32(base, cciCurWordCnt(master, q));
    wr32(base, cciExecWordCnt(master, q), words);
    wr32(base, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    if (!waitCciIrq(idx, doneMask, errMask, &st)) {
        recoverCciMaster(idx, master);
        return false;
    }
    return true;
}

bool CameraBus::writeRegTable(CamBusId bus, uint8_t addr7, const CamTblSensorReg *regs, uint32_t count,
                              uint32_t *writtenOut)
{
    if (writtenOut) *writtenOut = 0u;
    if (!count) return true;
    if (!regs) return false;

    const bool isCci = (bus == kBusCci0M0 || bus == kBusCci0M1 || bus == kBusCci1M0);
    const unsigned cciIdx = (bus == kBusCci1M0) ? 1u : 0u;
    const unsigned cciMst = (bus == kBusCci0M1) ? 1u : 0u;

    for (uint32_t i = 0; i < count; ++i) {
        /* Batch up to 18 consecutive zero-delay 16-bit-addr writes into a single CCI Q0 FIFO run */
        if (isCci && (i + 1u) < count) {
            uint32_t batch = 0u;
            while (batch < 18u && (i + batch) < count) {
                const CamTblSensorReg &rb = regs[i + batch];
                const unsigned ab = rb.addrBytes ? rb.addrBytes : 2u;
                const bool isReset = (rb.addr == 0x0103u || rb.addr == 0x0102u) && rb.val == 0x01u;
                if (ab != 2u || (rb.dataBytes != 1u && rb.dataBytes != 2u) || rb.delayUs != 0u || isReset) break;
                batch++;
            }
            if (batch >= 2u && cciWriteRegBatch(cciIdx, cciMst, addr7, regs + i, batch)) {
                i += batch - 1u;
                continue;
            }
        }
        const CamTblSensorReg &r = regs[i];
        uint8_t d[2];
        unsigned dlen = 1u;
        if (r.dataBytes == 2u) {
            d[0] = static_cast<uint8_t>((r.val >> 8) & 0xffu);
            d[1] = static_cast<uint8_t>(r.val & 0xffu);
            dlen = 2u;
        } else {
            d[0] = static_cast<uint8_t>(r.val & 0xffu);
            dlen = 1u;
        }

        bool ok = writeReg(bus, addr7, r.addr, r.addrBytes ? r.addrBytes : 2u, d, dlen);
        if (!ok) {
            IODelay(200);
            ok = writeReg(bus, addr7, r.addr, r.addrBytes ? r.addrBytes : 2u, d, dlen);
        }
        if (!ok) {
            IOLog("HOUJI-CAM: writeRegTable fail bus=%u addr=0x%02x idx=%u/%u reg=0x%04x val=0x%04x\n",
                  static_cast<unsigned>(bus), addr7, i, count, r.addr, r.val);
            if (writtenOut) *writtenOut = i;
            return false;
        }

        /* Allow OmniVision sensors settle time after SW reset (0x0103=0x01) and SRAM/OTP reset (0x0102=0x01) */
        uint32_t delayUs = r.delayUs;
        if ((r.addr == 0x0103u || r.addr == 0x0102u) && r.val == 0x01u && delayUs < 5000u) {
            delayUs = 5000u;
        }
        if (delayUs >= 2000u) {
            IOSleep((delayUs + 999u) / 1000u);
        } else if (delayUs > 0u) {
            IODelay(delayUs);
        }
    }
    if (writtenOut) *writtenOut = count;
    return true;
}

bool CameraBus::readBlock16(CamBusId bus, uint8_t addr7, uint16_t startReg, uint8_t *out, unsigned totalLen)
{
    if (bus == kBusFrontSw) {
        /* Sequential EEPROM read over open-drain I2C in 32-byte chunks */
        unsigned off = 0;
        while (off < totalLen) {
            const unsigned n = (totalLen - off > 32u) ? 32u : (totalLen - off);
            if (!readReg(bus, addr7, static_cast<uint16_t>(startReg + off), 2u, out + off, n)) return false;
            off += n;
        }
        return true;
    }

    unsigned off = 0;
    while (off < totalLen) {
        const unsigned n = (totalLen - off > 12u) ? 12u : (totalLen - off);
        if (!readReg(bus, addr7, static_cast<uint16_t>(startReg + off), 2u, out + off, n)) return false;
        off += n;
    }
    return true;
}

} // namespace HoujiCam
