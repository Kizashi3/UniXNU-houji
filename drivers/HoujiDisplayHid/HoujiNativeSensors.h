/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_NATIVE_SENSORS_H
#define HOUJI_NATIVE_SENSORS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Called from HoujiQrtr.c (ADSP SSC) with Xiaomi 14 axis-aligned sensor values:
 *   accel: milli-g (1000 = 1g = 9.80665 m/s^2) in Apple device frame (+X right, +Y up, +Z out of screen)
 *   gyro:  centi-deg/s (100 = 1.00 deg/s)
 *   mag:   deci-uT (10 = 1.0 uT)
 *   als:   lux (integer)
 *   prox:  1 = near (ear/cover), 0 = far */
void houji_sensors_accel(int32_t ax_mg, int32_t ay_mg, int32_t az_mg);
void houji_sensors_gyro(int32_t gx_cdps, int32_t gy_cdps, int32_t gz_cdps);
void houji_sensors_mag(int32_t mx_dut, int32_t my_dut, int32_t mz_dut);
void houji_sensors_als(uint32_t lux);
void houji_sensors_prox(uint8_t near);
void houji_sensors_note_power_press(void);
int houji_sensors_rtw_suppress_power(int panel_blank);

#ifdef __cplusplus
}
#endif
#endif
