/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_CAMERA_TPG_H
#define HOUJI_CAMERA_TPG_H

#include "HoujiCameraPower.h"
#include <stdint.h>

namespace HoujiCam {

struct TpgTestResult {
    bool passed;
    uint32_t cpasVer;
    uint32_t tpgVer;
    uint32_t csidVer;
    uint32_t vfeBusVer;
    uint32_t framesDone;
    uint32_t changedPct;
    uint32_t nonZeroPct;
    uint32_t distinctBars;
    uint32_t smmuFault;
};

bool runM1bTpgDmaTest(CameraPower &pwr, TpgTestResult &out);

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_TPG_H */
