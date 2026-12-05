/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure battery state derivation from PMIC GLINK readings for IOPMPowerSource.
 * Read-only derivation; no charger SET commands or fabricated readings. */
#ifndef HOUJI_BATTERY_POLICY_H
#define HOUJI_BATTERY_POLICY_H
#include <stdint.h>
#include "HoujiBattmgr.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint8_t battery_installed;
    uint8_t external_connected;
    uint8_t external_charge_capable;
    uint8_t raw_external_connected;
    uint8_t is_charging;
    uint8_t fully_charged;
    uint8_t at_warn_level;
    uint8_t at_critical_level;
    uint32_t current_capacity;
    uint32_t max_capacity;
    uint8_t has_amperage;
    int32_t amperage_ma;
} HoujiBatteryState;

static inline void houji_battery_derive_state(const HoujiBattmgr *b, HoujiBatteryState *out) {
    const uint32_t raw_cap = b->value[HoujiBmCapacity] > 0 ? (uint32_t)b->value[HoujiBmCapacity] : 0u;
    uint32_t pct = raw_cap / 100u;
    if (pct > 100u) pct = 100u;
    /* Hardware-verified on Xiaomi 14 (houji): while discharging on battery
     * (usb=0), ADSP BATT_CAPACITY (prop 4) is slew-clamped to 1% per 480s,
     * causing severe lag (e.g. reporting 76% when true SoC is 51%). Derive
     * true SoC from the fuel-gauge coulomb counter (charge_now / (96% * full)),
     * matching Xiaomi stock/TWRP capacity within <=1% across all 19 boots. */
    if ((b->valid & (1u << HoujiBmCharge)) && (b->valid & (1u << HoujiBmFull)) &&
        b->value[HoujiBmFull] > 0 && b->value[HoujiBmCharge] >= 0) {
        const uint64_t full = (uint64_t)(uint32_t)b->value[HoujiBmFull];
        const uint64_t usable_full = (full * 96u) / 100u;
        if (usable_full > 0u) {
            const uint64_t chg = (uint64_t)(uint32_t)b->value[HoujiBmCharge];
            uint32_t chg_pct = (uint32_t)((chg * 100u + usable_full / 2u) / usable_full);
            if (chg_pct > 100u) chg_pct = 100u;
            if (b->value[HoujiBmStatus] == 4 && chg_pct >= 98u) chg_pct = 100u;
            if ((b->valid & (1u << HoujiBmCapacity)) && raw_cap == 0u) chg_pct = 0u;
            pct = chg_pct;
        }
    }
    const uint8_t present = b->value[HoujiBmPresent] != 0 ? 1u : 0u;
    const uint8_t charging = b->value[HoujiBmStatus] == 1 ? 1u : 0u;
    const uint8_t full = b->value[HoujiBmStatus] == 4 ? 1u : 0u;
    const uint8_t ext = (b->value[HoujiBmUsbOnline] != 0 || charging) ? 1u : 0u;

    out->battery_installed = present;
    out->external_connected = ext;
    out->external_charge_capable = ext;
    out->raw_external_connected = ext;
    out->is_charging = charging;
    out->fully_charged = full;
    out->at_warn_level = (pct <= 20u) ? 1u : 0u;
    out->at_critical_level = (pct == 0u && !ext) ? 1u : 0u;
    out->current_capacity = pct;
    out->max_capacity = 100u;
    if (b->valid & (1u << HoujiBmCurrent)) {
        /* Hardware-verified on Xiaomi 14 (houji): PMIC GLINK BATT_CURR_NOW
         * is positive while discharging (+246..+248 mA during 82%->75% drop).
         * Apple IOPMPowerSource uses negative mA for discharge, positive for charge. */
        out->has_amperage = 1u;
        out->amperage_ma = -(b->value[HoujiBmCurrent] / 1000);
    } else {
        out->has_amperage = 0u;
        out->amperage_ma = 0;
    }
}
#ifdef __cplusplus
}
#endif
#endif
