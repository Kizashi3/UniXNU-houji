/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * GPU governor policy aligned 1-to-1 with ShengGmuVotesSource.h (SM8650 A750):
 * 12 active HFI OPP levels (1..12 = 231..903 MHz), boot level 5 (500 MHz).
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
	} else if (busy < p->filtered) {
		p->filtered = (p->filtered * 2u + busy) / 3u;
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
	/* Responsive 120 Hz GPU target (boot61): target ~50% util during sustained UI/scroll
	 * so CPU+DPU-interleaved 120 Hz frames (50-65% GPU busy) immediately climb into
	 * 680-903 MHz instead of getting frequency-trapped at 422 MHz (70 FPS); still
	 * drops promptly to 231 MHz + bw=0 + IFPC when idle. */
	uint64_t need = (load >= 420u) ? (curKhz * load / 480ULL) : (curKhz * load / 580ULL);
	if (busy >= 800u || (queued >= 2u && busy >= 650u)) {
		need = houjiGpuOppFreqKhz(cap);
	} else if (busy >= 450u) {
		/* boot67: Heavy blur / 3D / multi-pass 120 Hz frame -> jump straight to 840..903 MHz headroom. */
		uint64_t burst = (busy >= 550u) ? 903000ULL : 840000ULL;
		if (need < burst) {
			need = burst;
		}
	}
	if (queued >= 2u && busy >= 350u) {
		need = need * 5ULL / 4ULL;
	}
	unsigned want = houjiGpuAtLeast(need, cap);
	unsigned floor = 1u;
	p->reason = 1u;
	if (touch && (active || queued)) {
		/* boot67: Frame-1 120 Hz touch floor (770 MHz -> ~5.4 ms Settings HW time, zero cold-start drops). */
		floor = houjiGpuAtLeast(770000ULL, cap);
		p->reason = 2u;
	} else if (active && busy >= 100u) {
		/* boot73: Preserve smooth 120 Hz momentum during post-touch inertia flings and blur animations.
		 * m2v + Turnip renders light 120 Hz frames in ~1.8-2.6 ms (18-30% busy at 903 MHz), so hold
		 * >=629 MHz (>=770 MHz above 25% busy) while active frames arrive; idle (busy<10) still drops to 231 MHz. */
		floor = houjiGpuAtLeast(busy >= 250u ? 770000ULL : 629000ULL, cap);
		p->reason = 5u;
	}
	if (wake & 2u) {
		const unsigned f = houjiGpuAtLeast(770000ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 7u;
	}
	if (wake & 1u) {
		/* boot67: DPU is stalled on GPU fence during >=22 Hz animation; boost immediately to 770..903 MHz. */
		uint64_t khz = curKhz * 3ULL / 2ULL;
		if (khz < 770000ULL) {
			khz = 770000ULL;
		} else if (khz > 903000ULL) {
			khz = 903000ULL;
		}
		const unsigned f = houjiGpuAtLeast(khz, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 3u;
	}
	if (queued) {
		const unsigned f = houjiGpuAtLeast(queued >= 2u ? 629000ULL : 500000ULL, cap);
		if (f > floor) {
			floor = f;
		}
	}
	if (want < floor) {
		want = floor;
	}
	if (!active && !queued && !wake) {
		if (p->quiet < 64u) {
			++p->quiet;
		}
		if (p->quiet >= 6u) {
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
	/* boot70: Hold active touch/scroll GPU clocks steady for 50 ms (hold=5) to prevent
	 * mid-swipe 903<->629 MHz sawtoothing; exit briskly once idle (quiet>=6 -> 231 MHz + IFPC). */
	const unsigned hold = (active || queued || touch) ? 5u : ((cur > 8u) ? 2u : 3u);
	if (++p->low < hold) {
		return cur;
	}
	p->low = 0u;
	const unsigned step = (active || queued || touch) ? ((cur > 8u) ? 2u : 1u) : ((cur > 8u) ? 4u : 3u);
	return (want + step < cur) ? (cur - step) : want;
}
#endif
