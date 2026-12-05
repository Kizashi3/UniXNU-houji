/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_DVFS_POLICY_H
#define HOUJI_DVFS_POLICY_H
#include <stdint.h>

/* Interaction headroom for houji's four validated EPSS domains (p3o). Keep a
 * 40% big/prime (~1.25-1.35 GHz) and 35% E-core (~800 MHz) floor only during
 * touch/render activity on genuinely active domains (>= 15% busy), releasing
 * after 8 quiet samples (160 ms) so idle domains stay at factory minimum. */
static inline unsigned
houjiDvfsInteractiveFloor(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool touch, bool frame, unsigned *quiet)
{
	if (!n) {
		return 0;
	}
	*quiet = busy < 150u ? (*quiet < 8u ? *quiet + 1u : 8u) : 0u;
	const bool active = *quiet < 8u;
	unsigned pct = (frame && active) ? (performance ? 40u : 35u) : 0u;
	if (performance && active && touch && pct < 40u) {
		pct = 40u;
	}
	unsigned floor = 0u;
	while (floor + 1u < n && (uint64_t)khz[floor] * 100ULL < (uint64_t)khz[n - 1u] * pct) {
		++floor;
	}
	return floor;
}

/* Immediate rise with 2-step burst on sudden spikes from idle (reaches max turbo
 * in 40 ms under sustained load without slamming top voltage on 20 ms chatter);
 * three genuinely low windows (60 ms) before falling. */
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
	if (busy < 920u) {
		const uint64_t need = (uint64_t)khz[cur] * busy * 125ULL / 100000ULL;
		want = floor;
		while (want + 1u < n && khz[want] < need) {
			++want;
		}
	} else if ((uint64_t)khz[cur] * 2ULL < (uint64_t)khz[n - 1u]) {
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
	if (++*low < 3u) {
		return cur;
	}
	*low = 0u;
	return want;
}
#endif
