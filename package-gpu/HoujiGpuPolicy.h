/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * GPU governor policy aligned 1-to-1 with ShengGmuVotesSource.h (SM8650 A750):
 * 11 active HFI OPP levels (1..11 = 231..834 MHz), boot level 5 (500 MHz).
 */
#ifndef HOUJI_GPU_POLICY_H
#define HOUJI_GPU_POLICY_H
#include <stdint.h>

enum {
	HOUJI_GPU_OPP_COUNT = 12,
	HOUJI_GPU_BOOT_LEVEL = 5,
	HOUJI_GPU_DEFAULT_CAP = HOUJI_GPU_OPP_COUNT,
};

/* Matches sheng_gpu_opps[1..12] in vendor/gpu/generated/ShengGmuVotesSource.h exactly (up to 903 MHz TURBO). */
static const uint32_t houjiGpuOppKhz[HOUJI_GPU_OPP_COUNT] = {
	231000u,
	310000u,
	366000u,
	422000u,
	500000u,
	578000u,
	629000u,
	680000u,
	720000u,
	770000u,
	834000u,
	903000u,
};

static inline uint32_t
houjiGpuOppFreqKhz(unsigned level)
{
	return (level >= 1u && level <= HOUJI_GPU_OPP_COUNT) ? houjiGpuOppKhz[level - 1u] : 0u;
}

static inline unsigned
houjiGpuAtLeast(uint64_t khz, unsigned cap)
{
	if (!cap || cap > HOUJI_GPU_OPP_COUNT) {
		return 0u;
	}
	unsigned level = 1u;
	while (level < cap && houjiGpuOppKhz[level - 1u] < khz) {
		++level;
	}
	return level;
}

static inline unsigned
houjiGpuCapMhz(unsigned mhz)
{
	if (!mhz) {
		return HOUJI_GPU_DEFAULT_CAP;
	}
	if (mhz < houjiGpuOppKhz[0] / 1000u || mhz > houjiGpuOppKhz[HOUJI_GPU_OPP_COUNT - 1u] / 1000u) {
		return 0u;
	}
	unsigned level = HOUJI_GPU_OPP_COUNT;
	while (level > 1u && houjiGpuOppKhz[level - 1u] > (uint64_t)mhz * 1000ULL) {
		--level;
	}
	return level;
}

struct HoujiGpuGovernorPolicy {
	unsigned filtered;
	unsigned ready;
	unsigned low;
	unsigned quiet;
	unsigned reason;
};

static inline bool
houjiGpuArmTouchWake(uint64_t now, uint64_t burst, bool idle, uint64_t *seen, uint64_t *until)
{
	const uint64_t kU64Max = ~0ULL;
	if (!seen || !until || !burst || burst > now || burst <= *seen) {
		return false;
	}
	*seen = burst;
	if (!idle || now - burst >= 50000ULL || burst > kU64Max - 50000ULL) {
		return false;
	}
	*until = burst + 50000ULL;
	return true;
}

static inline unsigned
houjiGpuChoose(HoujiGpuGovernorPolicy *p, unsigned cur, unsigned cap, unsigned busy,
    unsigned active, unsigned touch, unsigned wake, unsigned queued)
{
	if (!p || !houjiGpuOppFreqKhz(cur) || !cap || cap > HOUJI_GPU_OPP_COUNT) {
		return 0u;
	}
	if (busy > 1000u) {
		busy = 1000u;
	}
	if (!p->ready) {
		p->ready = 1u;
		p->filtered = busy;
	} else {
		p->filtered = (p->filtered * 3u + busy) / 4u;
	}
	if (cur > cap) {
		p->low = 0u;
		p->reason = 6u;
		return cap;
	}
	const unsigned load = busy > p->filtered ? busy : p->filtered;
	const uint64_t curKhz = houjiGpuOppFreqKhz(cur);
	/* Piecewise GPU target (p3q): light UI (< 52% busy) stays cool in LOW_SVS 500 MHz
	 * (ARC 80), while heavy blur/App Library (>= 52%) scales aggressively (/400ULL) and
	 * jumps straight to 770-903 MHz (12.4-16.5 GB/s BW) in 1 tick so 120 Hz never drops. */
	uint64_t need = (load >= 520u) ? (curKhz * load / 400ULL) : (curKhz * load / 550ULL);
	if (busy >= 780u) {
		need = houjiGpuOppFreqKhz(cap);
	} else if (busy >= 650u) {
		uint64_t burst = curKhz * 3ULL / 2ULL;
		if (burst < 770000ULL) {
			burst = 770000ULL;
		}
		if (need < burst) {
			need = burst;
		}
	}
	if (queued >= 2u && busy >= 400u) {
		need = need * 5ULL / 4ULL;
	}
	unsigned want = houjiGpuAtLeast(need, cap);
	unsigned floor = 1u;
	p->reason = 1u;
	if (touch && (active || queued)) {
		floor = houjiGpuAtLeast(500000ULL, cap);
		p->reason = 2u;
	}
	if (wake & 2u) {
		const unsigned f = houjiGpuAtLeast(500000ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 7u;
	}
	if (wake & 1u) {
		uint64_t khz = curKhz * 3ULL / 2ULL;
		if (khz < 500000ULL) {
			khz = 500000ULL;
		} else if (khz > 578000ULL) {
			khz = 578000ULL;
		}
		const unsigned f = houjiGpuAtLeast(khz, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 3u;
	}
	if (queued) {
		const unsigned f = houjiGpuAtLeast(queued >= 2u ? 578000ULL : 422000ULL, cap);
		if (f > floor) {
			floor = f;
		}
	}
	if (want < floor) {
		want = floor;
	}
	if (!active && !queued && !wake) {
		if (p->quiet < 10u) {
			++p->quiet;
		}
		if (p->quiet >= 10u) {
			want = 1u;
			p->reason = 4u;
		}
	} else {
		p->quiet = 0u;
	}
	if (want > cur) {
		p->low = 0u;
		return want;
	}
	if (want == cur) {
		p->low = 0u;
		return cur;
	}
	if (++p->low < 5u) {
		return cur;
	}
	p->low = 0u;
	/* Smooth -1 OPP step-down while actively scrolling/rendering (prevents App Library drops);
	 * fast -3 OPP drop once idle so GPU returns straight to 231 MHz. */
	const unsigned step = (active || queued || touch) ? 1u : 3u;
	return (want + step < cur) ? (cur - step) : want;
}
#endif
