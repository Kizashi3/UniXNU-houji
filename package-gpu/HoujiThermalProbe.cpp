// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8650 (houji) read-only TSENS v2 + 4-domain EPSS LMH telemetry, hysteresis
// thermal pressure level, and lock-free D22AP sensor snapshot publisher.
//
// Boot-args:
//   houji_thermal_probe=<0|1>  default 1 (0 disables background probe; sensors fall back to 32-35 C)
//   houji_thermal_ms=<ms>      default 500 (sampling interval, clamped 50..10000 ms)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <stddef.h>

extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
void thread_deallocate(thread_t thread);
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
uint64_t houji_cpu_idle_mach(int cpu);
int houji_panel_is_blank(void);
int32_t houji_battery_temperature_mc(void);
void houji_thermal_hid_stats(uint32_t *published, uint64_t *reads);
void houji_thermal_probe_start(void);
int32_t houji_thermal_d22_read_mc(unsigned kind);
unsigned houji_thermal_pressure_level(void);
}

#include "HoujiThermalProbe.h"

namespace {

struct MmioWindow {
	IOMemoryMap *map;
	uintptr_t va;
};

MmioWindow gTm[HOUJI_THERMAL_CONTROLLERS];
MmioWindow gSrot[HOUJI_THERMAL_CONTROLLERS];
MmioWindow gEpss[HOUJI_THERMAL_DOMAINS];
MmioWindow gGicd;

uint32_t gSrotVersion[HOUJI_THERMAL_CONTROLLERS];
uint32_t gSrotCtrl[HOUJI_THERMAL_CONTROLLERS];

int32_t gRawMc[HOUJI_THERMAL_CONTROLLERS][HOUJI_THERMAL_SENSORS];
int32_t gGroupNow[HOUJI_TG_COUNT];
int32_t gGroupPeak[HOUJI_TG_COUNT];

uint32_t gLmhRunning[HOUJI_THERMAL_DOMAINS];
uint32_t gLmhVoted[HOUJI_THERMAL_DOMAINS];
uint32_t gLmhCtrl[HOUJI_THERMAL_DOMAINS];
uint8_t gLmhPending[HOUJI_THERMAL_DOMAINS];
HoujiThermalLimit gLimit[HOUJI_THERMAL_DOMAINS];

HoujiThermalLevelState gLevelState;

// Lock-free atomic snapshot read by HoujiThermalSensorService::copyEvent().
int32_t gD22Snapshot[HOUJI_D22_KIND_COUNT];
uint32_t gPressureLevel = HOUJI_TL_NOMINAL;
uint64_t gCpuBusySum[8];
uint32_t gCpuBusyCount = 0u;

uint32_t gStarted = 0;
uint32_t gPeriodMs = 500u;

uint64_t
nowNs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

bool
mapReadOnly(MmioWindow &w, uint64_t phys, uint64_t size)
{
	IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
	if (!m) {
		return false;
	}
	w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
	m->release();
	w.va = w.map ? w.map->getVirtualAddress() : 0;
	return w.va != 0;
}

uint32_t
rd32(const MmioWindow &w, uint32_t off)
{
	const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(w.va + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

void
initDefaults()
{
	for (unsigned c = 0; c < HOUJI_THERMAL_CONTROLLERS; ++c) {
		for (unsigned s = 0; s < HOUJI_THERMAL_SENSORS; ++s) {
			gRawMc[c][s] = HOUJI_THERMAL_NONE;
		}
	}
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		gGroupNow[g] = HOUJI_THERMAL_NONE;
		gGroupPeak[g] = HOUJI_THERMAL_NONE;
	}
	for (unsigned d = 0; d < HOUJI_THERMAL_DOMAINS; ++d) {
		houji_thermal_limit_init(&gLimit[d]);
		gLmhRunning[d] = 0u;
		gLmhVoted[d] = 0u;
		gLmhCtrl[d] = 0u;
		gLmhPending[d] = 2u;
	}
	houji_thermal_level_init(&gLevelState);
	for (unsigned k = 0; k < HOUJI_D22_KIND_COUNT; ++k) {
		const int32_t v = houji_thermal_d22_sensor_mc(k, gGroupNow, HOUJI_THERMAL_NONE, HOUJI_TL_NOMINAL);
		__atomic_store_n(&gD22Snapshot[k], v, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&gPressureLevel, HOUJI_TL_NOMINAL, __ATOMIC_RELEASE);
}

void
sampleTemperatures()
{
	for (unsigned c = 0; c < HOUJI_THERMAL_CONTROLLERS; ++c) {
		if (!gTm[c].va) {
			continue;
		}
		const uint32_t ctrl = gSrot[c].va ? rd32(gSrot[c], HOUJI_THERMAL_SROT_CTRL) : 0xffffffffu;
		gSrotCtrl[c] = ctrl;
		const bool ctrlEn = (ctrl & HOUJI_THERMAL_CTRL_ENABLE) != 0u;
		const unsigned count = houji_thermal_sensor_count[c];
		for (unsigned s = 0; s < count; ++s) {
			if (!ctrlEn || !(ctrl & (1u << (HOUJI_THERMAL_CTRL_SENSOR_SHIFT + s)))) {
				gRawMc[c][s] = HOUJI_THERMAL_NONE;
				continue;
			}
			uint32_t tries[HOUJI_THERMAL_READ_TRIES];
			unsigned got = 0;
			for (unsigned t = 0; t < HOUJI_THERMAL_READ_TRIES; ++t) {
				tries[got++] = rd32(gTm[c], HOUJI_THERMAL_TM_STATUS + 4u * s);
				if (tries[got - 1u] & HOUJI_THERMAL_STATUS_VALID) {
					break;
				}
				IODelay(2);
			}
			int32_t mc = HOUJI_THERMAL_NONE;
			if (houji_tsens_pick(tries, got, &mc)) {
				gRawMc[c][s] = mc;
			} else {
				gRawMc[c][s] = HOUJI_THERMAL_NONE;
			}
		}
	}
	houji_tsens_groups(gRawMc, gGroupNow);
	for (unsigned g = 0; g < HOUJI_TG_COUNT; ++g) {
		if (gGroupNow[g] != HOUJI_THERMAL_NONE &&
		    (gGroupPeak[g] == HOUJI_THERMAL_NONE || gGroupNow[g] > gGroupPeak[g])) {
			gGroupPeak[g] = gGroupNow[g];
		}
	}
}

void
sampleLmh(const unsigned busy[HOUJI_THERMAL_DOMAINS], bool measured)
{
	for (unsigned d = 0; d < HOUJI_THERMAL_DOMAINS; ++d) {
		if (!gEpss[d].va) {
			continue;
		}
		const uint32_t enable = rd32(gEpss[d], HOUJI_THERMAL_EPSS_ENABLE) & 1u;
		const uint32_t ctrl = rd32(gEpss[d], HOUJI_THERMAL_EPSS_DCVS_CTRL);
		const uint32_t running = (rd32(gEpss[d], HOUJI_THERMAL_EPSS_DOMAIN_STATE) & 0xffu) * HOUJI_THERMAL_XO_KHZ;
		uint32_t voted = 0u;
		const unsigned rows = (ctrl & 1u) ? houji_thermal_domain_cpus[d] : 1u;
		for (unsigned i = 0; i < rows; ++i) {
			const uint32_t idx = rd32(gEpss[d], HOUJI_THERMAL_EPSS_PERF_STATE + 4u * i);
			if (idx >= HOUJI_THERMAL_LUT_ENTRIES) {
				continue;
			}
			const uint32_t khz = houji_thermal_lut_khz(rd32(gEpss[d], HOUJI_THERMAL_EPSS_FREQ_LUT + 4u * idx));
			if (khz > voted) {
				voted = khz;
			}
		}
		gLmhRunning[d] = running;
		gLmhVoted[d] = voted;
		gLmhCtrl[d] = ctrl;
		if (gGicd.va) {
			const uint32_t reg = houji_thermal_spi_pending_reg(houji_thermal_limit_spi[d]);
			const uint32_t bit = houji_thermal_spi_pending_bit(houji_thermal_limit_spi[d]);
			gLmhPending[d] = (uint8_t)((rd32(gGicd, reg) >> bit) & 1u);
		} else {
			gLmhPending[d] = 2u;
		}
		if (enable && measured) {
			houji_thermal_limit_add(&gLimit[d], busy[d], running, voted, gGroupNow[HOUJI_TG_CPU_D0 + d]);
		}
	}
}

void
publishSnapshot(int32_t battMc, uint8_t level)
{
	for (unsigned k = 0; k < HOUJI_D22_KIND_COUNT; ++k) {
		const int32_t v = houji_thermal_d22_sensor_mc(k, gGroupNow, battMc, level);
		__atomic_store_n(&gD22Snapshot[k], v, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&gPressureLevel, (uint32_t)level, __ATOMIC_RELEASE);
}

void
logReport(uint32_t samples, int32_t battMc, bool includeLmh)
{
	char line[384];
	houji_thermal_row_groups(line, sizeof(line), samples, gGroupNow, gGroupPeak, battMc);
	IOLog("%s\n", line);

	uint32_t hidPub = 0;
	uint64_t hidRd = 0;
	houji_thermal_hid_stats(&hidPub, &hidRd);
	const int32_t tg0b = __atomic_load_n(&gD22Snapshot[HOUJI_D22_TG0B], __ATOMIC_ACQUIRE);
	const int32_t tp4h = __atomic_load_n(&gD22Snapshot[HOUJI_D22_TP4H], __ATOMIC_ACQUIRE);
	const int32_t bandMlb = (tg0b + tp4h) / 2 - 802;
	const uint8_t lvl = gLevelState.level;
	const uint8_t drv = gLevelState.driver < HOUJI_TL_INPUTS ? gLevelState.driver : 0u;
	IOLog("HOUJI-THERMAL-LEVEL: lvl=%u(%s) pressure=%u drv=%s hid-pub=%u hid-rd=%llu "
	      "tg0b=%d.%d tp4h=%d.%d bandmlb=%d.%d\n",
	    (unsigned)lvl, houji_thermal_level_name[lvl & 3u], houji_thermal_ios_pressure(lvl),
	    houji_thermal_driver_name[drv], (unsigned)hidPub, (unsigned long long)hidRd,
	    (int)(tg0b / 1000), (int)((tg0b >= 0 ? tg0b : -tg0b) % 1000 / 100),
	    (int)(tp4h / 1000), (int)((tp4h >= 0 ? tp4h : -tp4h) % 1000 / 100),
	    (int)(bandMlb / 1000), (int)((bandMlb >= 0 ? bandMlb : -bandMlb) % 1000 / 100));

	if (includeLmh) {
		houji_thermal_row_lmh(line, sizeof(line), gLmhRunning, gLmhVoted, gLmhCtrl, gLmhPending);
		IOLog("%s\n", line);
		houji_thermal_row_limit(line, sizeof(line), gLimit);
		IOLog("%s\n", line);
		if (gCpuBusyCount > 0u) {
			const uint64_t d = gCpuBusyCount;
			IOLog("HOUJI-THERMAL-CPU: busy-permille c0=%u c1=%u c2=%u c3=%u c4=%u c5=%u c6=%u c7=%u (n=%u)\n",
			    (unsigned)(gCpuBusySum[0] / d), (unsigned)(gCpuBusySum[1] / d),
			    (unsigned)(gCpuBusySum[2] / d), (unsigned)(gCpuBusySum[3] / d),
			    (unsigned)(gCpuBusySum[4] / d), (unsigned)(gCpuBusySum[5] / d),
			    (unsigned)(gCpuBusySum[6] / d), (unsigned)(gCpuBusySum[7] / d),
			    (unsigned)gCpuBusyCount);
			for (unsigned c = 0; c < 8u; ++c) {
				gCpuBusySum[c] = 0ULL;
			}
			gCpuBusyCount = 0u;
		}
	}
}

void
worker(void *, wait_result_t)
{
	for (unsigned c = 0; c < HOUJI_THERMAL_CONTROLLERS; ++c) {
		mapReadOnly(gTm[c], houji_thermal_tm_base[c], HOUJI_THERMAL_WINDOW);
		if (mapReadOnly(gSrot[c], houji_thermal_srot_base[c], HOUJI_THERMAL_WINDOW)) {
			gSrotVersion[c] = rd32(gSrot[c], HOUJI_THERMAL_SROT_VERSION);
			gSrotCtrl[c] = rd32(gSrot[c], HOUJI_THERMAL_SROT_CTRL);
		}
	}
	for (unsigned d = 0; d < HOUJI_THERMAL_DOMAINS; ++d) {
		mapReadOnly(gEpss[d], houji_thermal_epss_base[d], HOUJI_THERMAL_WINDOW);
	}
	mapReadOnly(gGicd, HOUJI_THERMAL_GICD_BASE, HOUJI_THERMAL_WINDOW);

	IOLog("HOUJI-THERMAL-INIT: srot=0x%x/0x%x/0x%x ctrl=0x%x/0x%x/0x%x gicd=%u period=%ums\n",
	    (unsigned)gSrotVersion[0], (unsigned)gSrotVersion[1], (unsigned)gSrotVersion[2],
	    (unsigned)gSrotCtrl[0], (unsigned)gSrotCtrl[1], (unsigned)gSrotCtrl[2],
	    gGicd.va ? 1u : 0u, (unsigned)gPeriodMs);

	uint64_t lastAbs = mach_absolute_time();
	uint64_t lastReportNs = nowNs();
	uint64_t prevIdle[8] = {};
	for (unsigned c = 0; c < 8u; ++c) {
		prevIdle[c] = houji_cpu_idle_mach((int)c);
	}

	uint8_t prevLevel = HOUJI_TL_NOMINAL;
	for (uint32_t sample = 0;; ++sample) {
		const uint64_t nowAbs = mach_absolute_time();
		const uint64_t dt = nowAbs - lastAbs;
		lastAbs = nowAbs;

		unsigned busy[HOUJI_THERMAL_DOMAINS] = {};
		const bool measured = (sample > 0u && dt > 0u);
		if (measured) {
			for (unsigned c = 0; c < 8u; ++c) {
				const uint64_t v = houji_cpu_idle_mach((int)c);
				const uint64_t old = prevIdle[c];
				prevIdle[c] = v;
				if (v == ~0ULL || old == ~0ULL || v < old) {
					continue;
				}
				const uint64_t di = v - old;
				const unsigned b = di >= dt ? 0u : (unsigned)((dt - di) * 1000ULL / dt);
				gCpuBusySum[c] += b;
				const unsigned dom = houji_thermal_cpu_domain[c];
				if (b > busy[dom]) {
					busy[dom] = b;
				}
			}
			++gCpuBusyCount;
		}

		sampleTemperatures();
		sampleLmh(busy, measured);
		const int32_t battMc = houji_battery_temperature_mc();
		const uint8_t level = houji_thermal_level_step(&gLevelState, gGroupNow, battMc);
		publishSnapshot(battMc, level);

		const uint64_t curNs = nowNs();
		const bool periodic = (sample == 0u) || (curNs >= lastReportNs && curNs - lastReportNs >= 30000000000ULL);
		if (periodic || level != prevLevel) {
			if (periodic) {
				lastReportNs = curNs;
			}
			prevLevel = level;
			logReport(sample + 1u, battMc, periodic);
		}
		IOSleep((houji_panel_is_blank() && level == HOUJI_TL_NOMINAL) ? (gPeriodMs * 4u) : gPeriodMs);
	}
}

} // namespace

extern "C" {

void
houji_thermal_probe_start(void)
{
	if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
		return;
	}
	initDefaults();
	unsigned enabled = 1u;
	PE_parse_boot_argn("houji_thermal_probe", &enabled, sizeof(enabled));
	if (!enabled) {
		IOLog("HOUJI-THERMAL-INIT: disabled by houji_thermal_probe=0\n");
		return;
	}
	unsigned period = 500u;
	if (PE_parse_boot_argn("houji_thermal_ms", &period, sizeof(period))) {
		if (period < 50u) {
			period = 50u;
		} else if (period > 10000u) {
			period = 10000u;
		}
		gPeriodMs = period;
	}
	thread_t t = nullptr;
	if (kernel_thread_start_priority(worker, nullptr, 31, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		IOLog("HOUJI-THERMAL-INIT: worker thread failed to start\n");
	}
}

int32_t
houji_thermal_d22_read_mc(unsigned kind)
{
	if (kind >= HOUJI_D22_KIND_COUNT) {
		return 32000;
	}
	if (!__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE)) {
		return houji_thermal_d22_sensor_mc(kind, nullptr, HOUJI_THERMAL_NONE, HOUJI_TL_NOMINAL);
	}
	return __atomic_load_n(&gD22Snapshot[kind], __ATOMIC_ACQUIRE);
}

unsigned
houji_thermal_pressure_level(void)
{
	return (unsigned)__atomic_load_n(&gPressureLevel, __ATOMIC_ACQUIRE);
}

} // extern "C"
