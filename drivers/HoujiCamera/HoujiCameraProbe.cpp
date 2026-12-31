/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi 14 (houji / SM8650) quad-camera kernel driver entry point (M1-A..M1-D + production IOService).
 * Boot-arg:
 *   houji-cam=0 (default): disabled, zero hardware access
 *   houji-cam=1: M1-A full 4-camera Chip ID + unit EEPROM (AWB/AF/17x13 LSC) + VCM/OIS probe
 *   houji-cam=2: M1-A + M1-B TPG13 -> CSID-Lite0 -> VFE-Lite0 Bus WM0 -> SMMU DMA colorbar test
 *   houji-cam=3: Publish HoujiCamera IOService + full self-test (TPG + all 4 live cameras + VBI AE + VCM + EEPROM)
 *   houji-cam=4: Publish HoujiCamera IOService + fast 4-camera self-test (skip TPG)
 *   houji-cam=5: Production iOS 18 camera mode (publish HoujiCamera IOService only, idle=0mW) */
#include "HoujiCameraCci.h"
#include "HoujiCameraPower.h"
#include "HoujiCameraRegs.h"
#include "HoujiCameraService.h"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
void houji_camera_service_static_init(void) __asm__("__GLOBAL__sub_I_HoujiCameraService.cpp");
void houji_camera_start(void);

volatile int32_t houji_cam_stats[24];
}

namespace {
using namespace HoujiCam;

#ifdef HOUJI_CAM_SELFTEST
struct CamProbeSpec {
    CamId id;
    const char *name;
    CamBusId bus;
    uint8_t sensorAddr7;
    uint16_t chipIdReg;
    uint16_t chipIdExpect;
    uint8_t eepromAddr7;
    bool hasAf;
};

constexpr CamProbeSpec kSpecs[kCamCount] = {
    { kCamWide,  "Wide(OVX9000)",  kBusCci0M1,  0x10u, 0x300Au, 0x5650u, 0x51u, true  },
    { kCamFront, "Front(OV32B40)", kBusFrontSw, 0x10u, 0x300Bu, 0x3242u, 0x51u, false },
    { kCamUltra, "Ultra(S5KJN1)",  kBusCci1M0,  0x3Du, 0x0000u, 0x38E1u, 0x50u, false },
    { kCamTele,  "Tele(S5KJN1)",   kBusCci0M0,  0x2Du, 0x0000u, 0x38E1u, 0x54u, true  },
};

uint16_t be16(const uint8_t *p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

#endif

bool initServiceMetaclasses()
{
    static bool sDone = false;
    if (sDone) return true;
    void *loadHandle = OSMetaClass::preModLoad("com.apple.iokit.IOStorageFamily");
    if (!loadHandle) {
        IOLog("HOUJI-CAM: OSMetaClass::preModLoad failed\n");
        return false;
    }
    houji_camera_service_static_init();
    const OSReturn postRc = OSMetaClass::postModLoad(loadHandle);
    if (postRc != kOSReturnSuccess) {
        IOLog("HOUJI-CAM: OSMetaClass::postModLoad failed rc=0x%x\n", static_cast<unsigned>(postRc));
        return false;
    }
    sDone = true;
    return true;
}

#ifdef HOUJI_CAM_SELFTEST
bool probeEeprom(CameraBus &bus, const CamProbeSpec &s)
{
    uint8_t hdr[0x65] = {};
    if (!bus.readBlock16(s.bus, s.eepromAddr7, 0x0000u, hdr, sizeof(hdr))) return false;
    uint8_t lscCenter[8] = {};
    const bool lscOk = bus.readBlock16(s.bus, s.eepromAddr7, 0x03D5u, lscCenter, 8u);
    const uint16_t c0 = be16(lscCenter);
    IOLog("HOUJI-CAM: %s EEPROM(0x%02x) flag=0x%02x AWB(%u,%u,%u) AF(%u,%u,%u) LSC=%d(%u)\n",
          s.name, s.eepromAddr7, hdr[0x00], be16(hdr + 0x4B), be16(hdr + 0x4D), be16(hdr + 0x4F),
          s.hasAf ? be16(hdr + 0x2D) : 0u, s.hasAf ? be16(hdr + 0x2F) : 0u, s.hasAf ? be16(hdr + 0x31) : 0u,
          lscOk ? 1 : 0, c0);
    return (hdr[0x00] == 0x01u) && lscOk && (c0 >= 900u && c0 <= 1024u);
}

void runM1aProbe()
{
    CameraPower pwr;
    CameraBus bus;
    if (!pwr.initSubsystem()) {
        houji_cam_stats[0] = -1;
        return;
    }
    bus.initCci(false);
    houji_cam_stats[1] = static_cast<int32_t>(bus.cciHwVersion(0));
    houji_cam_stats[2] = static_cast<int32_t>(bus.cciHwVersion(1));

    unsigned sensorsOk = 0, eepromsOk = 0, periphOk = 0;
    uint16_t chipIds[kCamCount] = {};

    for (unsigned i = 0; i < kCamCount; ++i) {
        const CamProbeSpec &s = kSpecs[i];
        if (!pwr.powerUpSensor(s.id)) continue;
        if (s.bus == kBusFrontSw) bus.initFrontSwI2c(pwr);

        uint8_t idBuf[2] = {};
        const bool idRd = bus.readReg(s.bus, s.sensorAddr7, s.chipIdReg, 2u, idBuf, 2u);
        const uint16_t gotId = idRd ? be16(idBuf) : 0u;
        chipIds[i] = gotId;
        houji_cam_stats[4 + i] = static_cast<int32_t>(gotId);
        if (idRd && gotId == s.chipIdExpect) sensorsOk++;

        if (probeEeprom(bus, s)) { eepromsOk++; houji_cam_stats[8 + i] = 1; }

        if (s.id == kCamWide) {
            uint8_t v = 0;
            if (bus.readReg(kBusCci0M1, 0x0Cu, 0x02u, 1u, &v, 1u)) { periphOk++; houji_cam_stats[12] = 1; }
        } else if (s.id == kCamTele) {
            uint8_t v = 0, o[2] = {};
            if (bus.readReg(kBusCci0M0, 0x0Cu, 0x00u, 1u, &v, 1u)) { periphOk++; houji_cam_stats[13] = 1; }
            if (bus.readReg(kBusCci0M0, 0x3Eu, 0xF000u, 2u, o, 2u)) { periphOk++; houji_cam_stats[14] = 1; }
        }

        if (s.bus == kBusFrontSw) bus.releaseFrontSwI2c();
        pwr.powerDownSensor(s.id);
        IOSleep(10);
    }

    bus.shutdown();
    pwr.shutdownSubsystem();
    houji_cam_stats[15] = static_cast<int32_t>(sensorsOk);
    houji_cam_stats[16] = static_cast<int32_t>(eepromsOk);
    houji_cam_stats[17] = static_cast<int32_t>(periphOk);
    IOLog("HOUJI-CAM: M1-A SUMMARY sensors=%u/4 eeproms=%u/4 periph=%u/3 wide=0x%04x front=0x%04x ultra=0x%04x tele=0x%04x\n",
          sensorsOk, eepromsOk, periphOk, chipIds[kCamWide], chipIds[kCamFront], chipIds[kCamUltra], chipIds[kCamTele]);
}

#else
void runM1aProbe() {}
#endif

void cameraThread(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "houji-cam");
    const uint32_t mode = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    IOLog("HOUJI-CAM: thread started (mode=%u), settling 4s...\n", mode);
    IOSleep(4000);

    houji_cam_stats[0] = 1;
#ifdef HOUJI_CAM_SELFTEST
    if (mode == 1u || mode == 2u) runM1aProbe();
#endif
    if (mode >= 2u) {
        if (!initServiceMetaclasses()) {
            houji_cam_stats[0] = -2;
            return;
        }
        auto &eng = sharedEngine();
        if (!eng.init()) {
            IOLog("HOUJI-CAM: CameraEngine init FAILED\n");
            houji_cam_stats[0] = -3;
            return;
        }
#ifdef HOUJI_CAM_SELFTEST
        if (mode == 2u) { houji_cam_stats[18] = eng.runTpgSelfTest() ? 1 : 0; houji_cam_stats[0] = 20; return; }
#endif
        if (eng.publishService()) {
            houji_cam_stats[22] = 1;
        }
#ifdef HOUJI_CAM_SELFTEST
        if (mode == 3u || mode == 4u) { const bool ok = eng.runSelfTest(mode == 3u); houji_cam_stats[23] = ok ? 4 : 0; houji_cam_stats[0] = ok ? 40 : -4; } else
#endif
        { houji_cam_stats[0] = 50; }
    } else {
        houji_cam_stats[0] = 10;
    }
}

} // namespace

extern "C" void houji_camera_start(void)
{
    static bool started = false;
    if (started) return;
    started = true;

    uint32_t mode = 0;
    PE_parse_boot_argn("houji-cam", &mode, sizeof(mode));
    if (!mode) return;

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(cameraThread, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        IOLog("HOUJI-CAM: kernel_thread_start failed\n");
    }
}
