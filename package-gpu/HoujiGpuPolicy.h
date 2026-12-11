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
	/* boot80 m2v-tuned 120 Hz GPU policy: light m2v+Turnip frames take 1.5-3.0 ms and stay
	 * 120 Hz at 500-578 MHz (low-V efficiency rail, ~2x lower power/heat than 903 MHz);
	 * heavy blur / 3D / multi-pass scenes (>=42% busy or queued>=2) still jump to 770-903 MHz in 10 ms. */
	uint64_t need = (load >= 420u) ? (curKhz * load / 500ULL) : (curKhz * load / 620ULL);
	if (busy >= 750u || (queued >= 2u && busy >= 580u)) {
		need = houjiGpuOppFreqKhz(cap);
	} else if (busy >= 450u) {
		uint64_t burst = (busy >= 580u) ? 903000ULL : 834000ULL;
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
		const uint64_t tKhz = (busy >= 420u) ? 770000ULL : ((busy >= 280u) ? 680000ULL : 578000ULL);
		floor = houjiGpuAtLeast(tKhz, cap);
		p->reason = 2u;
	} else if (active && busy >= 100u) {
		const uint64_t aKhz = (busy >= 400u) ? 770000ULL : ((busy >= 250u) ? 629000ULL : 500000ULL);
		floor = houjiGpuAtLeast(aKhz, cap);
		p->reason = 5u;
	}
	if (wake & 2u) {
		const unsigned f = houjiGpuAtLeast(578000ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 7u;
	}
	if (wake & 1u) {
		/* boot80: Load-proportional DPU fence-wait floor — stops light 12-25% busy frames from
		 * ratcheting curKhz*1.5 into 903 MHz max turbo (was 85% atMax-ms in boot79!), while
		 * still boosting heavy frames immediately to 770-903 MHz. */
		uint64_t khz = 500000ULL;
		if (busy >= 550u) {
			khz = 903000ULL;
		} else if (busy >= 420u) {
			khz = 770000ULL;
		} else if (busy >= 300u) {
			khz = 680000ULL;
		} else if (busy >= 180u || touch) {
			khz = 578000ULL;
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
	const unsigned hold = (active || queued || touch) ? 4u : ((cur > 8u) ? 2u : 3u);
	if (++p->low < hold) {
		return cur;
	}
	p->low = 0u;
	const unsigned step = (active || queued || touch) ? ((cur > 8u) ? 2u : 1u) : ((cur > 8u) ? 4u : 3u);
	return (want + step < cur) ? (cur - step) : want;
}
#endif
