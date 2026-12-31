/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Xiaomi 14 (houji / SM8650) Dual-IFE (IFE-Lite0 + IFE-Lite1) zero-copy camera engine & IOService. */
#ifndef HOUJI_CAMERA_SERVICE_H
#define HOUJI_CAMERA_SERVICE_H

#include "HoujiCameraCci.h"
#include "HoujiCameraCsiphy.h"
#include "HoujiCameraPower.h"
#include "HoujiCameraTables.h"
#include "HoujiCameraUapi.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>

namespace HoujiCam {

class CameraEngine {
public:
    bool init();
    bool publishService();
    void getCaps(HoujiCamCaps &out);
    bool readEeprom(CamId cam, HoujiCamEeprom &out);
    bool getToneLut(CamId cam, HoujiCamToneLut &out);
    bool startStream(CamId cam, uint32_t modeSlot, uint32_t *wOut = nullptr, uint32_t *hOut = nullptr,
                     uint32_t *lineOut = nullptr, uint32_t *frameOut = nullptr, uint32_t pipeIdx = 0u);
    void parkPipe(uint32_t pipeIdx);
    void stopStream(uint32_t pipeIdx = 0xffu);
    void abortWait(uint32_t pipeIdx = 0xffu);
    bool acquireFrame(uint32_t timeoutMs, HoujiCamFrameMeta &out, uint32_t pipeIdx = 0u);
    bool queueExposure(uint32_t expLines, uint32_t againReg, uint32_t dgainReg, uint32_t fll, uint32_t pipeIdx = 0u);
    bool setFocusImmediate(uint32_t dac, uint32_t pipeIdx = 0u);

    IOBufferMemoryDescriptor *slotDescriptor(uint32_t slotIdx);
    uint8_t *slotVa(uint32_t slotIdx) const { return (slotIdx < slotCount_) ? slots_[slotIdx].va : nullptr; }
    uint32_t slotCount() const { return slotCount_; }

#ifdef HOUJI_CAM_SELFTEST
    bool runTpgSelfTest();
    bool runSelfTest(bool runTpg);
#endif

private:
    struct DmaSlot {
        IOBufferMemoryDescriptor *desc = nullptr;
        uint8_t *va = nullptr;
        uint64_t pa = 0;
    };

    struct PipeState {
        uint32_t pipeIdx = 0;
        IOLock *pipeLock = nullptr;
        IOLock *ctrlLock = nullptr;
        MmioRegion ife;
        CameraCsiphy csiphy;
        bool streaming = false;
        bool vcmInited = false;
        bool oisInited = false;
        volatile uint32_t stopReq = 0;

        CamId activeCam = kCamWide;
        uint32_t activeMode = 0;
        uint32_t width = 0, height = 0, lineBytes = 0, frameBytes = 0;
        uint8_t bayer = 0, dt = 0x2bu, bpp = 10u;
        uint32_t slotBase = 0, slotCnt = 0, curSlot = 0;
        uint64_t seq = 0;
        uint32_t sofCnt = 0, eofCnt = 0, preSgfsr = 0;

        /* Live AE / Focus state (guarded by ctrlLock for lock-free concurrency with acquireFrame) */
        uint32_t curExp = 0, curAgain = 0, curDgain = 0, curFll = 0, curFocus = 0;
        bool expPending = false;
        uint32_t pendExp = 0, pendAgain = 0, pendDgain = 0, pendFll = 0;
    };

    bool allocSlots();
    bool ensureSubsystemUpLocked();
    void teardownSubsystemIfIdleLocked();
    bool setupSmmuBypassLocked();
    bool resetAndArmCsidVfeLocked(PipeState &p, uint64_t pa0, uint32_t frameBytes,
                                  uint32_t rxCfg0, uint32_t rxCfg1, uint8_t dt);
    void stopCsidVfeLocked(PipeState &p);
    void powerDownAllWarmLocked();
    void stopPipeLocked(PipeState &p, bool parkOnly);
    void applyExposureLocked(PipeState &p, CamId cam, uint32_t expLines, uint32_t againReg,
                             uint32_t dgainReg, uint32_t fll, bool preStreamOn = false);
    void applyFocusLocked(PipeState &p, uint32_t dac);
    void sleepVcmLocked(PipeState &p);
    bool readEepromPoweredLocked(CamId cam, HoujiCamEeprom &out);
#ifdef HOUJI_CAM_ENABLE_TELE_OIS
    bool execOisOpsLocked(CamBusId bus, uint8_t addr7, const CamTblOisOp *ops, uint32_t count, uint32_t *lastValOut = nullptr);
    void initTeleOisLocked(PipeState &p);
    void sleepTeleOisLocked(PipeState &p);
#else
    void initTeleOisLocked(PipeState &) {}
    void sleepTeleOisLocked(PipeState &) {}
#endif

    IOLock *busLock_ = nullptr;
    CameraPower pwr_;
    CameraBus bus_;
    CameraTables tables_;
    MmioRegion smmu_;
    PipeState pipes_[HOUJI_CAM_MAX_PIPES];

    DmaSlot slots_[HOUJI_CAM_SLOT_COUNT];
    uint32_t slotCount_ = 0;
    bool smmuReady_ = false;
    bool subsysUp_ = false;
    bool servicePublished_ = false;

    HoujiCamEeprom eepCache_[kCamCount] = {};
    bool eepCached_[kCamCount] = {};
    bool sensorWarm_[kCamCount] = {};
    uint32_t warmMode_[kCamCount] = {};
    bool vcmLogged_[kCamCount] = {};
};

CameraEngine &sharedEngine();

} // namespace HoujiCam

extern "C" void houji_camera_shutdown(void);

#endif /* HOUJI_CAMERA_SERVICE_H */
