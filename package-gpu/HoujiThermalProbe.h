/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8650 (houji) read-only TSENS v2 + 4-domain EPSS LMH telemetry, hysteresis
 * thermal pressure state machine, and D22AP IOHID temperature calibration.
 * Pure C/C++ data and arithmetic so host unit tests run directly against it.
 *
 * Hardware map from vendor/gpu/linux-src/arch/arm64/boot/dts/qcom/sm8650.dtsi:
 *   tsens0: TM 0x0c228000, SROT 0x0c222000, 15 sensors
 *   tsens1: TM 0x0c229000, SROT 0x0c223000, 16 sensors
 *   tsens2: TM 0x0c22a000, SROT 0x0c224000, 13 sensors
 *   cpufreq_hw (EPSS): 0x17d91000..0x17d94000 (4 domains)
 *     d0: cpus 0..1 (A520),      dcvsh-irq-0 = GIC SPI 30
 *     d1: cpus 5..6 (A720-mid),  dcvsh-irq-1 = GIC SPI 31
 *     d2: cpu  7    (X4-prime),  dcvsh-irq-2 = GIC SPI 19
 *     d3: cpus 2..4 (A720-big),  dcvsh-irq-3 = GIC SPI 738
 *   GICD: 0x17100000 (GICD_ISPENDR at 0x200)
 */
#ifndef HOUJI_THERMAL_PROBE_H
#define HOUJI_THERMAL_PROBE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
	HOUJI_THERMAL_CONTROLLERS = 3,
	HOUJI_THERMAL_SENSORS = 16,
	HOUJI_THERMAL_DOMAINS = 4,
	HOUJI_THERMAL_TM_STATUS = 0xa0,
	HOUJI_THERMAL_STATUS_TEMP_MASK = 0xfff,
	HOUJI_THERMAL_STATUS_VALID = 1u << 21,
	HOUJI_THERMAL_STATUS_FLAGS_SHIFT = 16,
	HOUJI_THERMAL_STATUS_FLAGS_MASK = 0x1f,
	HOUJI_THERMAL_SROT_VERSION = 0x0,
	HOUJI_THERMAL_SROT_CTRL = 0x4,
	HOUJI_THERMAL_CTRL_ENABLE = 1u << 0,
	HOUJI_THERMAL_CTRL_SENSOR_SHIFT = 3,
	HOUJI_THERMAL_WINDOW = 0x1000,
	HOUJI_THERMAL_READ_TRIES = 3,
	HOUJI_THERMAL_GICD_ISPENDR = 0x200,
	HOUJI_THERMAL_EPSS_ENABLE = 0x00,
	HOUJI_THERMAL_EPSS_DOMAIN_STATE = 0x20,
	HOUJI_THERMAL_EPSS_DCVS_CTRL = 0xb0,
	HOUJI_THERMAL_EPSS_FREQ_LUT = 0x100,
	HOUJI_THERMAL_EPSS_PERF_STATE = 0x320,
	HOUJI_THERMAL_LUT_ENTRIES = 40,
	HOUJI_THERMAL_XO_KHZ = 19200u,
};

#define HOUJI_THERMAL_NONE ((int32_t)(-2147483647 - 1))
#define HOUJI_THERMAL_GICD_BASE 0x17100000ULL

static const uint64_t houji_thermal_tm_base[HOUJI_THERMAL_CONTROLLERS] = {
	0x0c228000ULL, 0x0c229000ULL, 0x0c22a000ULL
};
static const uint64_t houji_thermal_srot_base[HOUJI_THERMAL_CONTROLLERS] = {
	0x0c222000ULL, 0x0c223000ULL, 0x0c224000ULL
};
static const uint8_t houji_thermal_sensor_count[HOUJI_THERMAL_CONTROLLERS] = {
	15u, 16u, 13u
};

static const uint64_t houji_thermal_epss_base[HOUJI_THERMAL_DOMAINS] = {
	0x17d91000ULL, 0x17d92000ULL, 0x17d93000ULL, 0x17d94000ULL
};
static const uint8_t houji_thermal_domain_cpus[HOUJI_THERMAL_DOMAINS] = {
	2u, 2u, 1u, 3u
};
static const uint8_t houji_thermal_cpu_domain[8] = {
	0u, 0u, 3u, 3u, 3u, 1u, 1u, 2u
};
static const uint16_t houji_thermal_limit_spi[HOUJI_THERMAL_DOMAINS] = {
	30u, 31u, 19u, 738u
};

enum {
	HOUJI_TG_CPU_D0 = 0,
	HOUJI_TG_CPU_D1,
	HOUJI_TG_CPU_D2,
	HOUJI_TG_CPU_D3,
	HOUJI_TG_CPUSS,
	HOUJI_TG_GPU,
	HOUJI_TG_NSP,
	HOUJI_TG_OTHER,
	HOUJI_TG_UNNAMED,
	HOUJI_TG_COUNT
};

static const char *const houji_thermal_group_name[HOUJI_TG_COUNT] = {
	"cpu0-1", "cpu5-6", "cpu7", "cpu2-4", "cpuss", "gpu", "nsp", "other", "unnamed"
};

#define HTG(x) HOUJI_TG_##x
static const uint8_t houji_thermal_group_of[HOUJI_THERMAL_CONTROLLERS][HOUJI_THERMAL_SENSORS] = {
	/* tsens0 (15): 0=aoss0, 1..4=cpuss0..3, 5..10=cpu2..4(d3), 11..14=cpu5..6(d1), 15=unused */
	{
		HTG(OTHER), HTG(CPUSS), HTG(CPUSS), HTG(CPUSS), HTG(CPUSS),
		HTG(CPU_D3), HTG(CPU_D3), HTG(CPU_D3), HTG(CPU_D3), HTG(CPU_D3), HTG(CPU_D3),
		HTG(CPU_D1), HTG(CPU_D1), HTG(CPU_D1), HTG(CPU_D1), HTG(UNNAMED)
	},
	/* tsens1 (16): 0=aoss1, 1..3=cpu7(d2), 4..5=cpu0..1(d0), 6..11=unnamed, 12=video, 13=ddr, 14..15=cam0..1 */
	{
		HTG(OTHER), HTG(CPU_D2), HTG(CPU_D2), HTG(CPU_D2),
		HTG(CPU_D0), HTG(CPU_D0),
		HTG(UNNAMED), HTG(UNNAMED), HTG(UNNAMED), HTG(UNNAMED), HTG(UNNAMED), HTG(UNNAMED),
		HTG(OTHER), HTG(OTHER), HTG(OTHER), HTG(OTHER)
	},
	/* tsens2 (13): 0=aoss2, 1..8=gpuss0..7 (6..8 also nsphvx/mx), 9..11=nsphmx1..3, 12=nsp/modem, 13..15=unused */
	{
		HTG(OTHER), HTG(GPU), HTG(GPU), HTG(GPU), HTG(GPU),
		HTG(GPU), HTG(GPU), HTG(GPU), HTG(GPU),
		HTG(NSP), HTG(NSP), HTG(NSP), HTG(NSP),
		HTG(UNNAMED), HTG(UNNAMED), HTG(UNNAMED)
	}
};
#undef HTG

static inline uint32_t
houji_thermal_spi_pending_reg(uint16_t spi)
{
	const uint32_t intid = (uint32_t)spi + 32u;
	return (uint32_t)HOUJI_THERMAL_GICD_ISPENDR + (intid / 32u) * 4u;
}

static inline uint32_t
houji_thermal_spi_pending_bit(uint16_t spi)
{
	return ((uint32_t)spi + 32u) % 32u;
}

static inline int32_t
houji_tsens_status_mc(uint32_t status)
{
	const uint32_t field = status & (uint32_t)HOUJI_THERMAL_STATUS_TEMP_MASK;
	const int32_t tenths = (field & 0x800u) ? (int32_t)field - 0x1000 : (int32_t)field;
	return tenths * 100;
}

static inline int
houji_tsens_valid_mc(int32_t mc)
{
	return mc >= -40000 && mc <= 150000;
}

static inline int
houji_tsens_pick(const uint32_t *status, unsigned reads, int32_t *mc)
{
	if (!status || !mc || !reads) {
		return 0;
	}
	for (unsigned i = 0; i < reads; ++i) {
		if (status[i] & (uint32_t)HOUJI_THERMAL_STATUS_VALID) {
			const int32_t v = houji_tsens_status_mc(status[i]);
			if (houji_tsens_valid_mc(v)) {
				*mc = v;
				return 1;
			}
		}
	}
	for (unsigned i = 1; i < reads; ++i) {
		if ((status[i] & (uint32_t)HOUJI_THERMAL_STATUS_TEMP_MASK) ==
		    (status[i - 1] & (uint32_t)HOUJI_THERMAL_STATUS_TEMP_MASK)) {
			const int32_t v = houji_tsens_status_mc(status[i]);
			if (houji_tsens_valid_mc(v)) {
				*mc = v;
				return 1;
			}
		}
	}
	return 0;
}

static inline void
houji_tsens_groups(const int32_t mc[HOUJI_THERMAL_CONTROLLERS][HOUJI_THERMAL_SENSORS],
    int32_t out[HOUJI_TG_COUNT])
{
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		out[g] = HOUJI_THERMAL_NONE;
	}
	for (unsigned c = 0; c < HOUJI_THERMAL_CONTROLLERS; ++c) {
		const unsigned limit = houji_thermal_sensor_count[c];
		for (unsigned s = 0; s < limit; ++s) {
			const int32_t v = mc[c][s];
			if (v == HOUJI_THERMAL_NONE) {
				continue;
			}
			const unsigned g = houji_thermal_group_of[c][s];
			if (g < HOUJI_TG_COUNT && (out[g] == HOUJI_THERMAL_NONE || v > out[g])) {
				out[g] = v;
			}
		}
	}
}

static inline uint32_t
houji_thermal_lut_khz(uint32_t entry)
{
	if (!(entry >> 30)) {
		return 0u;
	}
	return (entry & 0xffu) * (uint32_t)HOUJI_THERMAL_XO_KHZ;
}

/* LMH hardware limit attribution (same criteria as sheng: busy >= 90% and running < 80% voted). */
typedef struct {
	uint32_t busy;
	uint32_t limited;
	int32_t limited_min;
	int32_t limited_max;
	int64_t limited_sum;
	uint32_t limited_temp_n;
	uint32_t free_count;
	int32_t free_max;
	int64_t free_sum;
	uint32_t lowest_khz;
} HoujiThermalLimit;

static inline void
houji_thermal_limit_init(HoujiThermalLimit *l)
{
	l->busy = 0u;
	l->limited = 0u;
	l->limited_min = HOUJI_THERMAL_NONE;
	l->limited_max = HOUJI_THERMAL_NONE;
	l->limited_sum = 0;
	l->limited_temp_n = 0u;
	l->free_count = 0u;
	l->free_max = HOUJI_THERMAL_NONE;
	l->free_sum = 0;
	l->lowest_khz = 0u;
}

static inline void
houji_thermal_limit_add(HoujiThermalLimit *l, unsigned busy_permille,
    uint32_t running_khz, uint32_t voted_khz, int32_t temp_mc)
{
	if (!l || busy_permille < 900u || !voted_khz) {
		return;
	}
	++l->busy;
	const int is_limited = (uint64_t)running_khz * 5ULL < (uint64_t)voted_khz * 4ULL;
	if (is_limited) {
		++l->limited;
		if (running_khz && (!l->lowest_khz || running_khz < l->lowest_khz)) {
			l->lowest_khz = running_khz;
		}
		if (temp_mc != HOUJI_THERMAL_NONE) {
			if (l->limited_min == HOUJI_THERMAL_NONE || temp_mc < l->limited_min) {
				l->limited_min = temp_mc;
			}
			if (l->limited_max == HOUJI_THERMAL_NONE || temp_mc > l->limited_max) {
				l->limited_max = temp_mc;
			}
			l->limited_sum += temp_mc;
			++l->limited_temp_n;
		}
	} else if (temp_mc != HOUJI_THERMAL_NONE) {
		if (l->free_max == HOUJI_THERMAL_NONE || temp_mc > l->free_max) {
			l->free_max = temp_mc;
		}
		l->free_sum += temp_mc;
		++l->free_count;
	}
}

static inline int32_t
houji_thermal_limit_limited_mean(const HoujiThermalLimit *l)
{
	return (l && l->limited_temp_n) ? (int32_t)(l->limited_sum / (int64_t)l->limited_temp_n) : HOUJI_THERMAL_NONE;
}

static inline int32_t
houji_thermal_limit_free_mean(const HoujiThermalLimit *l)
{
	return (l && l->free_count) ? (int32_t)(l->free_sum / (int64_t)l->free_count) : HOUJI_THERMAL_NONE;
}

/* ---- Multi-domain hysteresis thermal pressure level (0..3 -> iOS 0/10/20/30) ---- */
enum {
	HOUJI_TL_NOMINAL = 0,
	HOUJI_TL_FAIR = 1,
	HOUJI_TL_SERIOUS = 2,
	HOUJI_TL_CRITICAL = 3,
};

enum {
	HOUJI_TL_IN_D0 = 0,
	HOUJI_TL_IN_D1 = 1,
	HOUJI_TL_IN_D2 = 2,
	HOUJI_TL_IN_D3 = 3,
	HOUJI_TL_IN_GPU = 4,
	HOUJI_TL_IN_BATT = 5,
	HOUJI_TL_INPUTS = 6,
};

static const char *const houji_thermal_level_name[4] = {
	"nominal", "fair", "serious", "critical"
};

static const char *const houji_thermal_driver_name[HOUJI_TL_INPUTS] = {
	"d0", "d1", "d2", "d3", "gpu", "batt"
};

typedef struct {
	uint8_t input_level[HOUJI_TL_INPUTS];
	uint8_t level;
	uint8_t driver;
	uint8_t rise_count;
} HoujiThermalLevelState;

static inline void
houji_thermal_level_init(HoujiThermalLevelState *st)
{
	for (unsigned i = 0; i < HOUJI_TL_INPUTS; ++i) {
		st->input_level[i] = 0u;
	}
	st->level = HOUJI_TL_NOMINAL;
	st->driver = 0u;
	st->rise_count = 0u;
}

static inline uint8_t
houji_thermal_hyst_step(uint8_t cur, int32_t mc, const int32_t trips[3], const int32_t hyst[3])
{
	/* Unreadable/missing sensor resets to nominal and never latches. */
	if (mc == HOUJI_THERMAL_NONE || !houji_tsens_valid_mc(mc)) {
		return 0u;
	}
	uint8_t l = cur > 3u ? 3u : cur;
	while (l < 3u && mc >= trips[l]) {
		++l;
	}
	while (l > 0u && mc <= trips[l - 1u] - hyst[l - 1u]) {
		--l;
	}
	return l;
}

static inline uint8_t
houji_thermal_level_step(HoujiThermalLevelState *st,
    const int32_t group_mc[HOUJI_TG_COUNT], int32_t batt_mc)
{
	/* boot71: SM8650 4nm die silicon routinely peaks 85-92 C during brief cool-chassis (30 C batt)
	 * Safari/App Library bursts (HW LMh begins at 95-100 C); keep batt/skin trips at 39/42/45 C. */
	static const int32_t kCpuTrips[3] = {93000, 98000, 103000};
	static const int32_t kCpuHyst[3]  = {6000, 6000, 6000};
	static const int32_t kGpuTrips[3] = {82000, 88000, 94000};
	static const int32_t kGpuHyst[3]  = {5000, 5000, 6000};
	static const int32_t kBatTrips[3] = {39000, 42000, 45000};
	static const int32_t kBatHyst[3]  = {1500, 1500, 1500};

	if (!st || !group_mc) {
		return HOUJI_TL_NOMINAL;
	}
	st->input_level[HOUJI_TL_IN_D0] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_D0], group_mc[HOUJI_TG_CPU_D0], kCpuTrips, kCpuHyst);
	st->input_level[HOUJI_TL_IN_D1] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_D1], group_mc[HOUJI_TG_CPU_D1], kCpuTrips, kCpuHyst);
	st->input_level[HOUJI_TL_IN_D2] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_D2], group_mc[HOUJI_TG_CPU_D2], kCpuTrips, kCpuHyst);
	st->input_level[HOUJI_TL_IN_D3] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_D3], group_mc[HOUJI_TG_CPU_D3], kCpuTrips, kCpuHyst);
	st->input_level[HOUJI_TL_IN_GPU] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_GPU], group_mc[HOUJI_TG_GPU], kGpuTrips, kGpuHyst);
	st->input_level[HOUJI_TL_IN_BATT] = houji_thermal_hyst_step(st->input_level[HOUJI_TL_IN_BATT], batt_mc, kBatTrips, kBatHyst);

	uint8_t best = 0u;
	uint8_t drv = 0u;
	for (unsigned i = 0; i < HOUJI_TL_INPUTS; ++i) {
		if (st->input_level[i] > best) {
			best = st->input_level[i];
			drv = (uint8_t)i;
		}
	}
	if (best > st->level && best < HOUJI_TL_CRITICAL) {
		/* Require 6 consecutive samples (~3 s) to rise to Fair/Serious so brief UI/app bursts never chatter. */
		if (++st->rise_count < 6u) {
			return st->level;
		}
		st->rise_count = 0u;
	} else {
		st->rise_count = 0u;
	}
	st->level = best;
	st->driver = drv;
	return best;
}

static inline unsigned
houji_thermal_ios_pressure(uint8_t level)
{
	switch (level) {
	case HOUJI_TL_FAIR:     return 10u;
	case HOUJI_TL_SERIOUS:  return 20u;
	case HOUJI_TL_CRITICAL: return 30u;
	default:                return 0u;
	}
}

/* ---- D22AP IOHID temperature sensor mapping ----
 * Calibrated against stock iOS 16.7.16 D22AP-Info.plist & thermalmonitord:
 *   BandMLBSkin = 0.50*TG0B + 0.50*TP4H - 0.8017 C (BandMLBHighHS: light=40,
 *   target=46, force0=49, force1=51, trap_load=53; BandMLBLowHS: target=43).
 *   Target BandMLBSkin by pressure level:
 *     0 (Nominal)  -> min(TG0B, 37.0 C)  (pressure 0, zero PID dimming)
 *     1 (Fair)     -> 41.8 C             (> 40 light, < 43 LowHS -> pressure 10, zero dimming)
 *     2 (Serious)  -> 47.6 C             (> 46 target, < 49 force0 -> pressure 20)
 *     3 (Critical) -> 50.2 C             (> 49 force0 -> forcedThermalLevel0=10 -> pressure 30,
 *                                         2.8 C below 53 C lockscreen trap!)
 *   All non-BandMLB ambient/board sensors (TP1A/TP2C/TP3R/TQ0Q/TP0Z/mic1/mic2/Tarc/TG0V)
 *   stay clamped <= 35.0 C so BCMLBSkin/BandCharger/BandRadioSkin/CGRearCam/CGDisplay/BCArc
 *   never independently trip or approach their trap thresholds even at TG0B = 45 C.
 */
enum {
	HOUJI_D22_TG0B = 0,
	HOUJI_D22_TP4H,
	HOUJI_D22_PMU_COOL,
	HOUJI_D22_PMU_JUNC,
	HOUJI_D22_DIE_D0,
	HOUJI_D22_DIE_D1,
	HOUJI_D22_DIE_D2,
	HOUJI_D22_DIE_GPU,
	HOUJI_D22_DIE_D3,
	HOUJI_D22_DIE_CPUSS,
	HOUJI_D22_DIE_CPUMAX,
	HOUJI_D22_NAND,
	HOUJI_D22_KIND_COUNT
};

static inline int32_t
houji_clamp_mc(int32_t v, int32_t lo, int32_t hi)
{
	if (v < lo) {
		return lo;
	}
	if (v > hi) {
		return hi;
	}
	return v;
}

static inline int32_t
houji_thermal_d22_tg0b_mc(int32_t batt_mc)
{
	if (batt_mc == HOUJI_THERMAL_NONE || !houji_tsens_valid_mc(batt_mc)) {
		return 32000;
	}
	return houji_clamp_mc(batt_mc, 20000, 45000);
}

static inline int32_t
houji_thermal_d22_tp4h_mc(int32_t tg0b_mc, uint8_t level)
{
	int32_t target = tg0b_mc < 37000 ? tg0b_mc : 37000;
	if (level == HOUJI_TL_FAIR) {
		target = 41800;
	} else if (level == HOUJI_TL_SERIOUS) {
		target = 47600;
	} else if (level >= HOUJI_TL_CRITICAL) {
		target = 50200;
	}
	const int32_t tp4h = 2 * (target + 802) - tg0b_mc;
	return houji_clamp_mc(tp4h, 20000, 90000);
}

static inline int32_t
houji_thermal_d22_die_mc(int32_t raw_mc)
{
	if (raw_mc == HOUJI_THERMAL_NONE || !houji_tsens_valid_mc(raw_mc)) {
		return 35000;
	}
	return houji_clamp_mc(raw_mc, 15000, 120000);
}

static inline int32_t
houji_thermal_d22_sensor_mc(unsigned kind,
    const int32_t group_mc[HOUJI_TG_COUNT], int32_t batt_mc, uint8_t level)
{
	const int32_t tg0b = houji_thermal_d22_tg0b_mc(batt_mc);
	switch (kind) {
	case HOUJI_D22_TG0B:
		return tg0b;
	case HOUJI_D22_TP4H:
		return houji_thermal_d22_tp4h_mc(tg0b, level);
	case HOUJI_D22_PMU_COOL:
		return houji_clamp_mc(tg0b < 35000 ? tg0b : 35000, 20000, 35000);
	case HOUJI_D22_PMU_JUNC: {
		const int32_t cpuss = group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPUSS]) : 35000;
		return houji_clamp_mc(cpuss > tg0b ? cpuss : tg0b, 20000, 110000);
	}
	case HOUJI_D22_DIE_D0:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPU_D0]) : 35000;
	case HOUJI_D22_DIE_D1:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPU_D1]) : 35000;
	case HOUJI_D22_DIE_D2:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPU_D2]) : 35000;
	case HOUJI_D22_DIE_GPU:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_GPU]) : 35000;
	case HOUJI_D22_DIE_D3:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPU_D3]) : 35000;
	case HOUJI_D22_DIE_CPUSS:
		return group_mc ? houji_thermal_d22_die_mc(group_mc[HOUJI_TG_CPUSS]) : 35000;
	case HOUJI_D22_DIE_CPUMAX: {
		if (!group_mc) {
			return 35000;
		}
		int32_t hi = HOUJI_THERMAL_NONE;
		for (unsigned d = 0; d < 4u; ++d) {
			const int32_t v = group_mc[HOUJI_TG_CPU_D0 + d];
			if (v != HOUJI_THERMAL_NONE && (hi == HOUJI_THERMAL_NONE || v > hi)) {
				hi = v;
			}
		}
		return houji_thermal_d22_die_mc(hi);
	}
	case HOUJI_D22_NAND:
		return group_mc ? houji_clamp_mc(houji_thermal_d22_die_mc(group_mc[HOUJI_TG_OTHER]), 20000, 80000) : 35000;
	default:
		return 32000;
	}
}

/* ---- Integer-only log row formatters ---- */
static inline unsigned
houji_thermal_append(char *buf, unsigned size, unsigned pos, const char *fmt, ...)
{
	if (!buf || !size || pos >= size) {
		return pos;
	}
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(buf + pos, size - pos, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return pos;
	}
	const unsigned next = pos + (unsigned)n;
	return next < size ? next : size - 1u;
}

static inline unsigned
houji_thermal_append_mc(char *buf, unsigned size, unsigned pos, int32_t mc)
{
	if (mc == HOUJI_THERMAL_NONE) {
		return houji_thermal_append(buf, size, pos, "-");
	}
	const int neg = mc < 0;
	const int32_t a = neg ? -mc : mc;
	const int32_t whole = a / 1000;
	const int32_t tenth = (a % 1000) / 100;
	return houji_thermal_append(buf, size, pos, "%s%d.%d", neg ? "-" : "", (int)whole, (int)tenth);
}

static inline unsigned
houji_thermal_row_groups(char *buf, unsigned size, uint32_t samples,
    const int32_t now[HOUJI_TG_COUNT], const int32_t peak[HOUJI_TG_COUNT], int32_t batt_mc)
{
	unsigned p = houji_thermal_append(buf, size, 0u, "HOUJI-THERMAL: n=%u", (unsigned)samples);
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		if (g == HOUJI_TG_UNNAMED && now[g] == HOUJI_THERMAL_NONE && peak[g] == HOUJI_THERMAL_NONE) {
			continue;
		}
		p = houji_thermal_append(buf, size, p, " %s=", houji_thermal_group_name[g]);
		p = houji_thermal_append_mc(buf, size, p, now[g]);
		p = houji_thermal_append(buf, size, p, "/");
		p = houji_thermal_append_mc(buf, size, p, peak[g]);
	}
	p = houji_thermal_append(buf, size, p, " batt=");
	p = houji_thermal_append_mc(buf, size, p, batt_mc);
	return p;
}

static inline unsigned
houji_thermal_row_lmh(char *buf, unsigned size,
    const uint32_t running_khz[HOUJI_THERMAL_DOMAINS],
    const uint32_t voted_khz[HOUJI_THERMAL_DOMAINS],
    const uint32_t ctrl[HOUJI_THERMAL_DOMAINS],
    const uint8_t pending[HOUJI_THERMAL_DOMAINS])
{
	unsigned p = houji_thermal_append(buf, size, 0u, "HOUJI-THERMAL-LMH:");
	for (unsigned d = 0; d < HOUJI_THERMAL_DOMAINS; ++d) {
		p = houji_thermal_append(buf, size, p, " d%u=%u/%uMHz(c=%x,irq=%u)",
		    d, (unsigned)(running_khz[d] / 1000u), (unsigned)(voted_khz[d] / 1000u),
		    (unsigned)ctrl[d], (unsigned)pending[d]);
	}
	return p;
}

static inline unsigned
houji_thermal_row_limit(char *buf, unsigned size, const HoujiThermalLimit lim[HOUJI_THERMAL_DOMAINS])
{
	unsigned p = houji_thermal_append(buf, size, 0u, "HOUJI-THERMAL-LIMIT:");
	for (unsigned d = 0; d < HOUJI_THERMAL_DOMAINS; ++d) {
		p = houji_thermal_append(buf, size, p, " d%u=%u/%u(",
		    d, (unsigned)lim[d].limited, (unsigned)lim[d].busy);
		p = houji_thermal_append_mc(buf, size, p, lim[d].limited_min);
		p = houji_thermal_append(buf, size, p, "/");
		p = houji_thermal_append_mc(buf, size, p, houji_thermal_limit_limited_mean(&lim[d]));
		p = houji_thermal_append(buf, size, p, "/");
		p = houji_thermal_append_mc(buf, size, p, lim[d].limited_max);
		p = houji_thermal_append(buf, size, p, " free=");
		p = houji_thermal_append_mc(buf, size, p, houji_thermal_limit_free_mean(&lim[d]));
		p = houji_thermal_append(buf, size, p, " lo=%uMHz)", (unsigned)(lim[d].lowest_khz / 1000u));
	}
	return p;
}

#ifdef __cplusplus
}
#endif

#endif /* HOUJI_THERMAL_PROBE_H */
