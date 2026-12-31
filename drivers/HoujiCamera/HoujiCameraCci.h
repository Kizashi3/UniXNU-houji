/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_CAMERA_CCI_H
#define HOUJI_CAMERA_CCI_H

#include "HoujiCameraPower.h"
#include "HoujiCameraRegs.h"

namespace HoujiCam {

struct CamTblSensorReg;

class CameraBus {
public:
    bool initCci(bool fastPlus = false);
    bool initFrontSwI2c(CameraPower &pwr);
    void releaseFrontSwI2c();
    void shutdown();

    bool readReg(CamBusId bus, uint8_t addr7, uint16_t reg, unsigned regBytes, uint8_t *out, unsigned len);
    bool writeReg(CamBusId bus, uint8_t addr7, uint16_t reg, unsigned regBytes, const uint8_t *data, unsigned len);
#ifdef HOUJI_CAM_ENABLE_TELE_OIS
    bool writeBurst16(CamBusId bus, uint8_t addr7, uint16_t reg, const uint8_t *data, unsigned len, bool addrInc = false);
#endif
    bool writeRegTable(CamBusId bus, uint8_t addr7, const CamTblSensorReg *regs, uint32_t count,
                       uint32_t *writtenOut = nullptr);
    bool readBlock16(CamBusId bus, uint8_t addr7, uint16_t startReg, uint8_t *out, unsigned totalLen);

    uint32_t cciHwVersion(unsigned idx) const { return idx < 2u ? cciHwVer_[idx] : 0u; }

private:
    bool resetAndInitCci(unsigned idx, bool fastPlus);
    void programCciTiming(unsigned idx, unsigned master, bool fastPlus);
    void clearCciIrq(unsigned idx, uint32_t mask);
    bool waitCciIrq(unsigned idx, uint32_t doneMask, uint32_t errMask, uint32_t *outStatus);
    void recoverCciMaster(unsigned idx, unsigned master);

    bool cciReadRaw(unsigned idx, unsigned master, uint8_t addr7,
                    const uint8_t *regBuf, unsigned regBytes, uint8_t *out, unsigned len);
    bool cciWriteRaw(unsigned idx, unsigned master, uint8_t addr7,
                     const uint8_t *payload, unsigned len);
    bool cciWriteRegBatch(unsigned idx, unsigned master, uint8_t addr7,
                          const CamTblSensorReg *regs, uint32_t count);
#ifdef HOUJI_CAM_ENABLE_TELE_OIS
    bool cciFlushQ0(unsigned idx, unsigned master, uint8_t addr7, uint16_t curReg, unsigned off);
    bool cciWriteBurst16(unsigned idx, unsigned master, uint8_t addr7,
                         uint16_t reg, const uint8_t *data, unsigned len, bool addrInc);
#endif

    /* Clean-room TLMM open-drain bit-bang I2C on GPIO4(SDA)/GPIO5(SCL) for Front OV32B40 + P24C64F
     * (QUP2 SE1 / SE9 has TZ GENI_IF_DISABLE_RO=1 forcing GPI-only HW mode; APPS owns GPIO4/5 via eGPIO). */
    void swLine(uintptr_t pinVa, uint32_t hiCfg, uint32_t loCfg, bool high);
    bool swLevel(uintptr_t pinVa);
    void swStart();
    void swStop();
    bool swWriteByte(uint8_t byte);
    uint8_t swReadByte(bool sendAck);
    void swUnwedge();
    bool swReadRaw(uint8_t addr7, const uint8_t *regBuf, unsigned regBytes, uint8_t *out, unsigned len);
    bool swWriteRaw(uint8_t addr7, const uint8_t *payload, unsigned len);

    MmioRegion cci_[2];
    uint32_t cciHwVer_[2] = {};
    bool cciReady_[2] = {};
    bool fastPlus_ = false;

    uintptr_t swSdaVa_ = 0;
    uintptr_t swSclVa_ = 0;
    uint32_t swSdaHiCfg_ = 0, swSdaLoCfg_ = 0;
    uint32_t swSclHiCfg_ = 0, swSclLoCfg_ = 0;
    bool swReady_ = false;
    unsigned errLogged_ = 0;
};

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_CCI_H */
