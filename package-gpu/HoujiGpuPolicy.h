/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * GPU governor policy aligned 1-to-1 with ShengGmuVotesSource.h (SM8650 A750):
 * 11 active HFI OPP levels (1..11 = 231..834 MHz), boot level 5 (500 MHz).
 */
#ifndef HOUJI_GPU_POLICY_H
#define HOUJI_GPU_POLICY_H
#include <stdint.h>

enum {
	HOUJI_GPU_OPP_COUNT = 11,
	HOUJI_GPU_BOOT_LEVEL = 5,
	HOUJI_GPU_DEFAULT_CAP = HOUJI_GPU_OPP_COUNT,
};

/* Matches sheng_gpu_opps[1..11] in vendor/gpu/generated/ShengGmuVotesSource.h exactly. */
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
	uint64_t need = curKhz * load / 550ULL;
	if (busy >= 900u && need < curKhz * 3ULL / 2ULL) {
		need = curKhz * 3ULL / 2ULL;
	}
	if (queued >= 2u && busy >= 500u) {
		need = need * 5ULL / 4ULL;
	}
	unsigned want = houjiGpuAtLeast(need, cap);
	unsigned floor = 1u;
	p->reason = 1u;
	if (touch && (active || queued)) {
		floor = houjiGpuAtLeast((uint64_t)houjiGpuOppFreqKhz(cap) * 3ULL / 5ULL, cap);
		p->reason = 2u;
	}
	if (wake & 2u) {
		const unsigned f = houjiGpuAtLeast((uint64_t)houjiGpuOppFreqKhz(cap) * 3ULL / 5ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 7u;
	}
	if (wake & 1u) {
		const uint64_t khz = curKhz * 2ULL;
		const unsigned f = houjiGpuAtLeast(khz > 578000ULL ? khz : 578000ULL, cap);
		if (f > floor) {
			floor = f;
		}
		p->reason = 3u;
	}
	if (queued) {
		const unsigned f = houjiGpuAtLeast(500000ULL, cap);
		if (f > floor) {
			floor = f;
		}
	}
	if (want < floor) {
		want = floor;
	}
	if (!active && !queued && !wake) {
		if (p->quiet < 5u) {
			++p->quiet;
		}
		if (p->quiet >= 5u) {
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
	if (++p->low < 4u) {
		return cur;
	}
	p->low = 0u;
	return (want + 2u < cur) ? (cur - 2u) : want;
}
#endif
