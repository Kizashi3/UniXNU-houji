/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room shared kernel/userland ABI for Xiaomi 14 (houji / SM8650) Dual-IFE HoujiCamera IOService. */
#ifndef HOUJI_CAMERA_UAPI_H
#define HOUJI_CAMERA_UAPI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOUJI_CAM_SERVICE_NAME   "HoujiCamera"
#define HOUJI_CAM_ABI_VERSION    1u
#define HOUJI_CAM_MAX_CAMS       4u
#define HOUJI_CAM_MAX_MODES      6u
#define HOUJI_CAM_MAX_PIPES      2u
#define HOUJI_CAM_SLOTS_PER_PIPE 3u
#define HOUJI_CAM_SLOT_COUNT     6u /* Pipe 0 (IFE-Lite0): slots 0..2; Pipe 1 (IFE-Lite1): slots 3..5 */
#define HOUJI_CAM_SLOT_BYTES     (16u * 1024u * 1024u)
#define HOUJI_CAM_LSC_RAW_BYTES  1768u /* 17 x 13 x 4 x uint16 BE (EEPROM 0x0065..0x074C) */
#define HOUJI_CAM_TONE_LUT_LEN   257u  /* 257-point 0..65535 tone curve from offline __CAM_TBL */

enum HoujiCamSelector {
    kHoujiCamSelGetCaps      = 0u, /* structOut: HoujiCamCaps (no HW power-up) */
    kHoujiCamSelReadEeprom   = 1u, /* scalarIn[0]=camId -> structOut: HoujiCamEeprom */
    kHoujiCamSelStartStream  = 2u, /* scalarIn[0]=camId, [1]=modeSlot, opt [2]=pipeIdx(0|1) -> scalarOut[0..3]=w,h,lineB,frameB */
    kHoujiCamSelStopStream   = 3u, /* opt scalarIn[0]=pipeIdx(0|1|0xff=all) -> stop stream & power down HW cleanly */
    kHoujiCamSelAcquireFrame = 4u, /* scalarIn[0]=timeoutMs, opt [1]=pipeIdx(0|1) -> structOut: HoujiCamFrameMeta */
    kHoujiCamSelSetExposure  = 5u, /* scalarIn[0..3]=expLines,again,dgain,fll, opt [4]=pipeIdx(0|1) */
    kHoujiCamSelSetFocus     = 6u, /* scalarIn[0]=dac, opt [1]=pipeIdx(0|1) (AK7316 Wide / GT9764V Tele) */
    kHoujiCamSelGetToneLut   = 7u, /* scalarIn[0]=camId -> structOut: HoujiCamToneLut */
    kHoujiCamSelAbortWait    = 8u, /* opt scalarIn[0]=pipeIdx(0|1|0xff=all) -> lock-free abort of acquireFrame */
    kHoujiCamSelParkPipe     = 9u, /* scalarIn[0]=pipeIdx(0|1) -> park one rear pipe into <2mW SW standby while other streams */
};

typedef struct HoujiCamModeDesc {
    uint16_t origIdx;
    uint16_t width;
    uint16_t height;
    uint16_t fpsX10;
    uint16_t lineLenPclk;
    uint16_t frameLenLines;
    uint8_t  dt;
    uint8_t  bpp;
    uint8_t  isCphy;
    uint8_t  reserved;
    uint32_t opPixelClkHz;
} HoujiCamModeDesc;

typedef struct HoujiCamInfo {
    uint8_t          camId;      /* 0=Wide, 1=Front, 2=Ultra, 3=Tele */
    uint8_t          phyIdx;
    uint8_t          bayerOrder; /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
    uint8_t          modeCount;
    uint16_t         chipId;
    uint8_t          hasAf;
    uint8_t          hasOis;
    HoujiCamModeDesc modes[HOUJI_CAM_MAX_MODES];
} HoujiCamInfo;

typedef struct HoujiCamCaps {
    uint32_t     abiVersion;
    uint32_t     camCount;
    uint32_t     slotCount;
    uint32_t     slotBytes;
    uint8_t      tablesLoaded;
    uint8_t      activeCam;  /* 0xff when idle */
    uint8_t      activeMode;
    uint8_t      streaming;
    HoujiCamInfo cams[HOUJI_CAM_MAX_CAMS];
} HoujiCamCaps;

typedef struct HoujiCamEeprom {
    uint8_t  camId;
    uint8_t  valid;
    uint8_t  vendorId;
    uint8_t  pad0;
    uint16_t awbRg;
    uint16_t awbBg;
    uint16_t awbGbGr;
    uint16_t afMacro;
    uint16_t afMid;
    uint16_t afInf;
    uint8_t  lscRaw[HOUJI_CAM_LSC_RAW_BYTES];
} HoujiCamEeprom;

typedef struct HoujiCamFrameMeta {
    uint32_t slotIdx;       /* 0..5 -> maps via IOConnectMapMemory(conn, slotIdx, ...) */
    uint32_t width;
    uint32_t height;
    uint32_t lineBytes;
    uint32_t frameBytes;
    uint32_t bayerOrder;
    uint32_t dt;
    uint32_t bpp;
    uint64_t sequence;
    uint64_t timestampMach; /* mach_absolute_time() at CSID_BUF_DONE */
    uint32_t expLines;
    uint32_t againReg;
    uint32_t dgainReg;
    uint32_t fll;
    uint32_t focusDac;
    uint32_t flags;         /* bit0=expApplied, bit1=focusApplied */
} HoujiCamFrameMeta;

typedef struct HoujiCamToneLut {
    uint8_t  camId;
    uint8_t  valid;
    uint16_t count;
    uint16_t lut[HOUJI_CAM_TONE_LUT_LEN];
    uint16_t pad;
} HoujiCamToneLut;

#ifdef __cplusplus
}
#endif

#endif /* HOUJI_CAMERA_UAPI_H */
