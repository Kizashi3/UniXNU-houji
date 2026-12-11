/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TSENS v2 format: Linux drivers/thermal/qcom/tsens-v2.c.
 * Multi-tier proportional thermal cap policy for SM8650 (houji, boot71):
 *   warm (>= trip, 91 C CPU / 82 C GPU): -1 OPP / 200 ms, floored at ~72% OPP
 *   hot  (>= trip + 5 C):                -2 OPPs / 100 ms, floored at ~55% OPP (~1.9 GHz, never 499 MHz)
 *   crit (>= trip + 10 C):               -3 OPPs / 100 ms, floored at ~35% OPP
 *   emerg(>= 105 C):                     immediate floor (1)
 *   cool (< trip - 6 C):                 +2 OPPs / 200 ms (~1.5 s recovery)
 *   mild (< trip - 3 C):                 +1 OPP / 300 ms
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
	unsigned warmFloor = (levels * 72u + 99u) / 100u;
	unsigned hotFloor  = (levels * 55u + 99u) / 100u;
	unsigned critFloor = (levels * 35u + 99u) / 100u;
	if (warmFloor < 1u) warmFloor = 1u;
	if (warmFloor > levels) warmFloor = levels;
	if (hotFloor < 1u) hotFloor = 1u;
	if (hotFloor > warmFloor) hotFloor = warmFloor;
	if (critFloor < 1u) critFloor = 1u;
	if (critFloor > hotFloor) critFloor = hotFloor;

	if (deciC >= 1050) {
		p->cap = 1;
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip + 100) {
		if (p->cap > critFloor) {
			p->cap = (p->cap > critFloor + 3u) ? (p->cap - 3u) : critFloor;
		}
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip + 50) {
		if (p->cap > hotFloor) {
			p->cap = (p->cap > hotFloor + 2u) ? (p->cap - 2u) : hotFloor;
		}
		p->cool = 0;
		p->warm = 0;
	} else if (deciC >= trip) {
		p->cool = 0;
		if (++p->warm >= 2u) {
			p->warm = 0;
			if (p->cap > warmFloor && p->cap > 1u) {
				--p->cap;
			}
		}
	} else if (deciC < trip - 60) {
		p->warm = 0;
		if (++p->cool >= 2u) {
			p->cap = (p->cap + 2u < levels) ? (p->cap + 2u) : levels;
			p->cool = 0;
		}
	} else if (deciC < trip - 30) {
		p->warm = 0;
		if (++p->cool >= 3u) {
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
