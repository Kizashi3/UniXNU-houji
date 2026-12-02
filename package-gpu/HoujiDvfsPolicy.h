/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_DVFS_POLICY_H
#define HOUJI_DVFS_POLICY_H
#include <stdint.h>

/* Interaction headroom for houji's four validated EPSS domains. Keep a 60% floor
 * only during touch/render activity on recently busy domains, releasing after
 * 12 quiet samples (240 ms) so idle domains fall straight to factory minimum. */
static inline unsigned
houjiDvfsInteractiveFloor(const uint32_t *khz, unsigned n, unsigned busy,
    bool performance, bool touch, bool frame, unsigned *quiet)
{
	if (!n) {
		return 0;
	}
	*quiet = busy < 100u ? (*quiet < 12u ? *quiet + 1u : 12u) : 0u;
	const bool active = *quiet < 12u;
	unsigned pct = (frame && active) ? 60u : 0u;
	if (performance && active && touch) {
		pct = 60u;
	}
	unsigned floor = 0u;
	while (floor + 1u < n && (uint64_t)khz[floor] * 100ULL < (uint64_t)khz[n - 1u] * pct) {
		++floor;
	}
	return floor;
}

/* Immediate rise; four genuinely low windows before falling. */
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
	if (busy < 900u) {
		const uint64_t need = (uint64_t)khz[cur] * busy * 125ULL / 100000ULL;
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
	if (++*low < 4u) {
		return cur;
	}
	*low = 0u;
	return want;
}
#endif
