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
	/* Must have escaped 903 MHz and settled in 578-720 MHz range (not pinned at 903!) */
	assert(lvl <= 9u && lvl >= 5u);

	/* 2) Escape 903 MHz quickly (within 6 ticks = 120 ms) when load drops to 30% */
	p = {};
	lvl = 12u;
	for (int t = 0; t < 6; ++t) {
		lvl = houjiGpuChoose(&p, lvl, 12u, 300u, 1u, 0u, 0u, 0u);
	}
	assert(lvl <= 8u); /* 903 -> 770 -> 680 in <= 6 ticks! */

	/* 3) Heavy 120Hz blur (busy >= 86%) hits 903 MHz in 1 tick (20 ms)! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 880u, 1u, 1u, 0u, 1u);
	assert(lvl == 12u);

	/* 4) Queued >= 2 & busy >= 68% hits 903 MHz in 1 tick! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 700u, 1u, 1u, 0u, 2u);
	assert(lvl == 12u);

	/* 5) Burst (busy >= 72%) jumps to at least 720 MHz (level 9) in 1 tick! */
	p = {};
	lvl = houjiGpuChoose(&p, 5u, 12u, 740u, 1u, 1u, 0u, 1u);
	assert(lvl >= 9u);

	/* 6) Idle drops to 231 MHz quickly (quiet=6 ticks + downshift) AND quiet advances past 10 for bw=0! */
	p = {};
	lvl = 8u;
	for (int t = 0; t < 16; ++t) {
		lvl = houjiGpuChoose(&p, lvl, 12u, 0u, 0u, 0u, 0u, 0u);
	}
	assert(lvl == 1u);
	assert(p.quiet >= 10u);
}

static void
test_cpu_dvfs_policy()
{
	/* Simulated X4 prime LUT: 600 MHz .. 3300 MHz (10 steps) */
	const uint32_t khz[10] = {600000, 900000, 1200000, 1500000, 1800000, 2100000, 2400000, 2700000, 3000000, 3300000};
	unsigned quiet = 0u;
	/* Active frame on big/prime -> 50% floor (1650 MHz -> idx 4 = 1800 MHz) */
	unsigned fl = houjiDvfsInteractiveFloor(khz, 10u, 250u, true, false, true, &quiet);
	assert(fl == 4u && quiet == 0u);

	/* Touch-only on big/prime -> 45% floor (1485 MHz -> idx 3 = 1500 MHz) */
	fl = houjiDvfsInteractiveFloor(khz, 10u, 250u, true, true, false, &quiet);
	assert(fl == 3u);

	/* E-core active frame -> 35% floor */
	const uint32_t ekhz[6] = {400000, 700000, 1000000, 1400000, 1800000, 2200000};
	unsigned eq = 0u;
	assert(houjiDvfsInteractiveFloor(ekhz, 6u, 200u, false, true, true, &eq) == 2u); /* 35% of 2200 = 770 -> 1000 */

	/* Releases floor after 8 quiet samples (160 ms) */
	for (int i = 0; i < 8; ++i) {
		fl = houjiDvfsInteractiveFloor(khz, 10u, 50u, true, true, true, &quiet);
	}
	assert(fl == 0u && quiet == 8u);

	/* Interactive burst >= 840 jumps to max turbo immediately; 800 scales proportionally */
	unsigned low = 0u;
	assert(houjiDvfsChoose(khz, 10u, 4u, 850u, 4u, &low) == 9u);
	assert(houjiDvfsChoose(khz, 10u, 4u, 800u, 4u, &low) < 9u);

	/* Faster downshift: hold=2 when idle, hold=3 when interactive */
	low = 0u;
	assert(houjiDvfsChoose(khz, 10u, 8u, 100u, 0u, &low) == 8u); /* low=1 */
	assert(houjiDvfsChoose(khz, 10u, 8u, 100u, 0u, &low) < 8u);  /* low=2 -> drops! */

	/* Prime X4 core (p3x): light load (< 150) skips forced 50% floor; real load (>= 150) engages it immediately */
	unsigned pq = 0u;
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 100u, true, true, false, true, &pq) == 0u);
	assert(houjiDvfsInteractiveFloorEx(khz, 10u, 180u, true, true, false, true, &pq) == 4u);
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
