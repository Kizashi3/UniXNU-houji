/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host unit tests for SM8650 HoujiThermalProbe.h (TSENS v2, 4-domain EPSS LMH,
 * GICD SPI pending offsets, hysteresis pressure levels, and D22AP skin calibration).
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../HoujiThermalProbe.h"

static void
test_tsens_decode_and_pick(void)
{
	/* Positive 42.5 C -> 425 tenths -> 42500 mC */
	assert(houji_tsens_status_mc(425u) == 42500);
	/* Negative -12.3 C -> -123 -> 0x1000 - 123 = 0xf85 */
	assert(houji_tsens_status_mc(0xf85u) == -12300);
	/* 0.0 C */
	assert(houji_tsens_status_mc(0u) == 0);

	/* Pick first valid bit */
	int32_t mc = 0;
	uint32_t s1[3] = {500u, HOUJI_THERMAL_STATUS_VALID | 732u, HOUJI_THERMAL_STATUS_VALID | 800u};
	assert(houji_tsens_pick(s1, 3, &mc) == 1 && mc == 73200);

	/* No valid bit -> two consecutive agreeing reads */
	uint32_t s2[3] = {410u, 625u, 625u};
	assert(houji_tsens_pick(s2, 3, &mc) == 1 && mc == 62500);

	/* Three disagreeing invalid reads -> fail */
	uint32_t s3[3] = {410u, 420u, 430u};
	assert(houji_tsens_pick(s3, 3, &mc) == 0);

	/* Out-of-range temperature (> 150 C) rejected even with valid bit */
	uint32_t s4[1] = {HOUJI_THERMAL_STATUS_VALID | 1800u};
	assert(houji_tsens_pick(s4, 1, &mc) == 0);
}

static void
test_sm8650_groups_and_gic(void)
{
	/* Verify GIC SPI pending register/bit calculation for all 4 SM8650 EPSS limit IRQs */
	assert(houji_thermal_spi_pending_reg(30u) == 0x204u && houji_thermal_spi_pending_bit(30u) == 30u);
	assert(houji_thermal_spi_pending_reg(31u) == 0x204u && houji_thermal_spi_pending_bit(31u) == 31u);
	assert(houji_thermal_spi_pending_reg(19u) == 0x204u && houji_thermal_spi_pending_bit(19u) == 19u);
	assert(houji_thermal_spi_pending_reg(738u) == 0x260u && houji_thermal_spi_pending_bit(738u) == 2u);

	/* Verify group aggregation respects sensor_count = {15, 16, 13} and picks hottest */
	int32_t raw[HOUJI_THERMAL_CONTROLLERS][HOUJI_THERMAL_SENSORS];
	for (unsigned c = 0; c < HOUJI_THERMAL_CONTROLLERS; ++c) {
		for (unsigned s = 0; s < HOUJI_THERMAL_SENSORS; ++s) {
			raw[c][s] = HOUJI_THERMAL_NONE;
		}
	}
	raw[1][4] = 52000; /* cpu0 -> D0 */
	raw[1][5] = 55000; /* cpu1 -> D0 (hottest) */
	raw[0][11] = 71000; /* cpu5-top -> D1 */
	raw[0][14] = 74000; /* cpu6-bot -> D1 (hottest) */
	raw[1][1] = 86000; /* cpu7-top -> D2 (hottest) */
	raw[1][2] = 82000; /* cpu7-mid -> D2 */
	raw[0][5] = 68000; /* cpu2-top -> D3 */
	raw[0][10] = 77000; /* cpu4-bot -> D3 (hottest) */
	raw[0][2] = 61000; /* cpuss1 -> CPUSS */
	raw[2][3] = 73500; /* gpuss2 -> GPU */
	raw[2][10] = 58000; /* nsphmx2 -> NSP */
	raw[1][13] = 44000; /* ddr -> OTHER */
	raw[0][15] = 120000; /* beyond tsens0 sensor_count=15: must be ignored! */
	raw[2][13] = 120000; /* beyond tsens2 sensor_count=13: must be ignored! */

	int32_t grp[HOUJI_TG_COUNT];
	houji_tsens_groups(raw, grp);
	assert(grp[HOUJI_TG_CPU_D0] == 55000);
	assert(grp[HOUJI_TG_CPU_D1] == 74000);
	assert(grp[HOUJI_TG_CPU_D2] == 86000);
	assert(grp[HOUJI_TG_CPU_D3] == 77000);
	assert(grp[HOUJI_TG_CPUSS] == 61000);
	assert(grp[HOUJI_TG_GPU] == 73500);
	assert(grp[HOUJI_TG_NSP] == 58000);
	assert(grp[HOUJI_TG_OTHER] == 44000);
	assert(grp[HOUJI_TG_UNNAMED] == HOUJI_THERMAL_NONE);
}

static void
test_lmh_limit_stats(void)
{
	/* LUT decoding */
	assert(houji_thermal_lut_khz(0u) == 0u);
	assert(houji_thermal_lut_khz((1u << 30) | 172u) == 172u * 19200u);

	HoujiThermalLimit lim;
	houji_thermal_limit_init(&lim);
	/* Not busy enough (< 90%) -> ignored */
	houji_thermal_limit_add(&lim, 850u, 1500000u, 3300000u, 90000);
	assert(lim.busy == 0u && lim.limited == 0u);
	/* Busy >= 90%, running >= 80% voted -> free */
	houji_thermal_limit_add(&lim, 920u, 2700000u, 3300000u, 78000);
	assert(lim.busy == 1u && lim.limited == 0u && lim.free_count == 1u);
	assert(houji_thermal_limit_free_mean(&lim) == 78000);
	/* Busy >= 90%, running < 80% voted -> limited */
	houji_thermal_limit_add(&lim, 960u, 2200000u, 3300000u, 92000);
	houji_thermal_limit_add(&lim, 990u, 1800000u, 3300000u, 96000);
	assert(lim.busy == 3u && lim.limited == 2u);
	assert(lim.limited_min == 92000 && lim.limited_max == 96000);
	assert(houji_thermal_limit_limited_mean(&lim) == 94000);
	assert(lim.lowest_khz == 1800000u);
}

static void
test_pressure_level_hysteresis_and_non_latch(void)
{
	HoujiThermalLevelState st;
	houji_thermal_level_init(&st);
	int32_t grp[HOUJI_TG_COUNT];
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		grp[g] = 45000;
	}
	/* Nominal */
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_NOMINAL);
	assert(houji_thermal_ios_pressure(st.level) == 0u);

	/* CPU d2 hits 80 C: 1st sample debounced, 2nd sample rises to Fair (10) */
	grp[HOUJI_TG_CPU_D2] = 80000;
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_NOMINAL);
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_FAIR);
	assert(st.driver == HOUJI_TL_IN_D2 && houji_thermal_ios_pressure(st.level) == 10u);

	/* Hysteresis: 75 C stays Fair (> 80 - 6 = 74) */
	grp[HOUJI_TG_CPU_D2] = 75000;
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_FAIR);

	/* Drops to 74 C -> back to Nominal */
	grp[HOUJI_TG_CPU_D2] = 74000;
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_NOMINAL);

	/* GPU hits 80 C: 2 consecutive samples -> Serious (20) */
	grp[HOUJI_TG_GPU] = 80000;
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_NOMINAL);
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_SERIOUS);
	assert(st.driver == HOUJI_TL_IN_GPU && houji_thermal_ios_pressure(st.level) == 20u);

	/* GPU unreadable -> must NOT latch, drops straight to Nominal! */
	grp[HOUJI_TG_GPU] = HOUJI_THERMAL_NONE;
	assert(houji_thermal_level_step(&st, grp, 34000) == HOUJI_TL_NOMINAL);

	/* Battery hits 46.0 C -> immediate Critical (30, no debounce); battery disappears -> Nominal */
	assert(houji_thermal_level_step(&st, grp, 46000) == HOUJI_TL_CRITICAL);
	assert(st.driver == HOUJI_TL_IN_BATT && houji_thermal_ios_pressure(st.level) == 30u);
	assert(houji_thermal_level_step(&st, grp, HOUJI_THERMAL_NONE) == HOUJI_TL_NOMINAL);
}

static void
test_d22_skin_equations(void)
{
	int32_t grp[HOUJI_TG_COUNT];
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		grp[g] = 55000;
	}
	/* Sweep battery temp from 20 C to 46 C across all 4 pressure levels */
	for (int32_t batt = 20000; batt <= 46000; batt += 1000) {
		for (uint8_t lvl = 0; lvl <= 3; ++lvl) {
			const double tg0b = houji_thermal_d22_sensor_mc(HOUJI_D22_TG0B, grp, batt, lvl) / 1000.0;
			const double tp4h = houji_thermal_d22_sensor_mc(HOUJI_D22_TP4H, grp, batt, lvl) / 1000.0;
			const double cool = houji_thermal_d22_sensor_mc(HOUJI_D22_PMU_COOL, grp, batt, lvl) / 1000.0;

			/* Must be strictly within thermalmonitord valid bounds (-40, 150) */
			assert(tg0b >= 20.0 && tg0b <= 45.0);
			assert(tp4h >= 20.0 && tp4h <= 90.0);
			assert(cool >= 20.0 && cool <= 35.0);

			/* Stock D22AP BandMLBSkin = 0.50*TG0B + 0.50*TP4H - 0.8017 C */
			const double band_mlb = 0.50 * tg0b + 0.50 * tp4h - 0.8017;
			if (lvl == HOUJI_TL_NOMINAL) {
				assert(band_mlb < 38.0); /* well below 40 C light & 43 C LowHS */
			} else if (lvl == HOUJI_TL_FAIR) {
				assert(band_mlb > 41.0 && band_mlb < 42.5); /* > 40 light, < 43 LowHS */
			} else if (lvl == HOUJI_TL_SERIOUS) {
				assert(band_mlb > 47.0 && band_mlb < 48.5); /* > 46 target, < 49 force0 */
			} else {
				assert(band_mlb > 49.5 && band_mlb < 50.8); /* > 49 force0, < 51 force1, 2+ C below 53 trap */
			}
			/* NEVER approach 53 C lockscreen thermal trap */
			assert(band_mlb < 51.0);

			/* All other D22AP virtual skin hotspots must stay safely below their targets */
			const double bc_mlb = 0.45 * tg0b + 0.48 * cool + 2.222;
			const double band_radio = 0.63 * tg0b + 0.37 * cool - 1.0944;
			const double band_chg = 0.45 * tg0b + 0.47 * cool + 1.157;
			const double cg_rcam = 0.64 * tg0b + 0.35 * cool - 0.5528;
			const double cg_disp = 0.17 * tg0b + 0.83 * cool + 1.086;
			const double bc_arc = 0.16 * tg0b + 0.89 * cool - 1.0572;
			assert(bc_mlb < 41.0);     /* MLBHighHS light=42, MLBLowHS=45 */
			assert(band_radio < 42.0); /* RadioLowHS=43, RadioHighHS=46 */
			assert(band_chg < 37.95);  /* ChargerLowHS=38, ChargerHighHS=43 */
			assert(cg_rcam < 45.0);    /* CameraHS=49 */
			assert(cg_disp < 45.0);    /* CGLEDHS=49 */
			assert(bc_arc < 42.0);     /* ArcHS=45 */
		}
	}

	/* Missing sensors must still return valid temperatures inside (-40, 150) */
	for (unsigned k = 0; k < HOUJI_D22_KIND_COUNT; ++k) {
		const int32_t v = houji_thermal_d22_sensor_mc(k, NULL, HOUJI_THERMAL_NONE, HOUJI_TL_NOMINAL);
		assert(v >= 15000 && v <= 90000);
	}
}

static void
test_formatters(void)
{
	int32_t now[HOUJI_TG_COUNT], peak[HOUJI_TG_COUNT];
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		now[g] = 45000 + (int32_t)g * 1000;
		peak[g] = 55000 + (int32_t)g * 1000;
	}
	now[HOUJI_TG_UNNAMED] = HOUJI_THERMAL_NONE;
	peak[HOUJI_TG_UNNAMED] = HOUJI_THERMAL_NONE;
	char buf[384];
	const unsigned len = houji_thermal_row_groups(buf, sizeof(buf), 42u, now, peak, 36500);
	assert(len > 20 && strstr(buf, "cpu0-1=45.0/55.0") != NULL);
	assert(strstr(buf, "batt=36.5") != NULL);
	assert(strstr(buf, "unnamed=") == NULL);
}

int
main(void)
{
	test_tsens_decode_and_pick();
	test_sm8650_groups_and_gic();
	test_lmh_limit_stats();
	test_pressure_level_hysteresis_and_non_latch();
	test_d22_skin_equations();
	test_formatters();
	printf("houji_thermal_host: ALL TESTS PASSED\n");
	return 0;
}
