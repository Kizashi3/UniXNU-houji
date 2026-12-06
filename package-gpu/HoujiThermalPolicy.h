/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TSENS v2 format: Linux drivers/thermal/qcom/tsens-v2.c.
 * Multi-tier proportional thermal cap policy for SM8650 (houji):
 *   warm (>= trip, e.g. 78 C CPU / 74 C GPU): -1 OPP / 200 ms, floored at ~60% OPP
 *   hot  (>= trip + 6 C):                     -2 OPPs / 100 ms
 *   crit (>= trip + 12 C):                    -4 OPPs / 100 ms
 *   emerg(>= 105 C):                          immediate floor (1)
 *   cool (< trip - 4 C):                      +1 OPP / 800 ms
 */
#ifndef HOUJI_THERMAL_POLICY_H
#define HOUJI_THERMAL_POLICY_H
#include <stdint.h>

struct HoujiThermalPolicy {
	unsigned cap;
	unsigned cool;
	unsigned warm;
	bool ready;
	bool limited;
};

static inline bool
houjiTsensDecode(uint32_t raw, int *deciC)
{
	if (!deciC || !(raw & (1u << 21))) {
		return false;
	}
	int value = (int)(raw & 0xfffu);
	if (value & 0x800) {
		value -= 0x1000;
	}
	if (value < -400 || value > 1500) {
		return false;
	}
	*deciC = value;
	return true;
}

struct HoujiTsensSample {
	uint32_t raw;
	unsigned reads;
	bool timeout;
};

template <class Read, class Clock, class Pause>
static bool
houjiTsensRead(Read read, Clock now, Pause pause, uint64_t deadline, int *deciC, HoujiTsensSample *sample)
{
	if (!deciC || !sample) {
		return false;
	}
	*sample = {};
	for (;;) {
		sample->raw = read();
		++sample->reads;
		if (sample->raw & (1u << 21)) {
			return houjiTsensDecode(sample->raw, deciC);
		}
		if (now() >= deadline) {
			sample->timeout = true;
			return false;
		}
		pause();
	}
}

/* Called at 100 ms intervals. Invalid/missing sensors fail-safe to lowest OPP (1).
 * A cool first valid sample admits the full range. */
static inline unsigned
houjiThermalChoose(HoujiThermalPolicy *p, unsigned levels, bool valid, int deciC, int trip)
{
	if (!p || !levels) {
		return 0;
	}
	if (!valid) {
		p->cap = 1;
		p->cool = 0;
		p->warm = 0;
		p->limited = true;
		return 1;
	}
	if (!p->ready) {
		p->ready = true;
		if (!p->limited && deciC < trip) {
			p->cap = levels;
		}
	}
	if (!p->cap) {
		p->cap = 1;
	}
	if (p->cap > levels) {
		p->cap = levels;
	}
	if (deciC >= 1050) {
		p->cap = 1;
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip + 120) {
		p->cap = p->cap > 5u ? p->cap - 4u : 1u;
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip + 60) {
		p->cap = p->cap > 3u ? p->cap - 2u : 1u;
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip) {
		const unsigned warmFloor = (levels * 6u + 9u) / 10u;
		p->cool = 0;
		if (++p->warm >= 2u) {
			p->warm = 0;
			if (p->cap > warmFloor && p->cap > 1u) {
				--p->cap;
			}
		}
	} else if (deciC < trip - 40) {
		p->warm = 0;
		if (++p->cool >= 8u) {
			if (p->cap < levels) {
				++p->cap;
			}
			p->cool = 0;
		}
	} else {
		p->cool = 0;
		p->warm = 0;
	}
	return p->cap;
}
#endif
