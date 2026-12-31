/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_CAMERA_POWER_H
#define HOUJI_CAMERA_POWER_H

#include "HoujiCameraRegs.h"
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSharedPtr.h>

namespace HoujiCam {

struct MmioRegion {
    OSSharedPtr<IOMemoryMap> map;
    uintptr_t va = 0;
    uint64_t size = 0;
};

bool mapMmio(uint64_t phys, uint64_t size, MmioRegion &out);
void unmapMmio(MmioRegion &r);
uint32_t rd32(uintptr_t base, uint32_t off);
void wr32(uintptr_t base, uint32_t off, uint32_t val);
void upd32(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val);

class CameraPower {
public:
    bool initSubsystem();
    void shutdownSubsystem();

    bool powerUpSensor(CamId cam);
    void powerDownSensor(CamId cam);

    bool enableIfeLiteClocks();
    void disableIfeLiteClocks();
    bool enableCsiphyPowerAndClocks(unsigned phyIdx);
    void disableCsiphyPowerAndClocks(unsigned phyIdx);
    bool cpasQchannelHandshake(bool on);
    bool programCamNocQos();

    uintptr_t mapPin(unsigned gpio);
    uintptr_t gccBase() const { return gcc_.va; }
    uintptr_t camCcBase() const { return camcc_.va; }
    uintptr_t cpasBase() const { return cpas_.va; }
    uintptr_t camNocBase() const { return camnoc_.va; }

private:
    enum VrmId : unsigned {
        kVrmBobB2 = 0u,
        kVrmLdoB10,
        kVrmLdoM1,
        kVrmLdoM2,
        kVrmLdoM3,
        kVrmLdoM5,
        kVrmLdoM6,
        kVrmLdoM7,
        kVrmLdoC2,
        kVrmLdoE1,
        kVrmLdoI2, /* pm_v8_l2 0.912V dedicated CSIPHY0..5 */
        kVrmLdoI3, /* pm_v8_l3 1.200V SHARED with UFS/USB/PCIe/DSI — NEVER disable! */
        kVrmCount,
    };

    struct VrmRail {
        const char *name;
        uint32_t mv;
        uint32_t mode;
        bool hasMode;
        bool neverOff;
        uint32_t addr;
        uint32_t refCount;
    };

    bool initRpmh();
    bool voteArcCore();
    bool setVrmRail(VrmId id, bool on);
    bool sendRpmhBatch(const uint32_t *addrs, const uint32_t *vals, unsigned count);

    bool initGccCameraClocks();
    bool initCamCcClocks();
    void shutdownCamCcClocks();
    bool pll0ConfigureAndEnable();
    void pll0Disable();
    bool gdscOn(uint32_t gdscr);
    void gdscOff(uint32_t gdscr);
    bool rcgSet(uint32_t rcg, uint32_t src, uint32_t hidDiv);
    bool cbcrSet(uintptr_t base, uint32_t cbcr, bool on, bool skipHalt = false, bool clearHwcg = false);

    void setPinFunc(unsigned gpio, unsigned func, unsigned driveCode, unsigned pullCode);
    void setPinOutput(unsigned gpio, bool high, unsigned driveCode = 0u);
    void setMclk(CamId cam, bool on);

    MmioRegion gcc_;
    MmioRegion camcc_;
    MmioRegion cpas_;
    MmioRegion camnoc_;
    MmioRegion rsc_;
    MmioRegion pins_[24];
    unsigned pinNums_[24] = {};
    unsigned pinCount_ = 0;

    uint32_t rscDrvId_ = 0;
    uint32_t mxcAddr_ = 0, mxcIdx_ = 0;
    uint32_t mmcxAddr_ = 0, mmcxIdx_ = 0;
    uint32_t mm0Addr_ = 0, mm1Addr_ = 0;

    VrmRail rails_[kVrmCount] = {
        { "bobb2",  3296u, 2u, true,  false, 0u, 0u }, /* pmic5-bob AUTO=2 (NEVER 7!) */
        { "ldob10", 1800u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (Wide/Ultra/Tele VIO) */
        { "ldom1",  1104u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (Front VDIG) */
        { "ldom2",  1250u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (Wide VDIG) */
        { "ldom3",  2800u, 0u, false, false, 0u, 0u }, /* pm8010m-l3 voltage+en only (Front VANA) */
        { "ldom5",  1800u, 0u, false, false, 0u, 0u }, /* pm8010m-l5 voltage+en only (Front VIO) */
        { "ldom6",  3300u, 0u, false, false, 0u, 0u }, /* pm8010m-l6 voltage+en only (Wide VAF) */
        { "ldom7",  3104u, 0u, false, false, 0u, 0u }, /* pm8010m-l7 voltage+en only (Tele VAF) */
        { "ldoc2",  1104u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (Ultra VDIG) */
        { "ldoe1",  1104u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (Tele VDIG) */
        { "ldoi2",   912u, 7u, true,  false, 0u, 0u }, /* pmic5-ldo HPM=7 (CSIPHY 0.9V dedicated) */
        { "ldoi3",  1200u, 7u, true,  true,  0u, 0u }, /* pmic5-ldo HPM=7 (CSIPHY 1.2V SHARED — NEVER OFF!) */
    };

    bool subsystemReady_ = false;
    bool cpasQchannelOn_ = false;
    bool ifeLiteClksOn_ = false;
    bool csiphyOn_[6] = {};
    bool sensorOn_[kCamCount] = {};
};

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_POWER_H */
