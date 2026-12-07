/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_DVFS_POLICY_H
#define HOUJI_DVFS_POLICY_H
#include <stdint.h>

/* Interaction headroom for houji's four validated EPSS domains (p3u). Keep a
 * 50% big/prime (~1.50-1.65 GHz) and 35% E-core (~800 MHz) floor during active
 * frame rendering, 45% big/prime during touch-only activity, releasing after
 * 8 quiet samples (160 ms) so idle domains settle promptly at factory minimum. */
static inline unsigned
houjiDvfsInteractiveFloorEx(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool prime, bool touch, bool frame, unsigned *quiet)
{
	if (!n) {
		return 0;
	}
	*quiet = busy < 100u ? (*quiet < 8u ? *quiet + 1u : 8u) : 0u;
	const bool active = *quiet < 8u;
	unsigned pct = 0u;
	if (prime) {
		/* Cortex-X4 prime core (5.9x A520 power): skip forced floor during light
		 * 120 Hz scrolling when A520/A720 handle the frame; engage immediately on real load. */
		if (frame && active && busy >= 150u) {
			pct = 50u;
		} else if (touch && active && busy >= 120u) {
			pct = 45u;
		}
	} else {
		pct = (frame && active) ? (performance ? 50u : 35u) : 0u;
		if (performance && active && touch && pct < 45u) {
			pct = 45u;
		}
	}
	unsigned floor = 0u;
	while (floor + 1u < n && (uint64_t)khz[floor] * 100ULL < (uint64_t)khz[n - 1u] * pct) {
		++floor;
	}
	return floor;
}

static inline unsigned
houjiDvfsInteractiveFloor(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool touch, bool frame, unsigned *quiet)
{
	return houjiDvfsInteractiveFloorEx(khz, n, busy, performance, false, touch, frame, quiet);
}

/* Immediate rise: during active UI (floor > 0), target ~71% util (1.40x) and jump
 * straight to max turbo at busy >= 840 so heavy blur/App Library hits full clocks
 * immediately; when idle (floor == 0), keep cool 1.20x + 2-step burst and faster
 * downshift (hold=3 interactive / 2 idle) to cut unnecessary high-voltage dwell. */
static inline unsigned
houjiDvfsChoose(const uint32_t *khz, unsigned n, unsigned cur,
    unsigned busy, unsigned floor, unsigned *low)
{
	if (!n) {
		return 0;
	}
	if (cur >= n) {
		cur = n - 1u;
	}
	if (floor >= n) {
		floor = n - 1u;
	}
	if (busy > 1000u) {
		busy = 1000u;
	}
	unsigned want = n - 1u;
	const unsigned burstThr = floor > 0u ? 840u : 920u;
	const uint64_t scale = floor > 0u ? 140ULL : 120ULL;
	if (busy < burstThr) {
		const uint64_t need = (uint64_t)khz[cur] * busy * scale / 100000ULL;
		want = floor;
		while (want + 1u < n && khz[want] < need) {
			++want;
		}
	} else if (floor == 0u && (uint64_t)khz[cur] * 2ULL < (uint64_t)khz[n - 1u]) {
		uint64_t need = (uint64_t)khz[cur] * 2ULL;
		const uint64_t mid = (uint64_t)khz[n - 1u] * 65ULL / 100ULL;
		if (need < mid) {
			need = mid;
		}
		want = floor;
		while (want + 1u < n && khz[want] < need) {
			++want;
		}
	}
	if (want > cur) {
		*low = 0u;
		return want;
	}
	if (want == cur) {
		*low = 0u;
		return cur;
	}
	const unsigned hold = floor > 0u ? 3u : 2u;
	if (++*low < hold) {
		return cur;
	}
	*low = 0u;
	return want;
}
#endif
