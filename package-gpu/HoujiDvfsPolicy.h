/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_DVFS_POLICY_H
#define HOUJI_DVFS_POLICY_H
#include <stdint.h>

/* Interaction headroom for houji's four validated EPSS domains (p3x-12).
 * Separate active touch/scroll (45% A720 / 30% E-core floor for crisp 120 Hz)
 * from passive framing (touch=0 cursor/spinner: 30% A720 only when busy >= 150,
 * 0% E-core), gate Cortex-X4 prime floor on heavy load (>= 300 touch / >= 400
 * frame), and release after 4 quiet samples (80 ms) so reading/idle settles fast. */
static inline unsigned
houjiDvfsInteractiveFloorEx(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool prime, bool touch, bool frame, unsigned *quiet)
{
	if (!n) {
		return 0;
	}
	*quiet = busy < 120u ? (*quiet < 4u ? *quiet + 1u : 4u) : 0u;
	const bool active = *quiet < 4u;
	unsigned pct = 0u;
	if (prime) {
		/* Cortex-X4 prime core (5.9x A520 power): pure demand scaling unless genuinely loaded. */
		if (touch && active && busy >= 300u) {
			pct = 45u;
		} else if (frame && active && busy >= 400u) {
			pct = 45u;
		}
	} else if (performance) {
		if (touch && active) {
			pct = frame ? 45u : 40u;
		} else if (frame && active && busy >= 150u) {
			pct = 30u;
		}
	} else {
		if (touch && frame && active) {
			pct = 30u;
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

/* Immediate rise: during active UI (floor > 0), target ~77% util (1.30x) and jump
 * straight to max turbo at busy >= 880 so heavy blur/App Library hits full clocks
 * immediately; when idle (floor == 0), keep cool 1.20x + 2-step burst and brisk
 * downshift (hold=2 interactive / 1 idle) to cut unnecessary high-voltage dwell. */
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
	const unsigned burstThr = floor > 0u ? 880u : 920u;
	const uint64_t scale = floor > 0u ? 130ULL : 120ULL;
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
	const unsigned hold = floor > 0u ? 2u : 1u;
	if (++*low < hold) {
		return cur;
	}
	*low = 0u;
	return want;
}
#endif
