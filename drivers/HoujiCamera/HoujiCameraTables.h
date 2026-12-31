/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Mach-O __CAM_TBL read-only segment loader for offline-compiled camera register tables. */
#ifndef HOUJI_CAMERA_TABLES_H
#define HOUJI_CAMERA_TABLES_H

#include "HoujiCameraRegs.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>

namespace HoujiCam {

constexpr uint32_t kCamTblMagic    = 0x4D414348u; /* "HCAM" */
constexpr uint32_t kCamTblVersion  = 2u;
constexpr uint32_t kCamTblMaxModes = 6u;
constexpr uint32_t kCamTblToneLen  = 257u;

struct CamTblPhyReg {
    uint16_t addr;
    uint16_t val;
    uint16_t delayUs;
    uint16_t paramType;
};
static_assert(sizeof(CamTblPhyReg) == 8u, "CamTblPhyReg size mismatch");

struct CamTblSensorReg {
    uint16_t addr;
    uint16_t val;
    uint8_t  addrBytes;
    uint8_t  dataBytes;
    uint16_t delayUs;
};
static_assert(sizeof(CamTblSensorReg) == 8u, "CamTblSensorReg size mismatch");

struct CamTblSlice {
    uint32_t offset;
    uint32_t count;
};
static_assert(sizeof(CamTblSlice) == 8u, "CamTblSlice size mismatch");

struct CamTblMode {
    uint16_t    origIdx;
    uint16_t    width;
    uint16_t    height;
    uint16_t    fpsX10;
    uint16_t    lineLenPclk;
    uint16_t    frameLenLines;
    uint8_t     dt;
    uint8_t     bpp;
    uint8_t     lanes;
    uint8_t     isCphy;
    uint16_t    settleCnt;
    uint8_t     deskewEn;
    uint8_t     reserved;
    uint32_t    opPixelClkHz;
    CamTblSlice regs;
};
static_assert(sizeof(CamTblMode) == 32u, "CamTblMode size mismatch");

struct CamTblCamera {
    uint8_t     camId;
    uint8_t     phyIdx;
    uint8_t     sensorAddr7;
    uint8_t     bayerOrder;
    uint16_t    chipIdReg;
    uint16_t    chipIdExpect;
    uint16_t    laneAssign;
    uint16_t    modeCount;
    CamTblSlice initRegs;
    CamTblSlice streamOnRegs;
    CamTblSlice streamOffRegs;
    CamTblSlice groupHoldOnRegs;
    CamTblSlice groupHoldOffRegs;
    CamTblMode  modes[kCamTblMaxModes];
};
static_assert(sizeof(CamTblCamera) == 244u, "CamTblCamera size mismatch");

struct CamTblOisOp {
    uint16_t addr;
    uint8_t  addrBytes;
    uint8_t  dataBytes;
    uint32_t val;
    uint16_t delayMs;
    uint8_t  op;       /* 0=write, 4=poll */
    uint8_t  reserved;
};
static_assert(sizeof(CamTblOisOp) == 12u, "CamTblOisOp size mismatch");

struct CamTblOis {
    uint8_t     busId;
    uint8_t     addr7;
    uint16_t    progAddr;
    uint16_t    coeffAddr;
    uint16_t    memAddr;
    CamTblSlice progBytes;
    CamTblSlice coeffBytes;
    CamTblSlice memBytes;
    CamTblSlice fwInitOps;
    CamTblSlice calibOps;
    CamTblSlice gyroOps;
    CamTblSlice postInitOps;
    CamTblSlice activeOps;
    CamTblSlice sleepOps;
};
static_assert(sizeof(CamTblOis) == 80u, "CamTblOis size mismatch");

struct CamTblHeader {
    uint32_t     magic;
    uint32_t     version;
    uint32_t     totalBytes;
    uint32_t     crc32;
    CamTblSlice  phyCommon;
    CamTblSlice  phy2ph;
    CamTblSlice  phy3ph;
    CamTblSlice  phy3phRate3p5;
    CamTblSlice  phyIrq;
    CamTblCamera cams[kCamCount];
    CamTblOis    teleOis;
    CamTblSlice  toneLuts[kCamCount];
};
static_assert(sizeof(CamTblHeader) == 1144u, "CamTblHeader size mismatch");

class CameraTables {
public:
    bool load();
    void unload();
    bool isLoaded() const { return hdr_ != nullptr; }

    const CamTblHeader *header() const { return hdr_; }
    const CamTblCamera *camera(CamId cam) const;
    const CamTblPhyReg *phySlice(const CamTblSlice &s, uint32_t *countOut) const;
    const CamTblSensorReg *regSlice(const CamTblSlice &s, uint32_t *countOut) const;
    const uint8_t *byteSlice(const CamTblSlice &s, uint32_t *countOut) const;
    const CamTblOisOp *oisOpSlice(const CamTblSlice &s, uint32_t *countOut) const;
    const uint16_t *toneLut(CamId cam, uint32_t *countOut) const;

private:
    bool validateSlice(const CamTblSlice &s, uint32_t elemSize) const;
    const void *rawSlice(const CamTblSlice &s, uint32_t elemSize, uint32_t *countOut) const;

    IOMemoryDescriptor *mem_ = nullptr;
    IOMemoryMap *map_ = nullptr;
    const uint8_t *base_ = nullptr;
    uint32_t size_ = 0;
    const CamTblHeader *hdr_ = nullptr;
};

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_TABLES_H */
