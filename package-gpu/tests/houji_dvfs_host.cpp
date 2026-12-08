// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for HoujiThermalPolicy.h, HoujiGpuPolicy.h, and HoujiDvfsPolicy.h (p3u).
#include <cassert>
#include <cstdio>
#include <cstdint>

#include "../HoujiThermalPolicy.h"
#include "../HoujiGpuPolicy.h"
#include "../HoujiDvfsPolicy.h"

static void
test_thermal_policy_tiers()
{
	HoujiThermalPolicy p = {};
	const unsigned levels = 32u;
	const int trip = 780; /* 78.0 C CPU warm trip */

	/* Cool start admits full range */
	assert(houjiThermalChoose(&p, levels, true, 650, trip) == levels);

	/* Warm zone (78..83.9 C): -1 OPP per 2 samples, floored at warmFloor = (32*6+9)/10 = 20 */
	assert(houjiThermalChoose(&p, levels, true, 790, trip) == 32u); /* warm=1 */
	assert(houjiThermalChoose(&p, levels, true, 790, trip) == 31u); /* warm=2 -> -1 */
	for (int i = 0; i < 40; ++i) {
		houjiThermalChoose(&p, levels, true, 820, trip);
	}
	assert(p.cap == 20u); /* Must NOT throttle below warmFloor (~60%) in warm zone! */

	/* Hot zone (>= 84 C): -2 OPPs per 100 ms sample, breaks below warmFloor */
	assert(houjiThermalChoose(&p, levels, true, 850, trip) == 18u);
	assert(houjiThermalChoose(&p, levels, true, 850, trip) == 16u);

	/* Critical zone (>= 90 C): -4 OPPs per 100 ms sample */
	assert(houjiThermalChoose(&p, levels, true, 910, trip) == 12u);
	assert(houjiThermalChoose(&p, levels, true, 910, trip) == 8u);

	/* Hysteresis band (74..77.9 C): holds steady, no bounce */
	for (int i = 0; i < 20; ++i) {
		assert(houjiThermalChoose(&p, levels, true, 760, trip) == 8u);
	}

	/* Cool (< 74 C): +1 OPP per 8 samples (800 ms) */
	for (int i = 0; i < 7; ++i) {
		assert(houjiThermalChoose(&p, levels, true, 720, trip) == 8u);
	}
	assert(houjiThermalChoose(&p, levels, true, 720, trip) == 9u);

	/* Emergency (>= 105 C): immediate floor (1) */
	assert(houjiThermalChoose(&p, levels, true, 1050, trip) == 1u);

	/* Invalid sensor: fail-safe to lowest OPP (1) */
	p = {};
	assert(houjiThermalChoose(&p, levels, false, 500, trip) == 1u);
	assert(p.limited);
}

static void
test_gpu_no_903_trap_and_120hz_burst()
{
	/* 1) Escape 903 MHz trap under 50% sustained load (p3q pinned at 903 MHz here!) */
	HoujiGpuGovernorPolicy p = {};
	unsigned lvl = 12u; /* 903 MHz */
	for (int t = 0; t < 20; ++t) {
		lvl = houjiGpuChoose(&p, lvl, 12u, 500u, 1u, 1u, 0u, 1u);
	}
	/* Must have escaped 903 MHz and settled in 422-680 MHz efficiency range (not pinned at 903!) */
	assert(lvl <= 8u && lvl >= 4u);

	/* 2) Escape 903 MHz quickly (within 6 ticks = 120 ms) when load drops to 30% */
	p = {};
	lvl = 12u;
	for (int t = 0; t < 6; ++t) {
		lvl = houjiGpuChoose(&p, lvl, 12u, 300u, 1u, 0u, 0u, 0u);
	}
	assert(lvl <= 8u); /* 903 -> 770 -> 680 in <= 6 ticks! */

	/* 3) Heavy 120Hz blur (busy >= 90%) hits 903 MHz in 1 tick (20 ms)! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 910u, 1u, 1u, 0u, 1u);
	assert(lvl == 12u);

	/* 4) Queued >= 2 & busy >= 80% hits 903 MHz in 1 tick! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 820u, 1u, 1u, 0u, 2u);
	assert(lvl == 12u);

	/* 5) Burst (busy >= 78%) jumps to at least 680 MHz (level 8) in 1 tick! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 790u, 1u, 1u, 0u, 1u);
	assert(lvl >= 8u);

	/* 6) Idle drops to 231 MHz quickly (quiet=6 ticks + downshift) AND quiet advances past 8 for bw=0! */
	p = {};
	lvl = 8u;
	for (int t = 0; t < 14; ++t) {
		lvl = houjiGpuChoose(&p, lvl, 12u, 0u, 0u, 0u, 0u, 0u);
	}
	assert(lvl == 1u);
	assert(p.quiet >= 8u);
}

static void
test_cpu_dvfs_policy()
{
	/* Simulated big/prime LUT: 600 MHz .. 3300 MHz (10 steps) */
	const uint32_t khz[10] = {600000, 900000, 1200000, 1500000, 1800000, 2100000, 2400000, 2700000, 3000000, 3300000};
	unsigned quiet = 0u;
	/* Active touch + frame on A720 -> 45% floor (1485 MHz -> idx 3 = 1500 MHz) */
	unsigned fl = houjiDvfsInteractiveFloor(khz, 10u, 250u, true, true, true, &quiet);
	assert(fl == 3u && quiet == 0u);

	/* Passive frame (touch=0, busy=250 >= 150) on A720 -> 30% floor (990 MHz -> idx 2 = 1200 MHz) */
	fl = houjiDvfsInteractiveFloor(khz, 10u, 250u, true, false, true, &quiet);
	assert(fl == 2u);

	/* Passive frame with tiny blip (touch=0, busy=80 < 150) -> no forced floor! */
	fl = houjiDvfsInteractiveFloor(khz, 10u, 80u, true, false, true, &quiet);
	assert(fl == 0u);

	/* Touch-only on A720 -> 40% floor (1320 MHz -> idx 3 = 1500 MHz) */
	fl = houjiDvfsInteractiveFloor(khz, 10u, 250u, true, true, false, &quiet);
	assert(fl == 3u);

	/* E-core active touch+frame -> 30% floor; passive frame (touch=0) -> 0% floor */
	const uint32_t ekhz[6] = {400000, 700000, 1000000, 1400000, 1800000, 2200000};
	unsigned eq = 0u;
	assert(houjiDvfsInteractiveFloor(ekhz, 6u, 200u, false, true, true, &eq) == 1u); /* 30% of 2200 = 660 -> 700 */
	assert(houjiDvfsInteractiveFloor(ekhz, 6u, 200u, false, false, true, &eq) == 0u);

	/* Releases floor after 4 quiet samples (80 ms) */
	for (int i = 0; i < 4; ++i) {
		fl = houjiDvfsInteractiveFloor(khz, 10u, 50u, true, true, true, &quiet);
	}
	assert(fl == 0u && quiet == 4u);

	/* Interactive burst >= 880 jumps to max turbo immediately; 800 scales proportionally */
	unsigned low = 0u;
	assert(houjiDvfsChoose(khz, 10u, 4u, 890u, 3u, &low) == 9u);
	assert(houjiDvfsChoose(khz, 10u, 4u, 800u, 3u, &low) < 9u);

	/* Brisk downshift: hold=1 when idle, hold=2 when interactive */
	low = 0u;
	assert(houjiDvfsChoose(khz, 10u, 8u, 100u, 0u, &low) < 8u);  /* low=1 -> drops! */
	low = 0u;
	assert(houjiDvfsChoose(khz, 10u, 8u, 100u, 2u, &low) == 8u); /* low=1 */
	assert(houjiDvfsChoose(khz, 10u, 8u, 100u, 2u, &low) < 8u);  /* low=2 -> drops! */

	/* Cortex-X4 prime gate (p3x-12): skip forced floor on light/medium load; engage on heavy load */
	unsigned pq = 0u;
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 250u, true, true, true, true, &pq) == 0u);
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 320u, true, true, true, true, &pq) == 3u);
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 320u, true, true, false, true, &pq) == 0u);
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 420u, true, true, false, true, &pq) == 3u);
}

int
main()
{
	test_thermal_policy_tiers();
	test_gpu_no_903_trap_and_120hz_burst();
	test_cpu_dvfs_policy();
	std::printf("houji_dvfs_host: ALL TESTS PASSED\n");
	return 0;
}
