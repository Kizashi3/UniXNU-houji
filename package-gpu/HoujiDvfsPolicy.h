/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_DVFS_POLICY_H
#define HOUJI_DVFS_POLICY_H
#include <stdint.h>

/* Interaction headroom for houji's four validated EPSS domains (p3q). Keep a
 * 50% big/prime (~1.50-1.65 GHz) and 40% E-core (~900-1000 MHz) floor during
 * touch/render activity on active domains (>= 10% busy), releasing after
 * 10 quiet samples (200 ms) so idle domains stay at factory minimum. */
static inline unsigned
houjiDvfsInteractiveFloor(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool touch, bool frame, unsigned *quiet)
{
	if (!n) {
		return 0;
	}
	*quiet = busy < 100u ? (*quiet < 10u ? *quiet + 1u : 10u) : 0u;
	const bool active = *quiet < 10u;
	unsigned pct = (frame && active) ? (performance ? 50u : 40u) : 0u;
	if (performance && active && touch && pct < 50u) {
		pct = 50u;
	}
	unsigned floor = 0u;
	while (floor + 1u < n && (uint64_t)khz[floor] * 100ULL < (uint64_t)khz[n - 1u] * pct) {
		++floor;
	}
	return floor;
}

/* Immediate rise: during active UI (floor > 0), target 67% util (1.50x) and jump
 * straight to max turbo at busy >= 780 so heavy blur/App Library encoding hits
 * 2.4-3.3 GHz immediately; when idle (floor == 0), keep cool 1.25x + 2-step burst. */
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
	const unsigned burstThr = floor > 0u ? 780u : 920u;
	const uint64_t scale = floor > 0u ? 150ULL : 125ULL;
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
	const unsigned hold = floor > 0u ? 4u : 3u;
	if (++*low < hold) {
		return cur;
	}
	*low = 0u;
	return want;
}
#endif
