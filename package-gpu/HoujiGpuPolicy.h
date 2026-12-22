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
	/* boot131 SnapMetal 120 Hz GPU policy: SnapMetal native frames take 2-5 ms GPU work
	 * (30-50% XO busy), which previously let the m2v-tuned policy drop down to 500-680 MHz
	 * while cool (55-68 C). Keep active 120 Hz touch/DPU-wait/scroll locked at 770-903 MHz
	 * while idle still drops cleanly to 231 MHz + bw=0 + IFPC after 60 ms quiet (thermal cap untouched). */
	uint64_t need = (load >= 300u) ? (curKhz * load / 420ULL) : (curKhz * load / 540ULL);
	if (busy >= 620u || (queued >= 2u && busy >= 450u)) {
		need = houjiGpuOppFreqKhz(cap);
	} else if (busy >= 350u) {
		uint64_t burst = (busy >= 480u) ? 903000ULL : 834000ULL;
		if (need < burst) {
			need = burst;
		}
	}
	if (queued >= 2u && busy >= 260u) {
		need = need * 5ULL / 4ULL;
	}
	unsigned want = houjiGpuAtLeast(need, cap);
	unsigned floor = 1u;
	p->reason = 1u;
	if (touch && (active || queued)) {
		const uint64_t tKhz = (busy >= 380u) ? 903000ULL
		    : ((busy >= 250u) ? 834000ULL : ((busy >= 150u) ? 770000ULL : 680000ULL));
		floor = houjiGpuAtLeast(tKhz, cap);
		p->reason = 2u;
	} else if (active && busy >= 100u) {
		const uint64_t aKhz = (busy >= 360u) ? 834000ULL : ((busy >= 220u) ? 720000ULL : 578000ULL);
		floor = houjiGpuAtLeast(aKhz, cap);
		p->reason = 5u;
	}
	if (wake & 2u) {
		const unsigned f = houjiGpuAtLeast(680000ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 7u;
	}
	if (wake & 1u) {
		/* boot131: Active 120 Hz DPU fence-wait floor — DPU is actively waiting on GPU scanout. */
		uint64_t khz = 680000ULL;
		if (busy >= 420u) {
			khz = 903000ULL;
		} else if (busy >= 280u) {
			khz = 834000ULL;
		} else if (busy >= 160u || touch) {
			khz = 770000ULL;
		}
		const unsigned f = houjiGpuAtLeast(khz, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 3u;
	}
	if (queued) {
		const unsigned f = houjiGpuAtLeast(queued >= 2u ? 770000ULL : 629000ULL, cap);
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
	const unsigned hold = (active || queued || touch) ? 6u : ((cur > 8u) ? 2u : 3u);
	if (++p->low < hold) {
		return cur;
	}
	p->low = 0u;
	const unsigned step = (active || queued || touch) ? ((cur > 8u) ? 2u : 1u) : ((cur > 8u) ? 4u : 3u);
	return (want + step < cur) ? (cur - step) : want;
}
#endif
