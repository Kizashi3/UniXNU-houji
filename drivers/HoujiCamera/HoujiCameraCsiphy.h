/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room SM8650 CSIPHY v2.2.0 (2PH D-PHY) & v2.2.0-n3 (3PH C-PHY) driver. */
#ifndef HOUJI_CAMERA_CSIPHY_H
#define HOUJI_CAMERA_CSIPHY_H

#include "HoujiCameraPower.h"
#include "HoujiCameraTables.h"

namespace HoujiCam {

class CameraCsiphy {
public:
    bool start(CameraPower &pwr, const CameraTables &tbl, unsigned phyIdx,
               bool isCphy, uint16_t settleCnt, bool enableSkew);
    void stop(CameraPower &pwr);
    void logStatus(const char *tag) const;

    bool isActive() const { return active_; }
    uint32_t hwVersion() const { return hwVer_; }

private:
    MmioRegion phy_;
    unsigned phyIdx_ = 0;
    bool isCphy_ = false;
    bool active_ = false;
    uint32_t hwVer_ = 0;
};

} // namespace HoujiCam

#endif /* HOUJI_CAMERA_CSIPHY_H */
