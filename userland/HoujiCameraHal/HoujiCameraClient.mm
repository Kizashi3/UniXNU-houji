/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room userland IOKit client for HoujiCamera (zero-copy triple-buffered DMA) & HoujiTorch. */
#include "HoujiCameraClient.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

using IOServiceMatchingFn = CFMutableDictionaryRef (*)(const char *);
using IOServiceGetMatchingServiceFn = uint32_t (*)(uint32_t, CFDictionaryRef);
using IOServiceOpenFn = kern_return_t (*)(uint32_t, task_port_t, uint32_t, uint32_t *);
using IOServiceCloseFn = kern_return_t (*)(uint32_t);
using IOObjectReleaseFn = kern_return_t (*)(uint32_t);
using IOConnectCallMethodFn = kern_return_t (*)(
    uint32_t, uint32_t, const uint64_t *, uint32_t, const void *, size_t,
    uint64_t *, uint32_t *, void *, size_t *);
using IOConnectCallScalarMethodFn = kern_return_t (*)(
    uint32_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
using IOConnectMapMemoryFn = kern_return_t (*)(
    uint32_t, uint32_t, task_port_t, mach_vm_address_t *, mach_vm_size_t *, uint32_t);
using IOConnectUnmapMemoryFn = kern_return_t (*)(
    uint32_t, uint32_t, task_port_t, mach_vm_address_t);

struct IoKitApi {
    pthread_mutex_t               lock = PTHREAD_MUTEX_INITIALIZER;
    bool                          loaded = false;
    IOServiceMatchingFn           matching = nullptr;
    IOServiceGetMatchingServiceFn getSvc = nullptr;
    IOServiceOpenFn               svcOpen = nullptr;
    IOServiceCloseFn              svcClose = nullptr;
    IOObjectReleaseFn             objRelease = nullptr;
    IOConnectCallMethodFn         callMethod = nullptr;
    IOConnectCallScalarMethodFn   callScalar = nullptr;
    IOConnectMapMemoryFn          mapMem = nullptr;
    IOConnectUnmapMemoryFn        unmapMem = nullptr;
    uint32_t                      torchConn = 0;
};

IoKitApi gIo;

bool ensureIoKit()
{
    pthread_mutex_lock(&gIo.lock);
    if (!gIo.loaded) {
        gIo.loaded = true;
        void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        if (h) {
            gIo.matching   = reinterpret_cast<IOServiceMatchingFn>(dlsym(h, "IOServiceMatching"));
            gIo.getSvc     = reinterpret_cast<IOServiceGetMatchingServiceFn>(dlsym(h, "IOServiceGetMatchingService"));
            gIo.svcOpen    = reinterpret_cast<IOServiceOpenFn>(dlsym(h, "IOServiceOpen"));
            gIo.svcClose   = reinterpret_cast<IOServiceCloseFn>(dlsym(h, "IOServiceClose"));
            gIo.objRelease = reinterpret_cast<IOObjectReleaseFn>(dlsym(h, "IOObjectRelease"));
            gIo.callMethod = reinterpret_cast<IOConnectCallMethodFn>(dlsym(h, "IOConnectCallMethod"));
            gIo.callScalar = reinterpret_cast<IOConnectCallScalarMethodFn>(dlsym(h, "IOConnectCallScalarMethod"));
            gIo.mapMem     = reinterpret_cast<IOConnectMapMemoryFn>(dlsym(h, "IOConnectMapMemory64"));
            if (!gIo.mapMem) gIo.mapMem = reinterpret_cast<IOConnectMapMemoryFn>(dlsym(h, "IOConnectMapMemory"));
            gIo.unmapMem   = reinterpret_cast<IOConnectUnmapMemoryFn>(dlsym(h, "IOConnectUnmapMemory64"));
            if (!gIo.unmapMem) gIo.unmapMem = reinterpret_cast<IOConnectUnmapMemoryFn>(dlsym(h, "IOConnectUnmapMemory"));
        }
    }
    const bool ok = gIo.matching && gIo.getSvc && gIo.svcOpen && gIo.svcClose &&
                    gIo.objRelease && gIo.callMethod && gIo.callScalar && gIo.mapMem;
    pthread_mutex_unlock(&gIo.lock);
    return ok;
}

uint32_t openService(const char *name)
{
    if (!ensureIoKit()) return 0;
    CFMutableDictionaryRef dict = gIo.matching(name);
    if (!dict) return 0;
    const uint32_t svc = gIo.getSvc(0 /* kIOMainPortDefault */, dict);
    if (!svc) return 0;
    uint32_t conn = 0;
    const kern_return_t kr = gIo.svcOpen(svc, mach_task_self(), 0, &conn);
    gIo.objRelease(svc);
    return (kr == KERN_SUCCESS) ? conn : 0;
}

uint16_t be16(const uint8_t *p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void buildCalibFromEeprom(const HoujiCamEeprom &e, HoujiCamCalib &c)
{
    memset(&c, 0, sizeof(c));
    c.valid    = (e.valid != 0u);
    c.vendorId = e.vendorId;
    c.awbRg    = e.awbRg ? (static_cast<float>(e.awbRg) / 1024.0f) : 0.60f;
    c.awbBg    = e.awbBg ? (static_cast<float>(e.awbBg) / 1024.0f) : 0.60f;
    c.awbGbGr  = e.awbGbGr ? (static_cast<float>(e.awbGbGr) / 1024.0f) : 1.00f;
    c.afMacro  = e.afMacro;
    c.afMid    = e.afMid;
    c.afInf    = e.afInf;

    /* Default unity grid if EEPROM is invalid */
    for (unsigned ch = 0; ch < 4u; ++ch)
        for (unsigned y = 0; y < HOUJI_LSC_H; ++y)
            for (unsigned x = 0; x < HOUJI_LSC_W; ++x)
                c.lscGain[ch][y][x] = 1.0f;

    if (!c.valid) return;

    /* Xiaomi 14 EEPROM 0x0065..0x074C: 17x13 grid, 4x uint16 BE (R, Gr, Gb, B) per node, center=1023.
     * Shading gain = 1023.0 / mesh[c], clamped to [1.0, 6.0] to prevent extreme corner noise blow-up. */
    const uint8_t *p = e.lscRaw;
    for (unsigned y = 0; y < HOUJI_LSC_H; ++y) {
        for (unsigned x = 0; x < HOUJI_LSC_W; ++x) {
            for (unsigned ch = 0; ch < 4u; ++ch) {
                const uint16_t v = be16(p);
                p += 2;
                float g = (v >= 120u) ? (1023.0f / static_cast<float>(v)) : 1.0f;
                if (g < 0.85f) g = 0.85f;
                if (g > 4.50f) g = 4.50f;
                c.lscGain[ch][y][x] = g;
            }
        }
    }
}

} // namespace

struct HoujiCamClient {
    uint32_t      conn = 0;
    HoujiCamCaps  caps = {};
    uint8_t      *slots[HOUJI_CAM_SLOT_COUNT] = {};
    size_t        slotBytes[HOUJI_CAM_SLOT_COUNT] = {};
    uint32_t      slotCount = 0;
    HoujiCamCalib calib[HOUJI_CAM_MAX_CAMS] = {};
    bool          calibLoaded[HOUJI_CAM_MAX_CAMS] = {};
};

HoujiCamClient *houji_cam_open(void)
{
    const uint32_t conn = openService(HOUJI_CAM_SERVICE_NAME);
    if (!conn) return nullptr;

    HoujiCamClient *cli = new HoujiCamClient();
    cli->conn = conn;

    size_t outSz = sizeof(cli->caps);
    if (gIo.callMethod(conn, kHoujiCamSelGetCaps, nullptr, 0, nullptr, 0,
                       nullptr, nullptr, &cli->caps, &outSz) != KERN_SUCCESS ||
        cli->caps.abiVersion != HOUJI_CAM_ABI_VERSION) {
        houji_cam_close(cli);
        return nullptr;
    }

    const uint32_t n = (cli->caps.slotCount <= HOUJI_CAM_SLOT_COUNT) ? cli->caps.slotCount : HOUJI_CAM_SLOT_COUNT;
    for (uint32_t i = 0; i < n; ++i) {
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = 0;
        const kern_return_t kr = gIo.mapMem(conn, i, mach_task_self(), &addr, &sz, 1u /* kIOMapAnywhere */);
        if (kr != KERN_SUCCESS || !addr || sz < HOUJI_CAM_SLOT_BYTES) {
            houji_cam_close(cli);
            return nullptr;
        }
        cli->slots[i] = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(addr));
        cli->slotBytes[i] = static_cast<size_t>(sz);
        cli->slotCount++;
    }
    return cli;
}

void houji_cam_close(HoujiCamClient *cli)
{
    if (!cli) return;
    if (cli->conn) {
        houji_cam_stop(cli);
        for (uint32_t i = 0; i < cli->slotCount; ++i) {
            if (cli->slots[i] && gIo.unmapMem) {
                gIo.unmapMem(cli->conn, i, mach_task_self(), reinterpret_cast<uintptr_t>(cli->slots[i]));
            }
        }
        gIo.svcClose(cli->conn);
    }
    delete cli;
}

bool houji_cam_get_caps(HoujiCamClient *cli, HoujiCamCaps *outCaps)
{
    if (!cli || !outCaps) return false;
    size_t outSz = sizeof(*outCaps);
    return gIo.callMethod(cli->conn, kHoujiCamSelGetCaps, nullptr, 0, nullptr, 0,
                          nullptr, nullptr, outCaps, &outSz) == KERN_SUCCESS;
}

const uint8_t *houji_cam_slot_ptr(const HoujiCamClient *cli, uint32_t slotIdx, size_t *outBytes)
{
    if (!cli || slotIdx >= cli->slotCount) return nullptr;
    if (outBytes) *outBytes = cli->slotBytes[slotIdx];
    return cli->slots[slotIdx];
}

bool houji_cam_read_calib(HoujiCamClient *cli, uint32_t camId, HoujiCamCalib *outCalib)
{
    if (!outCalib) return false;
    /* Always populate a safe unity LSC fallback so callers can never observe zeroed LSC gains. */
    HoujiCamEeprom emptyEep = {};
    buildCalibFromEeprom(emptyEep, *outCalib);
    if (!cli || camId >= HOUJI_CAM_MAX_CAMS) return false;
    if (cli->calibLoaded[camId] && cli->calib[camId].valid) {
        *outCalib = cli->calib[camId];
        return true;
    }
    HoujiCamEeprom eep = {};
    const uint64_t inScalar = camId;
    size_t outSz = sizeof(eep);
    const kern_return_t kr = gIo.callMethod(cli->conn, kHoujiCamSelReadEeprom,
                                            &inScalar, 1u, nullptr, 0,
                                            nullptr, nullptr, &eep, &outSz);
    if (kr != KERN_SUCCESS) return false;
    buildCalibFromEeprom(eep, cli->calib[camId]);
    if (cli->calib[camId].valid) {
        cli->calibLoaded[camId] = true;
    }
    *outCalib = cli->calib[camId];
    return cli->calib[camId].valid;
}

bool houji_cam_get_tone_lut(HoujiCamClient *cli, uint32_t camId, HoujiCamToneLut *outLut)
{
    if (!cli || !outLut || camId >= HOUJI_CAM_MAX_CAMS) return false;
    memset(outLut, 0, sizeof(*outLut));
    const uint64_t inScalar = camId;
    size_t outSz = sizeof(*outLut);
    const kern_return_t kr = gIo.callMethod(cli->conn, kHoujiCamSelGetToneLut,
                                            &inScalar, 1u, nullptr, 0,
                                            nullptr, nullptr, outLut, &outSz);
    return (kr == KERN_SUCCESS && outLut->valid != 0u && outLut->count == HOUJI_CAM_TONE_LUT_LEN);
}

bool houji_cam_start_pipe(HoujiCamClient *cli, uint32_t camId, uint32_t modeSlot, uint32_t pipeIdx,
                          uint32_t *outW, uint32_t *outH, uint32_t *outLineB, uint32_t *outFrameB)
{
    if (!cli || camId >= HOUJI_CAM_MAX_CAMS || pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    const uint64_t inS[3] = { camId, modeSlot, pipeIdx };
    uint64_t outS[4] = {};
    uint32_t outCnt = 4u;
    const kern_return_t kr = gIo.callScalar(cli->conn, kHoujiCamSelStartStream, inS, 3u, outS, &outCnt);
    if (kr != KERN_SUCCESS || outCnt < 4u) return false;
    if (outW) *outW = static_cast<uint32_t>(outS[0]);
    if (outH) *outH = static_cast<uint32_t>(outS[1]);
    if (outLineB) *outLineB = static_cast<uint32_t>(outS[2]);
    if (outFrameB) *outFrameB = static_cast<uint32_t>(outS[3]);
    return true;
}

void houji_cam_park_pipe(HoujiCamClient *cli, uint32_t pipeIdx)
{
    if (!cli || !cli->conn || pipeIdx >= HOUJI_CAM_MAX_PIPES) return;
    const uint64_t inS = pipeIdx;
    gIo.callScalar(cli->conn, kHoujiCamSelParkPipe, &inS, 1u, nullptr, nullptr);
}

void houji_cam_stop_pipe(HoujiCamClient *cli, uint32_t pipeIdx)
{
    if (!cli || !cli->conn) return;
    const uint64_t inS = pipeIdx;
    gIo.callScalar(cli->conn, kHoujiCamSelStopStream, &inS, 1u, nullptr, nullptr);
}

void houji_cam_abort_wait_pipe(HoujiCamClient *cli, uint32_t pipeIdx)
{
    if (!cli || !cli->conn) return;
    const uint64_t inS = pipeIdx;
    gIo.callScalar(cli->conn, kHoujiCamSelAbortWait, &inS, 1u, nullptr, nullptr);
}

bool houji_cam_acquire_pipe(HoujiCamClient *cli, uint32_t timeoutMs, uint32_t pipeIdx, HoujiCamFrameMeta *outMeta)
{
    if (!cli || !outMeta || pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    const uint64_t inS[2] = { timeoutMs, pipeIdx };
    size_t outSz = sizeof(*outMeta);
    return gIo.callMethod(cli->conn, kHoujiCamSelAcquireFrame,
                          inS, 2u, nullptr, 0,
                          nullptr, nullptr, outMeta, &outSz) == KERN_SUCCESS;
}

bool houji_cam_set_exposure_pipe(HoujiCamClient *cli, uint32_t expLines, uint32_t againReg,
                                 uint32_t dgainReg, uint32_t fll, uint32_t pipeIdx)
{
    if (!cli || pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    const uint64_t inS[5] = { expLines, againReg, dgainReg, fll, pipeIdx };
    return gIo.callScalar(cli->conn, kHoujiCamSelSetExposure, inS, 5u, nullptr, nullptr) == KERN_SUCCESS;
}

bool houji_cam_set_focus_pipe(HoujiCamClient *cli, uint32_t dac, uint32_t pipeIdx)
{
    if (!cli || pipeIdx >= HOUJI_CAM_MAX_PIPES) return false;
    const uint64_t inS[2] = { dac, pipeIdx };
    return gIo.callScalar(cli->conn, kHoujiCamSelSetFocus, inS, 2u, nullptr, nullptr) == KERN_SUCCESS;
}

bool houji_cam_start(HoujiCamClient *cli, uint32_t camId, uint32_t modeSlot,
                     uint32_t *outW, uint32_t *outH, uint32_t *outLineB, uint32_t *outFrameB)
{
    return houji_cam_start_pipe(cli, camId, modeSlot, 0u, outW, outH, outLineB, outFrameB);
}

void houji_cam_stop(HoujiCamClient *cli) { houji_cam_stop_pipe(cli, 0xffu); }
void houji_cam_abort_wait(HoujiCamClient *cli) { houji_cam_abort_wait_pipe(cli, 0xffu); }
bool houji_cam_acquire(HoujiCamClient *cli, uint32_t timeoutMs, HoujiCamFrameMeta *outMeta)
{
    return houji_cam_acquire_pipe(cli, timeoutMs, 0u, outMeta);
}
bool houji_cam_set_exposure(HoujiCamClient *cli, uint32_t expLines, uint32_t againReg,
                            uint32_t dgainReg, uint32_t fll)
{
    return houji_cam_set_exposure_pipe(cli, expLines, againReg, dgainReg, fll, 0u);
}
bool houji_cam_set_focus(HoujiCamClient *cli, uint32_t dac)
{
    return houji_cam_set_focus_pipe(cli, dac, 0u);
}

bool houji_torch_set_permille(uint32_t permille)
{
    if (!ensureIoKit()) return false;
    if (permille > 1000u) permille = 1000u;
    pthread_mutex_lock(&gIo.lock);
    if (!gIo.torchConn) gIo.torchConn = openService("HoujiTorch");
    const uint32_t c = gIo.torchConn;
    pthread_mutex_unlock(&gIo.lock);
    if (!c) return false;
    const uint64_t v = permille;
    return gIo.callScalar(c, 0u, &v, 1u, nullptr, nullptr) == KERN_SUCCESS;
}

uint32_t houji_torch_get_permille(void)
{
    if (!ensureIoKit()) return 0u;
    pthread_mutex_lock(&gIo.lock);
    if (!gIo.torchConn) gIo.torchConn = openService("HoujiTorch");
    const uint32_t c = gIo.torchConn;
    pthread_mutex_unlock(&gIo.lock);
    if (!c) return 0u;
    uint64_t out = 0u;
    uint32_t cnt = 1u;
    return (gIo.callScalar(c, 1u, nullptr, 0, &out, &cnt) == KERN_SUCCESS) ? static_cast<uint32_t>(out) : 0u;
}
