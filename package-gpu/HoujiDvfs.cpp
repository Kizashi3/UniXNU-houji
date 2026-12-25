extern "C" int houji_ssc_boot_ready(void) __attribute__((weak));
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dynamic CPU (EPSS) + GPU (GMU HFI) DVFS and read-only TSENS v2 thermal cap for Xiaomi 14 (houji / SM8650).
// Boot-args:
//   houji_dvfs=<bitmask>  default 3 (bit 0 = CPU EPSS DVFS, bit 1 = GPU GMU HFI DVFS; 0 = static fix19 rollback)
//   gpu_max_mhz=<MHz>     default 0 (full verified ShengGmuVotesSource table up to 834 MHz)
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
void thread_deallocate(thread_t thread);
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
uint64_t houji_cpu_idle_mach(int cpu);
uint64_t houji_gpu_submit_activity(void);
uint32_t houji_gpu_outstanding(void);
void houji_thermal_probe_start(void);
IOLock *houji_rpmh_tcs2_lock(void);
unsigned houji_thermal_pressure_level(void);
int houji_cpu_hotplug_set_enabled(int en);
int houji_cpu_offline(int cpu);
int houji_cpu_online(int cpu);
int houji_cpu_state(int cpu);
extern volatile uint32_t native_adreno_wptr_fence[4];
extern volatile uint64_t native_adreno_fence_wake[8];
struct HoujiRpmhWrite { uint32_t offset, value; };
struct HoujiRscLayout {
	uint32_t tcs_stride, cmd_stride, irq_status, irq_clear, wait_for_cmpl, control, status, cmd_enable, cmd_msgid, cmd_addr, cmd_data;
};
HoujiRscLayout qcom_rsc_layout(uint32_t drv_id);
unsigned qcom_rpmh_active_request(const HoujiRscLayout *l, unsigned tcs, const uint32_t *addresses, const uint32_t *values, unsigned count,
    HoujiRpmhWrite *writes, unsigned capacity);
unsigned qcom_rpmh_finish(const HoujiRscLayout *l, unsigned tcs, HoujiRpmhWrite *writes, unsigned capacity);
}

#include "GpuBridge.h"
#include "HoujiThermalPolicy.h"
#include "HoujiDvfsPolicy.h"
#include "HoujiGpuPolicy.h"

namespace {
constexpr uint32_t kU32Max = ~0u;
constexpr uint64_t kU64Max = ~0ULL;

uint32_t gDvfsParsed = 0;
uint32_t gDvfsFlags = 3u;  // Default ON: bit 0 = CPU DVFS, bit 1 = GPU DVFS
uint32_t gCpuDvfsActive = 0;

uint64_t gTouchTime = 0;
uint64_t gTouchBurstTime = 0;
uint64_t gDisplayWaitTime = 0;
uint64_t gDispWaitLastAbs = 0;
uint32_t gDispWaitFastStreak = 0;
uint64_t gWakeBoostUntilNs = 0;

uint64_t
nowNs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

uint64_t
nowUs()
{
	return nowNs() / 1000ULL;
}

// ---- Read-only TSENS v2 thermal monitor (SM8650 0xc228000, 3 banks) ----
namespace Thermal {
IOMemoryMap *gMaps[3];
uintptr_t gBases[3];
struct Group {
	unsigned bank, mask, levels, cap;
	int temperature;
	bool valid;
	HoujiThermalPolicy policy;
	unsigned samples, invalid, hot, retries, peak;
};
// EPSS domains: 0=A520(0,1), 1=A720(5,6), 2=X4(7), 3=A720(2,3,4), 4=GPU(A750, 11 OPPs).
Group gGroups[5] = {
	{1, 0x0030u, 32, 1, 0, false, {}, 0, 0, 0, 0, 0},
	{0, 0x7800u, 32, 1, 0, false, {}, 0, 0, 0, 0, 0},
	{1, 0x000eu, 32, 1, 0, false, {}, 0, 0, 0, 0, 0},
	{0, 0x07e0u, 32, 1, 0, false, {}, 0, 0, 0, 0, 0},
	{2, 0x01feu, HOUJI_GPU_OPP_COUNT, 1, 0, false, {}, 0, 0, 0, 0, 0},
};
uint32_t gStarted = 0;

bool
readGroupTemp(Group &g, int *out)
{
	if (!gBases[g.bank]) {
		return false;
	}
	int hottest = -400;
	const uint64_t deadline = nowUs() + 20000ULL;
	for (unsigned s = 0; s < 16u; ++s) {
		if (!(g.mask & (1u << s))) {
			continue;
		}
		int t = 0;
		unsigned waits = 0;
		HoujiTsensSample sample = {};
		auto rd = [&]() {
			const uint32_t raw = *reinterpret_cast<const volatile uint32_t *>(gBases[g.bank] + 0xa0u + 4u * s);
			__asm__ volatile("dmb oshld" ::: "memory");
			return raw;
		};
		auto pause = [&]() {
			if (++waits <= 32u) {
				IODelay(1);
			} else {
				IOSleep(1);
			}
		};
		if (!houjiTsensRead(rd, nowUs, pause, deadline, &t, &sample)) {
			return false;
		}
		if (sample.reads > 1u) {
			++g.retries;
		}
		if (t > hottest) {
			hottest = t;
		}
	}
	*out = hottest;
	return true;
}

void
worker(void *, wait_result_t)
{
	for (unsigned bank = 0; bank < 3u; ++bank) {
		IODeviceMemory *m = IODeviceMemory::withRange(0xc228000ULL + (uint64_t)bank * 0x1000ULL, 0x1000ULL);
		gMaps[bank] = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
		if (m) {
			m->release();
		}
		gBases[bank] = gMaps[bank] ? gMaps[bank]->getVirtualAddress() : 0;
	}
	for (unsigned sample = 0;; ++sample) {
		const bool logPeriodic = (sample > 0 && (sample % 100u) == 0);
		for (unsigned i = 0; i < 5u; ++i) {
			Group &g = gGroups[i];
			const unsigned levels = __atomic_load_n(&g.levels, __ATOMIC_ACQUIRE);
			if (!levels) {
				continue;
			}
			int t = 0;
			const bool ok = readGroupTemp(g, &t);
			++g.samples;
			if (!ok) {
				++g.invalid;
			}
			const int trip = (i < 4u) ? 910 : 820;
			if (ok && t >= trip) {
				++g.hot;
			}
			if (ok && t > 0 && (unsigned)t > g.peak) {
				g.peak = (unsigned)t;
			}
			const unsigned prevCap = __atomic_load_n(&g.cap, __ATOMIC_RELAXED);
			const bool prevValid = __atomic_load_n(&g.valid, __ATOMIC_RELAXED);
			const unsigned cap = houjiThermalChoose(&g.policy, levels, ok, t, trip);
			__atomic_store_n(&g.valid, ok, __ATOMIC_RELEASE);
			__atomic_store_n(&g.temperature, t, __ATOMIC_RELAXED);
			__atomic_store_n(&g.cap, cap, __ATOMIC_RELEASE);
			if (!sample || ok != prevValid || cap != prevCap) {
				IOLog("HOUJI THERMAL: g=%u valid=%u deciC=%d cap=%u/%u trip=%d peak=%u inv=%u\n",
				    i, ok ? 1u : 0u, t, cap, levels, trip, g.peak, g.invalid);
			}
		}
		if (logPeriodic) {
			IOLog("HOUJI THERMAL: d0=%d(%u/%u) d1=%d(%u/%u) d2=%d(%u/%u) d3=%d(%u/%u) gpu=%d(%u/%u)\n",
			    gGroups[0].temperature, gGroups[0].cap, gGroups[0].levels,
			    gGroups[1].temperature, gGroups[1].cap, gGroups[1].levels,
			    gGroups[2].temperature, gGroups[2].cap, gGroups[2].levels,
			    gGroups[3].temperature, gGroups[3].cap, gGroups[3].levels,
			    gGroups[4].temperature, gGroups[4].cap, gGroups[4].levels);
		}
		bool allCool = true;
		for (unsigned i = 0; i < 5u; ++i) {
			if (gGroups[i].temperature >= 550) { allCool = false; break; }
		}
		IOSleep(allCool ? (houji_panel_is_blank() ? 1000u : 250u) : 100u);
	}
}

void
start()
{
	if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
		return;
	}
	houji_thermal_probe_start();
	thread_t t = nullptr;
	if (kernel_thread_start_priority(worker, nullptr, 31, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		IOLog("HOUJI THERMAL: worker unavailable; caps stay at lowest OPP\n");
	}
}

void
setCpuLevels(unsigned domain, unsigned levels)
{
	if (domain < 4u && levels) {
		__atomic_store_n(&gGroups[domain].levels, levels, __ATOMIC_RELEASE);
	}
}

unsigned
cpuCap(unsigned domain)
{
	return domain < 4u ? __atomic_load_n(&gGroups[domain].cap, __ATOMIC_ACQUIRE) : 1u;
}

unsigned
gpuCap()
{
	return __atomic_load_n(&gGroups[4].cap, __ATOMIC_ACQUIRE);
}
} // namespace Thermal

// ---- 4-Domain CPU EPSS Dynamic Governor ----
namespace CpuDvfs {
constexpr unsigned kDomains = 4u, kRows = 40u;
volatile uint32_t gBigCoresOffline = 0;
volatile uint32_t gHotplugWakeEvent = 0;
volatile uint32_t gHotplugEarlyWake = 0;
constexpr unsigned kCpuDomain[8] = {0, 0, 3, 3, 3, 1, 1, 2};
constexpr unsigned kCounts[4] = {2, 2, 1, 3};
constexpr uint32_t kEffCaps[4] = {1804800u, 2553600u, 2803200u, 2803200u};
constexpr uint32_t kTurboCaps[4] = {2265600u, 2956800u, 3302400u, 3148800u};
uint32_t gCpuTurbo = 0u;

struct Domain {
	IOMemoryMap *map;
	uintptr_t va;
	uint32_t khz[kRows];
	uint8_t index[kRows];
	unsigned n, effN, cur, low, load, changes, readback, bad, initial;
	uint32_t state;
};
Domain gDom[kDomains];
struct L3Domain {
	IOMemoryMap *map;
	uintptr_t va;
	uint32_t khz[kRows];
	uint8_t index[kRows];
	unsigned n, cur, low, changes, bad;
	bool ready;
};
L3Domain gL3 = {};

// boot66: SM8650 CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV dynamic BCM voter (ported from PadCpuFreq,
// strictly using HoujiUsbDwc3's safe TCS-2 polling without touching IRQ_ENABLE; lazy-init after 20s boot).
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize = 0x20000u;
constexpr uint64_t kRscBase   = 0x17a20000ULL;
constexpr uint32_t kRscSize   = 0x10000u;
constexpr uint32_t kRscTcs    = 0xd00u;
constexpr unsigned kDdrTcs    = 2u;
constexpr unsigned kDdrLevels = 10u;
constexpr uint32_t kCpuDdrKbps[kDdrLevels] = {
	0u, 2136718u, 3000000u, 6074218u, 6671875u,
	8171875u, 10687500u, 12449218u, 14398437u, 16500000u
};
struct BcmInfo {
	uint32_t addr, unit;
	uint16_t width;
	uint8_t vcd;
	bool valid;
};
struct CpuDdrVoter {
	IOMemoryMap *rscMap;
	uintptr_t rscVa;
	uint32_t addrs[3];
	uint32_t words[kDdrLevels][3];
	unsigned count, cur, low, ok, fail;
	bool initTried, ready, disabled;
};
CpuDdrVoter gDdr = {};

inline uint16_t le16p(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
inline uint32_t le32p(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint32_t rscRd(uintptr_t va, uint32_t off) {
	const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(va + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}
inline void rscWr(uintptr_t va, uint32_t off, uint32_t v) {
	__asm__ volatile("dmb oshst" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(va + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

bool parseCmdDbBcm(const uint8_t *db, size_t bytes, const char *name, bool needUnitWidth, BcmInfo &out) {
	out = {};
	if (!db || bytes < 144u || le32p(db + 4) != 0x0c0330dbu) return false;
	uint8_t id[8] = {};
	for (unsigned i = 0; i < 8u && name[i]; ++i) id[i] = (uint8_t)name[i];
	for (unsigned s = 0; s < 8u; ++s) {
		const uint8_t *slv = db + 8u + 16u * s;
		const uint16_t slvId = le16p(slv);
		if (!slvId) break;
		const size_t heads = 144u + le16p(slv + 2);
		const size_t data  = 144u + le16p(slv + 4);
		const size_t cnt   = le16p(slv + 6);
		if (heads > bytes || cnt * 24u > bytes - heads) return false;
		for (size_t e = 0; e < cnt; ++e) {
			const uint8_t *ent = db + heads + 24u * e;
			bool match = true;
			for (unsigned i = 0; i < 8u; ++i) {
				if (ent[i] != id[i]) { match = false; break; }
			}
			if (!match) continue;
			const uint32_t addr = le32p(ent + 16);
			const size_t auxLen = le16p(ent + 20);
			const size_t auxOff = data + le16p(ent + 22);
			if (!addr || (addr & 3u) || auxLen != 8u || auxOff > bytes || auxLen > bytes - auxOff) return false;
			const uint8_t *aux = db + auxOff;
			const uint32_t unit = le32p(aux);
			const uint16_t width = le16p(aux + 4);
			const uint8_t vcd = aux[6];
			if (needUnitWidth && (!unit || !width)) return false;
			out.addr = addr; out.unit = unit; out.width = width; out.vcd = vcd; out.valid = true;
			return true;
		}
	}
	return false;
}

bool initCpuDdrVoter() {
	if (gDdr.ready) return true;
	if (gDdr.initTried) return false;
	gDdr.initTried = true;
	IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
	IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (dbMem) dbMem->release();
	uint8_t *copy = dbMap ? static_cast<uint8_t *>(IOMallocData(kCmdDbSize)) : nullptr;
	bool ok = false;
	if (dbMap && copy) {
		const uintptr_t dbVa = static_cast<uintptr_t>(dbMap->getVirtualAddress());
		for (uint32_t off = 0; off < kCmdDbSize; off += 4u) {
			const uint32_t w = rscRd(dbVa, off);
			memcpy(copy + off, &w, 4u);
		}
		BcmInfo sh0{}, mc0{}, acv{};
		const bool haveSh0 = parseCmdDbBcm(copy, kCmdDbSize, "SH0", true, sh0);
		const bool haveMc0 = parseCmdDbBcm(copy, kCmdDbSize, "MC0", true, mc0);
		const bool haveAcv = parseCmdDbBcm(copy, kCmdDbSize, "ACV", false, acv);
		if (haveSh0 && haveMc0) {
			BcmInfo list[3] = {sh0, mc0, acv};
			const unsigned busw[3] = {16u, 4u, 0u};
			const bool fixed[3] = {false, false, true};
			gDdr.count = haveAcv ? 3u : 2u;
			for (unsigned j = 0; j < gDdr.count; ++j) {
				gDdr.addrs[j] = list[j].addr;
				const bool commit = (j + 1u == gDdr.count) || (list[j].vcd != list[j + 1u].vcd);
				for (unsigned i = 0; i < kDdrLevels; ++i) {
					uint32_t data = commit ? 0x40000000u : 0u;
					const uint32_t kbps = kCpuDdrKbps[i];
					if (kbps) {
						data |= 0x20000000u;
						if (fixed[j]) {
							if (kbps >= 10687500u) data |= 4u;
						} else {
							uint64_t peak = (static_cast<uint64_t>(kbps) * list[j].width) / busw[j];
							peak = (peak * 1000ULL) / list[j].unit;
							const uint32_t vote = peak > 0x3fffULL ? 0x3fffu : (peak ? static_cast<uint32_t>(peak) : 1u);
							data |= (vote << 14) | vote;
						}
					}
					gDdr.words[i][j] = data;
				}
			}
			ok = true;
			IOLog("HOUJI DDR BCM INIT: SH0=%#x MC0=%#x ACV=%#x cnt=%u\n",
			    sh0.addr, mc0.addr, haveAcv ? acv.addr : 0u, gDdr.count);
		}
	}
	if (copy) IOFreeData(copy, kCmdDbSize);
	if (dbMap) dbMap->release();
	if (!ok) return false;
	IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
	gDdr.rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (rscMem) rscMem->release();
	gDdr.rscVa = gDdr.rscMap ? static_cast<uintptr_t>(gDdr.rscMap->getVirtualAddress()) : 0;
	gDdr.ready = (gDdr.rscVa != 0);
	gDdr.cur = 0;
	return gDdr.ready;
}

struct Tcs2LockGuard {
	IOLock *lock;
	explicit Tcs2LockGuard(IOLock *l) : lock(l) { if (lock) IOLockLock(lock); }
	~Tcs2LockGuard() { if (lock) IOLockUnlock(lock); }
};

bool sendCpuDdrVote(unsigned level) {
	if (!gDdr.ready || gDdr.disabled || !gDdr.rscVa || !gDdr.count || level >= kDdrLevels) return false;
	IOLock *tcs2Lock = houji_rpmh_tcs2_lock();
	if (!tcs2Lock) { ++gDdr.fail; return false; }
	Tcs2LockGuard tcs2Guard(tcs2Lock);
	const uint32_t drvId = rscRd(gDdr.rscVa, 0u);
	if (drvId == kU32Max) { ++gDdr.fail; return false; }
	const HoujiRscLayout layout = qcom_rsc_layout(drvId);
	const uint32_t tcsBase = kRscTcs + kDdrTcs * layout.tcs_stride;
	const uint32_t tcsBit = 1u << kDdrTcs;
	if (rscRd(gDdr.rscVa, tcsBase + layout.status) != 1u) {
		++gDdr.fail;
		return false;
	}
	HoujiRpmhWrite ops[32];
	const unsigned n = qcom_rpmh_active_request(&layout, kDdrTcs, gDdr.addrs, gDdr.words[level], gDdr.count, ops, 32u);
	if (!n) { ++gDdr.fail; return false; }
	// NEVER touch IRQ_ENABLE for TCS 2 (GIC SPI 5 belongs exclusively to HoujiAdspTransport TCS 1).
	rscWr(gDdr.rscVa, kRscTcs + layout.irq_clear, tcsBit);
	for (unsigned i = 0; i < n; ++i) {
		rscWr(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
	}
	bool done = false;
	const uint32_t cmdDoneMask = (1u << 8) | (1u << 16);
	for (unsigned i = 0; i < 400u; ++i) {
		const uint32_t st = rscRd(gDdr.rscVa, tcsBase + layout.status);
		if (st == 1u) {
			bool allOk = true;
			for (unsigned j = 0; j < gDdr.count; ++j) {
				const uint32_t cst = rscRd(gDdr.rscVa, tcsBase + j * layout.cmd_stride + layout.cmd_data + 4u);
				if (cst == kU32Max || (cst & cmdDoneMask) != cmdDoneMask) {
					allOk = false;
					break;
				}
			}
			if (allOk) { done = true; break; }
		}
		IODelay(10);
	}
	const unsigned m = qcom_rpmh_finish(&layout, kDdrTcs, ops, 32u);
	for (unsigned i = 0; i < m; ++i) {
		rscWr(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
	}
	if (done) {
		gDdr.cur = level;
		++gDdr.ok;
		return true;
	}
	++gDdr.fail;
	if (gDdr.fail >= 8u && gDdr.ok == 0u) {
		gDdr.disabled = true;
		IOLog("HOUJI DDR BCM: disabled after %u timeouts (st=%#x)\n", gDdr.fail, rscRd(gDdr.rscVa, tcsBase + layout.status));
	}
	return false;
}

uint32_t gStarted = 0;
uint32_t gWakeEvent = 0;

bool
waitMs(uint32_t ms)
{
	if (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		return true;
	}
	assert_wait_timeout((event_t)&gWakeEvent, THREAD_UNINT, ms, kMillisecondScale);
	if (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return true;
	}
	const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
	return (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) || (wr == THREAD_AWAKENED);
}

void
initL3()
{
	IODeviceMemory *m = IODeviceMemory::withRange(0x17d90000ULL, 0x1000ULL);
	gL3.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) {
		m->release();
	}
	gL3.va = gL3.map ? gL3.map->getVirtualAddress() : 0;
	if (!gL3.va) {
		return;
	}
	const uint32_t en = *reinterpret_cast<const volatile uint32_t *>(gL3.va + 0x0u);
	if (!(en & 1u)) {
		return;
	}
	gL3.n = 0;
	uint32_t prevRaw = 0;
	for (unsigned i = 0; i < kRows; ++i) {
		const uint32_t raw = *reinterpret_cast<const volatile uint32_t *>(gL3.va + 0x100u + i * 4u);
		if (!raw || (i > 0 && raw == prevRaw)) {
			break;
		}
		prevRaw = raw;
		const uint32_t src = raw >> 30;
		const uint32_t khz = src ? ((raw & 0xffu) * 19200u) : 300000u;
		if (khz < 192000u || khz > 4000000u) {
			continue;
		}
		bool dup = false;
		for (unsigned j = 0; j < gL3.n; ++j) {
			if (gL3.khz[j] == khz) {
				dup = true;
				break;
			}
		}
		if (dup) {
			continue;
		}
		unsigned at = gL3.n;
		while (at > 0 && gL3.khz[at - 1u] > khz) {
			gL3.khz[at] = gL3.khz[at - 1u];
			gL3.index[at] = gL3.index[at - 1u];
			--at;
		}
		gL3.khz[at] = khz;
		gL3.index[at] = (uint8_t)i;
		++gL3.n;
	}
	if (gL3.n < 2u) {
		return;
	}
	const uint32_t initReg = *reinterpret_cast<const volatile uint32_t *>(gL3.va + 0x90u);
	const uint32_t stateKhz = (*reinterpret_cast<const volatile uint32_t *>(gL3.va + 0x20u) & 0xffu) * 19200u;
	gL3.cur = 0;
	for (unsigned i = 0; i < gL3.n; ++i) {
		if (gL3.index[i] == initReg) {
			gL3.cur = i;
			break;
		}
	}
	gL3.ready = true;
	IOLog("HOUJI L3 DVFS INIT: rows=%u min=%u max=%u init-idx=%u init-kHz=%u state=%u\n",
	    gL3.n, gL3.khz[0], gL3.khz[gL3.n - 1u], initReg, gL3.khz[gL3.cur], stateKhz);
}

void
voteL3(unsigned at)
{
	if (!gL3.ready || gL3.bad || at >= gL3.n) {
		return;
	}
	if (!(*reinterpret_cast<const volatile uint32_t *>(gL3.va + 0x0u) & 1u)) {
		return;
	}
	*reinterpret_cast<volatile uint32_t *>(gL3.va + 0x90u) = gL3.index[at];
	__asm__ volatile("dsb sy" ::: "memory");
	gL3.cur = at;
	++gL3.changes;
}

uint32_t
rd(const Domain &w, unsigned off)
{
	return *reinterpret_cast<const volatile uint32_t *>(w.va + off);
}

bool
initDomain(unsigned id)
{
	Domain &w = gDom[id];
	IODeviceMemory *m = IODeviceMemory::withRange(0x17d91000ULL + (uint64_t)id * 0x1000ULL, 0x1000ULL);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) {
		m->release();
	}
	w.va = w.map ? w.map->getVirtualAddress() : 0;
	if (!w.va || !(rd(w, 0) & 1u)) {
		return false;
	}
	uint32_t prev = 0;
	w.n = 0;
	w.effN = 0;
	for (unsigned i = 0; i < kRows; ++i) {
		const uint32_t raw = rd(w, 0x100u + i * 4u);
		const uint32_t src = raw >> 30;
		const uint32_t khz = (raw & 0xffu) * 19200u;
		if (!src) {
			break;
		}
		if (khz < 192000u || khz > 4000000u) {
			return false;
		}
		if (i > 0 && khz == prev) {
			break;
		}
		if (i > 0 && khz < prev) {
			return false;
		}
		prev = khz;
		if (khz > kTurboCaps[id]) {
			continue;
		}
		w.khz[w.n] = khz;
		w.index[w.n++] = (uint8_t)i;
		if (khz <= kEffCaps[id]) {
			w.effN = w.n;
		}
	}
	if (w.effN < 2u) {
		w.effN = w.n;
	}
	if (w.n < 2u || w.khz[0] > 1000000u || w.khz[w.n - 1u] < 1500000u) {
		return false;
	}
	w.initial = rd(w, 0x320u);
	if (w.initial >= kRows) {
		return false;
	}
	w.cur = w.n - 1u;
	for (unsigned i = 0; i < w.n; ++i) {
		if (w.index[i] == w.initial) {
			w.cur = i;
			break;
		}
	}
	const uint32_t oldKhz = (rd(w, 0x20u) & 0xffu) * 19200u;
	IOLog("HOUJI CPU DVFS INIT: d=%u cpus=%u rows=%u min=%u max=%u init-idx=%u init-kHz=%u state=%u ctrl=%x\n",
	    id, kCounts[id], w.n, w.khz[0], w.khz[w.n - 1u], w.initial, w.khz[w.cur], oldKhz, rd(w, 0xb0u));
	IOLog("HOUJI-CPUF: d=%u old=%u new=%u idx=%u\n", id, oldKhz, w.khz[w.cur], w.index[w.cur]);
	return true;
}

bool
vote(unsigned id, unsigned at)
{
	Domain &w = gDom[id];
	if (at >= w.n || !(rd(w, 0) & 1u)) {
		return false;
	}
	const unsigned n = (rd(w, 0xb0u) & 1u) ? kCounts[id] : 1u;
	for (unsigned c = 0; c < n; ++c) {
		*reinterpret_cast<volatile uint32_t *>(w.va + 0x320u + c * 4u) = w.index[at];
	}
	__asm__ volatile("dsb sy" ::: "memory");
	for (unsigned c = 0; c < n; ++c) {
		if (rd(w, 0x320u + c * 4u) != w.index[at]) {
			return false;
		}
	}
	w.cur = at;
	++w.changes;
	return true;
}

void
worker(void *, wait_result_t)
{
	uint64_t last = mach_absolute_time();
	uint64_t reportNs = nowNs();
	uint64_t frameUntilNs = 0;
	uint64_t idle[8] = {};
	for (unsigned c = 0; c < 8u; ++c) {
		idle[c] = houji_cpu_idle_mach((int)c);
	}
	uint64_t submits = houji_gpu_submit_activity();
	uint64_t lastSubNs = 0;
	unsigned quiet[kDomains] = {};
	unsigned ewmaBusy[kDomains] = {};
	uint8_t highStreak[kDomains] = {};
	uint64_t sumUs = 0;
	uint64_t reqUs[kDomains] = {};
	uint32_t stMin[kDomains] = {kU32Max, kU32Max, kU32Max, kU32Max};
	uint32_t stMax[kDomains] = {};
	unsigned prevChanges[kDomains] = {};
	uint32_t l3Min = kU32Max, l3Max = 0;
	unsigned prevL3Changes = 0;

	uint32_t bootBoost = 1u;
	PE_parse_boot_argn("houji-boot-boost", &bootBoost, sizeof(bootBoost));
	bool bootBoostPrev = false;
	bool bootBoostDone = false;
	bool prevBlank = false;
	unsigned cpuSleepMs = 20u;
	for (;;) {
		(void)waitMs(cpuSleepMs);
		const uint64_t now = mach_absolute_time();
		const uint64_t dt = now - last;
		last = now;
		if (!dt) {
			continue;
		}
		uint64_t dtNs = 0;
		absolutetime_to_nanoseconds(dt, &dtNs);
		const uint64_t us = dtNs / 1000ULL;
		sumUs += us;
		uint64_t curNs = 0;
		absolutetime_to_nanoseconds(now, &curNs);

		const uint64_t nextSubmits = houji_gpu_submit_activity();
		const uint64_t dSubmits = (nextSubmits >= submits) ? (nextSubmits - submits) : 0ULL;
		submits = nextSubmits;
		// boot67: Only treat >=22 Hz submit bursts (dSubmits>=2 or consecutive submits <45 ms apart)
		// as active framing so 10 Hz Home Screen Clock icon ticks (100 ms apart) drop to 364 MHz L3 + ddr=0!
		if (dSubmits >= 2ULL) {
			lastSubNs = curNs;
			frameUntilNs = curNs + 120000000ULL;
		} else if (dSubmits == 1ULL) {
			const uint64_t subGapNs = lastSubNs ? (curNs - lastSubNs) : kU64Max;
			lastSubNs = curNs;
			if (subGapNs < 45000000ULL) {
				frameUntilNs = curNs + 120000000ULL;
			}
		}
		const bool framing = curNs < frameUntilNs;

		unsigned busy[kDomains] = {};
		for (unsigned c = 0; c < 8u; ++c) {
			const uint64_t v = houji_cpu_idle_mach((int)c);
			const uint64_t old = idle[c];
			idle[c] = v;
			if (v == kU64Max || old == kU64Max || v < old) {
				continue;
			}
			const uint64_t di = v - old;
			const unsigned b = di >= dt ? 0u : (unsigned)((dt - di) * 1000ULL / dt);
			if (b > busy[kCpuDomain[c]]) {
				busy[kCpuDomain[c]] = b;
			}
		}

		const uint64_t touch = __atomic_load_n(&gTouchTime, __ATOMIC_RELAXED);
		uint64_t touchAgeNs = kU64Max;
		if (touch != 0 && now >= touch) {
			absolutetime_to_nanoseconds(now - touch, &touchAgeNs);
		}
		const uint64_t dispWaitAbs = __atomic_load_n(&gDisplayWaitTime, __ATOMIC_RELAXED);
		uint64_t dispWaitAgeNs = kU64Max;
		if (dispWaitAbs != 0 && now >= dispWaitAbs) {
			absolutetime_to_nanoseconds(now - dispWaitAbs, &dispWaitAgeNs);
		}
		const bool blank = (houji_panel_is_blank() != 0);
		if (!prevBlank && blank) {
			__atomic_store_n(&gWakeBoostUntilNs, 0ULL, __ATOMIC_RELEASE);
		}
		prevBlank = blank;
		const bool wakeBoost = (curNs < __atomic_load_n(&gWakeBoostUntilNs, __ATOMIC_ACQUIRE));
		const bool effBlank = blank && !wakeBoost;
		const bool dispWaitActive = !effBlank && (dispWaitAgeNs < 60000000ULL);
		const bool boosted = !effBlank && (wakeBoost || (touchAgeNs < 750000000ULL));
		const bool postTap = !effBlank && (wakeBoost || (touchAgeNs < 1200000000ULL));
		const unsigned pressure = houji_thermal_pressure_level();
		const bool bootBoostActive = bootBoost && !bootBoostDone && !blank && curNs < 120000000000ULL &&
		    nextSubmits < 80ULL && pressure < 3u;
		if (bootBoostPrev && !bootBoostActive) {
			bootBoostDone = true;
			IOLog("HOUJI CPU DVFS: boot-boost ended t=%llus submits=%llu pressure=%u\n",
			    (unsigned long long)(curNs / 1000000000ULL), (unsigned long long)nextSubmits, pressure);
		}
		bootBoostPrev = bootBoostActive;

		const bool bigOff = (__atomic_load_n(&gBigCoresOffline, __ATOMIC_ACQUIRE) != 0u);
		for (unsigned id = 0; id < kDomains; ++id) {
			Domain &w = gDom[id];
			if (w.bad) {
				continue;
			}
			if (bigOff && id != 0u) {
				w.load = 0u;
				continue;
			}
			if (busy[id] >= 800u) {
				if (highStreak[id] < 8u) ++highStreak[id];
			} else {
				highStreak[id] = 0u;
			}
			// boot66: PELT-like EWMA smoothing suppresses 20 ms single-tick frequency thrashing
			// while fast-attacking on sustained load or active touch/framing bursts.
			if (highStreak[id] >= 2u || ((boosted || framing || postTap) && busy[id] > ewmaBusy[id]) ||
			    (busy[id] >= 550u && busy[id] > ewmaBusy[id])) {
				ewmaBusy[id] = (ewmaBusy[id] + busy[id] * 3u) / 4u;
			} else {
				ewmaBusy[id] = (ewmaBusy[id] * 3u + busy[id]) / 4u;
			}
			w.load = ewmaBusy[id];
			w.state = rd(w, 0x20u);
			const uint32_t stateKhz = (w.state & 0xffu) * 19200u;
			reqUs[id] += (uint64_t)w.khz[w.cur] * us;
			if (stateKhz < stMin[id]) {
				stMin[id] = stateKhz;
			}
			if (stateKhz > stMax[id]) {
				stMax[id] = stateKhz;
			}
			unsigned floor = 0u;
			/* boot71: unlock full P-core turbo for all 3 P-clusters on touch/frame, during 1.2s post-tap
			 * Safari/App Library reaction bursts, and on sustained cool P-core load (>=45%). */
			const bool coolBurst = (!effBlank && (
			    (pressure == 0u && (boosted || framing || (postTap && w.load >= 150u) || (id != 0u && w.load >= 400u))) ||
			    (pressure == 1u && ((boosted || framing || postTap) && w.load >= 280u))));
			const unsigned activeN = (bootBoostActive || gCpuTurbo || coolBurst) ? w.n : w.effN;
			if (effBlank) {
				quiet[id] = 4u;
			} else {
				floor = houjiDvfsInteractiveFloorEx(w.khz, activeN, w.load, id != 0u, id == 2u, boosted, framing, &quiet[id]);
				if (bootBoostActive && w.n > 2u) {
					const unsigned bFloor = (w.n * 90u) / 100u;
					if (bFloor > floor) {
						floor = bFloor;
					}
				}
			}
			const unsigned curClamped = (w.cur < activeN) ? w.cur : (activeN - 1u);
			unsigned at = houjiDvfsChoose(w.khz, activeN, curClamped, w.load, floor, &w.low);
			unsigned thermal = Thermal::cpuCap(id);
			if (!thermal) {
				thermal = 1u;
			}
			if (thermal > activeN) {
				thermal = activeN;
			}
			if (effBlank && w.n > 2u) {
				const unsigned bCap = (w.n * 3u + 9u) / 10u;   // ~30% cap while display is off
				if (bCap >= 1u && bCap < thermal) {
					thermal = bCap;
				}
			}
			if (pressure >= 1u && w.n > 2u) {
				unsigned pCap = thermal;
				if (pressure >= 3u) {
					pCap = (w.n * 9u + 19u) / 20u;    // critical: ~45%
				} else if (pressure == 2u) {
					pCap = (w.n * 7u + 9u) / 10u;     // serious: ~70%
				} else if (id != 0u) {
					pCap = (w.n * 17u + 19u) / 20u;   // fair (>= 37 C): ~85% on big/prime
				}
				if (pCap >= 1u && pCap < thermal) {
					thermal = pCap;
				}
			}
			if (at >= thermal) {
				at = thermal - 1u;
				w.low = 0u;
			}
			if (at != w.cur && !vote(id, at)) {
				w.bad = 1u;
				IOLog("HOUJI CPU DVFS FAIL: d=%u readback mismatch; writes disabled\n", id);
			}
			w.readback = rd(w, 0x320u);
			w.state = rd(w, 0x20u);
		}

		if (gL3.ready && !gL3.bad) {
			unsigned maxPBusy = busy[1];
			if (busy[2] > maxPBusy) maxPBusy = busy[2];
			if (busy[3] > maxPBusy) maxPBusy = busy[3];
			unsigned wantL3 = 0u;
			if (effBlank) {
				wantL3 = 0u;
			} else if (bootBoostActive) {
				wantL3 = gL3.n - 1u;
			} else if (framing || boosted || dispWaitActive || (postTap && maxPBusy >= 150u) || maxPBusy >= 200u) {
				if (maxPBusy >= 350u || (postTap && maxPBusy >= 260u)) {
					wantL3 = gL3.n - 1u;
				} else if (maxPBusy >= 180u || (pressure == 0u && boosted && framing)) {
					wantL3 = (gL3.n - 1u) * 3u / 4u;
				} else if (framing || boosted || dispWaitActive) {
					wantL3 = (gL3.n - 1u) * 2u / 3u;
				} else {
					wantL3 = (unsigned)((uint64_t)maxPBusy * (gL3.n - 1u) / 550ULL);
				}
				if (pressure >= 1u) {
					const uint32_t capKhz = (pressure >= 2u) ? 1344000u : 1728000u;
					unsigned maxIdx = 0u;
					while (maxIdx + 1u < gL3.n && gL3.khz[maxIdx + 1u] <= capKhz) ++maxIdx;
					if (wantL3 > maxIdx) wantL3 = maxIdx;
				}
			}
			if (wantL3 > gL3.cur) {
				gL3.low = 0u;
				voteL3(wantL3);
			} else if (wantL3 < gL3.cur) {
				const unsigned hold = (framing || boosted || dispWaitActive) ? 6u : 4u;
				if (++gL3.low >= hold) {
					gL3.low = 0u;
					voteL3(wantL3);
				}
			} else {
				gL3.low = 0u;
			}
			const uint32_t l3CurKhz = gL3.khz[gL3.cur];
			if (l3CurKhz < l3Min) l3Min = l3CurKhz;
			if (l3CurKhz > l3Max) l3Max = l3CurKhz;
		}

		// boot66: SM8650 CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV dynamic BCM voting.
		// Wait until curNs >= 20s so HoujiUsbDwc3 boot powerRails() on TCS 2 has completed.
		if (!gDdr.disabled && curNs >= 20000000000ULL) {
			if (!gDdr.ready && !gDdr.initTried) {
				(void)initCpuDdrVoter();
			}
			if (gDdr.ready) {
				unsigned maxP = ewmaBusy[1];
				if (ewmaBusy[2] > maxP) maxP = ewmaBusy[2];
				if (ewmaBusy[3] > maxP) maxP = ewmaBusy[3];
				unsigned wantDdr = 0u;
				if (!effBlank) {
					if (boosted && framing) {
						wantDdr = (maxP >= 250u)
						    ? ((pressure == 0u) ? 9u : (pressure == 1u ? 7u : 4u))
						    : ((pressure == 0u) ? 7u : 4u);
					} else if (framing || boosted || dispWaitActive) {
						wantDdr = (maxP >= 350u)
						    ? ((pressure == 0u) ? 7u : (pressure == 1u ? 5u : 3u))
						    : ((pressure == 0u) ? 4u : 3u);
					} else if (postTap && maxP >= 200u) {
						wantDdr = (pressure == 0u) ? 6u : (pressure == 1u ? 4u : 3u);
					} else if (maxP >= 250u) {
						wantDdr = (maxP >= 600u && pressure == 0u) ? 8u : ((maxP >= 450u && pressure <= 1u) ? 6u : 4u);
					}
				}
				if (wantDdr > gDdr.cur) {
					gDdr.low = 0u;
					(void)sendCpuDdrVote(wantDdr);
				} else if (wantDdr < gDdr.cur) {
					const unsigned dHold = (framing || boosted || dispWaitActive) ? 6u : 3u;
					if (++gDdr.low >= dHold) {
						gDdr.low = 0u;
						(void)sendCpuDdrVote(wantDdr);
					}
				} else {
					gDdr.low = 0u;
				}
			}
		}

		if (curNs - reportNs >= 10000000000ULL) {
			reportNs = curNs;
			const uint64_t denom = sumUs ? sumUs : 1ULL;
			IOLog("HOUJI CPU DVFS: d0=%u/%u(%u..%u l=%u c=%u) d1=%u/%u(%u..%u l=%u c=%u) "
			      "d2=%u/%u(%u..%u l=%u c=%u) d3=%u/%u(%u..%u l=%u c=%u) l3=%u(%u..%u c=%u) ddr=%u(%u/%u) touch=%u frame=%u\n",
			    (unsigned)(reqUs[0] / denom) / 1000u, ((gDom[0].state & 0xffu) * 19200u) / 1000u,
			    stMin[0] == kU32Max ? 0u : stMin[0] / 1000u, stMax[0] / 1000u, gDom[0].load, gDom[0].changes - prevChanges[0],
			    (unsigned)(reqUs[1] / denom) / 1000u, ((gDom[1].state & 0xffu) * 19200u) / 1000u,
			    stMin[1] == kU32Max ? 0u : stMin[1] / 1000u, stMax[1] / 1000u, gDom[1].load, gDom[1].changes - prevChanges[1],
			    (unsigned)(reqUs[2] / denom) / 1000u, ((gDom[2].state & 0xffu) * 19200u) / 1000u,
			    stMin[2] == kU32Max ? 0u : stMin[2] / 1000u, stMax[2] / 1000u, gDom[2].load, gDom[2].changes - prevChanges[2],
			    (unsigned)(reqUs[3] / denom) / 1000u, ((gDom[3].state & 0xffu) * 19200u) / 1000u,
			    stMin[3] == kU32Max ? 0u : stMin[3] / 1000u, stMax[3] / 1000u, gDom[3].load, gDom[3].changes - prevChanges[3],
			    gL3.ready ? gL3.khz[gL3.cur] / 1000u : 0u,
			    l3Min == kU32Max ? 0u : l3Min / 1000u, l3Max / 1000u, gL3.changes - prevL3Changes,
			    gDdr.cur, gDdr.ok, gDdr.fail, boosted ? 1u : 0u, framing ? 1u : 0u);
			sumUs = 0;
			for (unsigned id = 0; id < kDomains; ++id) {
				reqUs[id] = 0;
				stMin[id] = kU32Max;
				stMax[id] = 0;
				prevChanges[id] = gDom[id].changes;
			}
			l3Min = kU32Max;
			l3Max = 0;
			prevL3Changes = gL3.changes;
		}
		bool allFloor = !boosted && !framing;
		const unsigned quietLoadThr = effBlank ? 150u : 80u;
		for (unsigned id = 0; allFloor && id < kDomains; ++id) {
			if (bigOff && id != 0u) continue;
			if (gDom[id].cur != 0u || gDom[id].load >= quietLoadThr) allFloor = false;
		}
		cpuSleepMs = allFloor ? (effBlank ? (bigOff ? 250u : 100u) : 40u) : 10u;
	}
}

uint32_t
psciCall(uint32_t fn, uint32_t a1)
{
	register uint64_t x0 asm("x0") = fn;
	register uint64_t x1 asm("x1") = a1;
	register uint64_t x2 asm("x2") = 0;
	register uint64_t x3 asm("x3") = 0;
	asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	             :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return (uint32_t)x0;
}

void
psciProbeOnce()
{
	const uint32_t ver = psciCall(0x84000000u, 0u);
	const uint32_t susp = psciCall(0x8400000au, 0xc4000001u);
	const uint32_t off = psciCall(0x8400000au, 0x84000002u);
	const uint32_t mode = psciCall(0x8400000au, 0x8400000fu);
	IOLog("HOUJI-PSCI: ver=0x%x susp=0x%x off=0x%x mode=0x%x\n", ver, susp, off, mode);
}

uint32_t
readGccOnce(uint32_t gccOffset)
{
	const uint64_t page = 0x00100000ULL + (uint64_t)(gccOffset & ~0xfffu);
	IODeviceMemory *m = IODeviceMemory::withRange(page, 0x1000ULL);
	IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
	if (m) m->release();
	if (!map) return 0xdeadbeefu;
	const uint32_t val = *reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress() + (gccOffset & 0xfffu));
	map->release();
	return val;
}

void
socPowerAuditOnce()
{
	/* Mainline Linux v6.12 drivers/clk/qcom/gcc-sm8650.c read-only power-state audit. */
	const uint32_t usbGdsc = readGccOnce(0x39004u);
	const uint32_t usbMst  = readGccOnce(0x39018u);
	const uint32_t usbPipe = readGccOnce(0x39068u);
	const uint32_t pcie0   = readGccOnce(0x6b004u);
	const uint32_t pcie1   = readGccOnce(0x8d004u);
	const uint32_t pcie1P  = readGccOnce(0x8e000u);
	const uint32_t ufsG    = readGccOnce(0x77004u);
	const uint32_t ufsMem  = readGccOnce(0x9e000u);
	const uint32_t camAxi  = readGccOnce(0x26010u);
	const uint32_t vidAxi  = readGccOnce(0x32018u);
	const uint32_t dispAxi = readGccOnce(0x2700cu);
	IOLog("HOUJI SOC PWR: usb3=%08x/%08x/%08x pcie0=%08x pcie1=%08x/%08x ufs=%08x/%08x cam=%08x vid=%08x disp=%08x\n",
	    usbGdsc, usbMst, usbPipe, pcie0, pcie1, pcie1P, ufsG, ufsMem, camAxi, vidAxi, dispAxi);
}

void
usb3PowerDownOnce()
{
	/* Phase 1b: Fastboot leaves SM8650 USB30_PRIM GDSC + branch clocks ON (~150-250 mW).
	 * Gate with boot-arg houji-usb3-off=0 to disable. Uses exact Linux v6.12 gcc-sm8650.c offsets. */
	uint32_t usbEn = 0u;
	if (PE_parse_boot_argn("usb", &usbEn, sizeof(usbEn)) && usbEn != 0u) {
		IOLog("HOUJI USB3 OFF: skipped because usb=%u\n", usbEn);
		return;
	}
	uint32_t usbOff = 1u;
	PE_parse_boot_argn("houji-usb3-off", &usbOff, sizeof(usbOff));
	if (!usbOff) {
		IOLog("HOUJI USB3 OFF: skipped by boot-arg houji-usb3-off=0\n");
		return;
	}

	IODeviceMemory *m39 = IODeviceMemory::withRange(0x00139000ULL, 0x1000ULL);
	IOMemoryMap *map39 = m39 ? m39->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m39) m39->release();
	if (!map39) {
		IOLog("HOUJI USB3 OFF: map 0x139000 failed\n");
		return;
	}
	const uintptr_t b39 = static_cast<uintptr_t>(map39->getVirtualAddress());
	auto rd39 = [b39](uint32_t o) -> uint32_t {
		return *reinterpret_cast<const volatile uint32_t *>(b39 + o);
	};
	auto wr39 = [b39](uint32_t o, uint32_t v) {
		*reinterpret_cast<volatile uint32_t *>(b39 + o) = v;
		__asm__ volatile ("dsb sy" ::: "memory");
	};

	const uint32_t gdsc0 = rd39(0x004u);
	const uint32_t mst0  = rd39(0x018u);
	const uint32_t slp0  = rd39(0x024u);
	const uint32_t mock0 = rd39(0x028u);
	const uint32_t aux0  = rd39(0x060u);
	const uint32_t caux0 = rd39(0x064u);
	const uint32_t pipe0 = rd39(0x068u);
	const uint32_t cnoc0 = rd39(0x088u);
	const uint32_t aggr0 = rd39(0x08cu);

	uint32_t dctl0 = 0xdeadbeefu;
	if ((gdsc0 & 0x80000000u) && !(mst0 & 0x80000000u) && !(cnoc0 & 0x80000000u)) {
		IODeviceMemory *md = IODeviceMemory::withRange(0x0a60c000ULL, 0x1000ULL);
		IOMemoryMap *mapd = md ? md->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
		if (md) md->release();
		if (mapd) {
			const uintptr_t bd = static_cast<uintptr_t>(mapd->getVirtualAddress());
			volatile uint32_t *dctl = reinterpret_cast<volatile uint32_t *>(bd + 0x704u);
			const volatile uint32_t *dsts = reinterpret_cast<const volatile uint32_t *>(bd + 0x70cu);
			dctl0 = *dctl;
			if (dctl0 & 0x80000000u) {
				*dctl = dctl0 & ~0x80000000u;
				__asm__ volatile ("dsb sy" ::: "memory");
				for (unsigned i = 0; i < 50u; ++i) {
					if ((*dsts & (1u << 22)) != 0u) break;
					IODelay(100);
				}
			}
			mapd->release();
		}
	}

	if (pipe0 & 1u) {
		wr39(0x068u, pipe0 & ~1u);
		IODelay(50);
	}
	static const uint32_t kBranches[] = { 0x064u, 0x060u, 0x028u, 0x024u, 0x018u, 0x088u, 0x08cu };
	for (unsigned k = 0; k < sizeof(kBranches) / sizeof(kBranches[0]); ++k) {
		const uint32_t off = kBranches[k];
		const uint32_t cur = rd39(off);
		if (cur & 1u) {
			wr39(off, cur & ~1u);
			for (unsigned i = 0; i < 200u; ++i) {
				if (rd39(off) & 0x80000000u) break;
				IODelay(10);
			}
		}
	}

	if ((gdsc0 & 0x80000000u) || !(gdsc0 & 1u)) {
		wr39(0x004u, rd39(0x004u) | 1u);
		for (unsigned i = 0; i < 500u; ++i) {
			if (!(rd39(0x004u) & 0x80000000u)) break;
			IODelay(10);
		}
	}

	const uint32_t gdsc1 = rd39(0x004u);
	const uint32_t mst1  = rd39(0x018u);
	const uint32_t pipe1 = rd39(0x068u);
	const uint32_t cnoc1 = rd39(0x088u);
	const uint32_t aggr1 = rd39(0x08cu);
	map39->release();

	uint32_t phyg0 = 0xdeadbeefu, phyg1 = 0xdeadbeefu;
	IODeviceMemory *m50 = IODeviceMemory::withRange(0x00150000ULL, 0x1000ULL);
	IOMemoryMap *map50 = m50 ? m50->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m50) m50->release();
	if (map50) {
		volatile uint32_t *pg = reinterpret_cast<volatile uint32_t *>(map50->getVirtualAddress() + 0x018u);
		phyg0 = *pg;
		if ((phyg0 & 0x80000000u) || !(phyg0 & 1u)) {
			*pg = phyg0 | 1u;
			__asm__ volatile ("dsb sy" ::: "memory");
			for (unsigned i = 0; i < 500u; ++i) {
				if (!(*pg & 0x80000000u)) break;
				IODelay(10);
			}
		}
		phyg1 = *pg;
		map50->release();
	}

	IOLog("HOUJI USB3 OFF: gdsc=%08x->%08x phyg=%08x->%08x mst=%08x->%08x pipe=%08x->%08x "
	      "axi=%08x/%08x->%08x/%08x aux=%08x/%08x slp=%08x mock=%08x dctl=%08x\n",
	    gdsc0, gdsc1, phyg0, phyg1, mst0, mst1, pipe0, pipe1,
	    cnoc0, aggr0, cnoc1, aggr1, aux0, caux0, slp0, mock0, dctl0);
}

void
hotplugWaitMs(uint32_t ms)
{
	if (__atomic_exchange_n(&gHotplugWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		return;
	}
	assert_wait_timeout((event_t)&gHotplugWakeEvent, THREAD_UNINT, ms, kMillisecondScale);
	if (__atomic_exchange_n(&gHotplugWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
	(void)__atomic_exchange_n(&gHotplugWakeEvent, 0u, __ATOMIC_ACQ_REL);
}

void
hotplugWorker(void *, wait_result_t)
{
	uint32_t en = 1u;
	PE_parse_boot_argn("houji-cpu-hotplug", &en, sizeof(en));
	if (!en) {
		IOLog("HOUJI-HOTPLUG: disabled by boot-arg houji-cpu-hotplug=0\n");
		return;
	}
	const int minCpu = (en == 3u) ? 1 : 2;
	IOSleep(15000);
	houji_cpu_hotplug_set_enabled(1);
	IOLog("HOUJI-HOTPLUG: armed (blank>=3s -> PSCI CPU_OFF cpu%d..7; wake -> PSCI CPU_ON prio=81)\n", minCpu);

	uint32_t offlineMask = 0u;
	uint64_t blankSinceNs = 0ULL;
	uint32_t offCycles = 0u, onCycles = 0u, failCount = 0u;

	for (;;) {
		const bool earlyWake = (__atomic_exchange_n(&gHotplugEarlyWake, 0u, __ATOMIC_ACQ_REL) != 0u);
		const bool wakeBoost = (nowNs() < __atomic_load_n(&gWakeBoostUntilNs, __ATOMIC_ACQUIRE));
		const bool blank = (houji_panel_is_blank() != 0);
		if (!blank || earlyWake || wakeBoost) {
			blankSinceNs = 0ULL;
			if (offlineMask != 0u) {
				const uint64_t t0 = nowUs();
				uint32_t brought = 0u;
				int lastErr = 0;
				for (int c = minCpu; c <= 7; ++c) {
					if (!(offlineMask & (1u << c))) continue;
					const int rc = houji_cpu_online(c);
					if (rc == 0) {
						offlineMask &= ~(1u << c);
						brought |= (1u << c);
					} else {
						lastErr = rc;
						++failCount;
					}
				}
				if ((offlineMask & 0xfcu) == 0u) {
					__atomic_store_n(&gBigCoresOffline, 0u, __ATOMIC_RELEASE);
					if (__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE) != 0u) {
						__atomic_store_n(&gWakeEvent, 1u, __ATOMIC_RELEASE);
						thread_wakeup((event_t)&gWakeEvent);
					}
				}
				++onCycles;
				IOLog("HOUJI-HOTPLUG: onlined mask=0x%02x rem=0x%02x err=%d cycles=%u/%u fails=%u in %u ms (early=%u)\n",
				    brought, offlineMask, lastErr, offCycles, onCycles, failCount,
				    (unsigned)((nowUs() - t0) / 1000ULL), earlyWake ? 1u : 0u);
			}
			hotplugWaitMs(500u);
			continue;
		}

		const uint64_t tNow = nowNs();
		if (blankSinceNs == 0ULL) {
			blankSinceNs = tNow;
		}
		const bool sscReady = (!&houji_ssc_boot_ready || houji_ssc_boot_ready() != 0 || tNow >= 120000000000ULL);
		if (offlineMask == 0u && sscReady && (tNow - blankSinceNs) >= 3000000000ULL && failCount < 6u) {
			for (unsigned id = 1u; id < kDomains; ++id) {
				if (!gDom[id].bad && gDom[id].cur != 0u) {
					(void)vote(id, 0u);
				}
			}
			const uint64_t t0 = nowUs();
			bool aborted = false;
			int lastErr = 0;
			for (int c = 7; c >= minCpu; --c) {
				if (houji_panel_is_blank() == 0 ||
				    __atomic_load_n(&gHotplugEarlyWake, __ATOMIC_ACQUIRE) != 0u ||
				    nowNs() < __atomic_load_n(&gWakeBoostUntilNs, __ATOMIC_ACQUIRE)) {
					aborted = true;
					break;
				}
				const int rc = houji_cpu_offline(c);
				if (rc == 0) {
					offlineMask |= (1u << c);
				} else {
					lastErr = rc;
					++failCount;
					break;
				}
			}
			if (aborted) {
				continue;
			}
			if ((offlineMask & 0xfcu) == 0xfcu) {
				__atomic_store_n(&gBigCoresOffline, 1u, __ATOMIC_RELEASE);
			}
			++offCycles;
			IOLog("HOUJI-HOTPLUG: offlined mask=0x%02x err=%d cycles=%u/%u fails=%u in %u ms\n",
			    offlineMask, lastErr, offCycles, onCycles, failCount,
			    (unsigned)((nowUs() - t0) / 1000ULL));
		}
		hotplugWaitMs(500u);
	}
}


bool
start()
{
	if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
		return __atomic_load_n(&gCpuDvfsActive, __ATOMIC_ACQUIRE) != 0;
	}
	psciProbeOnce();
	socPowerAuditOnce();
	usb3PowerDownOnce();
	PE_parse_boot_argn("houji_cpu_turbo", &gCpuTurbo, sizeof(gCpuTurbo));
	for (unsigned id = 0; id < kDomains; ++id) {
		if (!initDomain(id)) {
			IOLog("HOUJI CPU DVFS: d=%u factory LUT validation refused; falling back\n", id);
			return false;
		}
	}
	uint32_t bootBoostInit = 1u;
	PE_parse_boot_argn("houji-boot-boost", &bootBoostInit, sizeof(bootBoostInit));
	for (unsigned id = 0; id < kDomains; ++id) {
		Thermal::setCpuLevels(id, gDom[id].n);
		if (bootBoostInit && gDom[id].n > 2u) {
			(void)vote(id, gDom[id].n - 1u);
		}
	}
	initL3();
	if (bootBoostInit && gL3.ready && gL3.n > 2u) {
		voteL3(gL3.n - 1u);
	}
	Thermal::start();
	__atomic_store_n(&gCpuDvfsActive, 1u, __ATOMIC_RELEASE);
	thread_t t = nullptr;
	if (kernel_thread_start_priority(worker, nullptr, 63, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
		thread_t ht = nullptr;
		if (kernel_thread_start_priority(hotplugWorker, nullptr, 81, &ht) == KERN_SUCCESS) {
			thread_deallocate(ht);
		}
		return true;
	}
	__atomic_store_n(&gCpuDvfsActive, 0u, __ATOMIC_RELEASE);
	return false;
}
} // namespace CpuDvfs

// ---- Runtime GPU GMU HFI Dynamic Governor ----
namespace GpuDvfs {
uint32_t gStarted = 0;
uint32_t gWakeEvent = 0;
unsigned gBootLevel = HOUJI_GPU_BOOT_LEVEL;

bool
waitMs(uint32_t ms)
{
	if (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		return true;
	}
	assert_wait_timeout((event_t)&gWakeEvent, THREAD_UNINT, ms, kMillisecondScale);
	if (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return true;
	}
	const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
	const bool early = (__atomic_exchange_n(&gWakeEvent, 0u, __ATOMIC_ACQ_REL) != 0u) || (wr == THREAD_AWAKENED);
	return early;
}

bool
readXoPair(uint32_t loReg, uint32_t hiReg, uint64_t *out)
{
	uint32_t h1 = 0, lo = 0, h2 = 0;
	if (nx769j_gpu::gmuReadCore(hiReg, &h1) ||
	    nx769j_gpu::gmuReadCore(loReg, &lo) ||
	    nx769j_gpu::gmuReadCore(hiReg, &h2)) {
		return false;
	}
	if (h2 != h1 && nx769j_gpu::gmuReadCore(loReg, &lo)) {
		return false;
	}
	*out = ((uint64_t)h2 << 32) | lo;
	return true;
}

bool
readBusyXo(uint64_t *out)
{
	return readXoPair(0x5044u, 0x5045u, out);
}

bool
readIfpcXo(uint64_t *out)
{
	return readXoPair(0x504cu, 0x504du, out);
}

void
worker(void *, wait_result_t)
{
	unsigned maxMhz = 0;
	PE_parse_boot_argn("gpu_max_mhz", &maxMhz, sizeof(maxMhz));
	unsigned userCap = houjiGpuCapMhz(maxMhz);
	if (!userCap) {
		userCap = HOUJI_GPU_DEFAULT_CAP;
	}
	uint32_t enable = 0, select = 0;
	if (nx769j_gpu::gmuReadCore(0x5040u, &enable) ||
	    nx769j_gpu::gmuReadCore(0x5041u, &select) ||
	    enable != 1u || (select & 0xffu) != 32u) {
		IOLog("HOUJI GPU DVFS: XO busy counter invalid (en=%u sel=%x); runtime votes disabled\n", enable, select);
		return;
	}
	uint64_t lastBusy = 0, lastIfpc = 0;
	if (!readBusyXo(&lastBusy)) {
		IOLog("HOUJI GPU DVFS: initial XO read failed; runtime votes disabled\n");
		return;
	}
	const bool haveIfpcCtr = readIfpcXo(&lastIfpc);
	unsigned level = gBootLevel;
	if (!houjiGpuOppFreqKhz(level)) {
		level = HOUJI_GPU_BOOT_LEVEL;
	}
	unsigned bw0Arg = 1u;
	PE_parse_boot_argn("houji_gpu_bw0", &bw0Arg, sizeof(bw0Arg));
	bool bwZeroAllowed = (bw0Arg != 0u);
	bool bwZeroed = false;
	unsigned ifpcHoldArg = 1u;
	PE_parse_boot_argn("houji_gpu_ifpc_hold", &ifpcHoldArg, sizeof(ifpcHoldArg));
	const bool ifpcHoldAllowed = (ifpcHoldArg != 0u) && nx769j_gpu::gpuIfpcArmed();
	bool ifpcHeld = false;
	IOLog("HOUJI GPU DVFS INIT: levels=1..%u (231..%u MHz) boot=%u (%u MHz) cap=%u (%u MHz) bw0=%u ifpc=%u hold=%u; GMU HFI + XO + TSENS p3x-12\n",
	    HOUJI_GPU_OPP_COUNT, houjiGpuOppFreqKhz(HOUJI_GPU_OPP_COUNT) / 1000u, level, houjiGpuOppFreqKhz(level) / 1000u,
	    userCap, houjiGpuOppFreqKhz(userCap) / 1000u, bwZeroAllowed ? 1u : 0u, nx769j_gpu::gpuIfpcArmed() ? 1u : 0u,
	    ifpcHoldAllowed ? 1u : 0u);

	HoujiGpuGovernorPolicy policy = {};
	uint64_t lastUs = nowUs();
	uint64_t reportUs = lastUs;
	uint64_t idleAt = lastUs;
	uint64_t wakeUntil = 0, touchWakeUntil = 0, lastTouchBurst = 0;
	uint64_t lastSubmits = houji_gpu_submit_activity();
	uint64_t winNs = 0, busyTotalNs = 0, atMinNs = 0, atMaxNs = 0, bwZeroNs = 0, ifpcHoldNs = 0, ifpcCount = 0;
	bool isIdle = false;
	unsigned changes = 0, failed = 0, invalid = 0, busyPermille = 0;

	auto releaseIfpcHold = [&]() {
		if (ifpcHeld) {
			nx769j_gpu::gpuIfpcHoldRelease();
			ifpcHeld = false;
		}
	};

	unsigned gpuSleepMs = 10u;
	for (;;) {
		const bool wokeEarly = waitMs(gpuSleepMs);
		const uint64_t now = nowUs();
		const uint64_t us = now - lastUs;
		if (us < 8000ULL && !wokeEarly) {
			continue;
		}
		uint64_t ns = us * 1000ULL;
		uint64_t busyNs = 0;
		if (us >= 1000ULL) {
			uint64_t busy = 0;
			if (!readBusyXo(&busy)) {
				releaseIfpcHold();
				IOLog("HOUJI GPU DVFS FAIL: XO read error; isolating runtime votes\n");
				return;
			}
			const uint64_t delta = busy - lastBusy;
			lastBusy = busy;
			lastUs = now;
			if (delta > us * 192ULL / 10ULL + 19200ULL) {
				++invalid;
				continue;
			}
			busyNs = delta * 625ULL / 12ULL;
			if (busyNs > ns) {
				busyNs = ns;
			}
			busyPermille = (unsigned)(busyNs * 1000ULL / ns);
		} else {
			lastUs = now;
		}
		if (ifpcHeld) {
			ifpcHoldNs += ns;
		}
		uint64_t curIfpc = 0;
		if (haveIfpcCtr && readIfpcXo(&curIfpc)) {
			const uint64_t dIfpc = curIfpc - lastIfpc;
			lastIfpc = curIfpc;
			if (dIfpc < 1000000ULL) {
				ifpcCount += dIfpc;
			}
		}
		winNs += ns;
		busyTotalNs += busyNs;
		if (level == 1u) {
			atMinNs += ns;
			if (bwZeroed) {
				bwZeroNs += ns;
			}
		} else if (level >= userCap) {
			atMaxNs += ns;
		}

		const bool blank = (houji_panel_is_blank() != 0);
		const bool wakeBoost = (nowNs() < __atomic_load_n(&gWakeBoostUntilNs, __ATOMIC_ACQUIRE));
		const bool effBlank = blank && !wakeBoost;
		const uint64_t touchAbs = __atomic_load_n(&gTouchTime, __ATOMIC_RELAXED);
		uint64_t touchNs = kU64Max;
		if (touchAbs) {
			const uint64_t curAbs = mach_absolute_time();
			if (curAbs >= touchAbs) {
				absolutetime_to_nanoseconds(curAbs - touchAbs, &touchNs);
			}
		}
		const bool touchActive = !effBlank && (touchNs < 350000000ULL);
		const uint64_t dispWaitAbs = __atomic_load_n(&gDisplayWaitTime, __ATOMIC_RELAXED);
		uint64_t dispWaitNs = kU64Max;
		if (dispWaitAbs) {
			const uint64_t curAbs = mach_absolute_time();
			if (curAbs >= dispWaitAbs) {
				absolutetime_to_nanoseconds(curAbs - dispWaitAbs, &dispWaitNs);
			}
		}
		const bool dispWaitActive = !effBlank && (dispWaitNs < 40000000ULL);

		const uint64_t submits = houji_gpu_submit_activity();
		const unsigned queued = houji_gpu_outstanding();
		const bool hadSubmit = (submits != lastSubmits);
		const bool active = (busyNs != 0) || hadSubmit || (queued != 0);
		/* A750 XOCLK0 has ~0.12% idle background noise even with 0 submits; gate bw=0 on <1% busy + 0 submits. */
		const bool gpuIdleForBw = !hadSubmit && (queued == 0u) && (busyPermille < 10u);
		if (nx769j_gpu::gpuIfpcArmed() && !ifpcHeld && !hadSubmit && queued == 0u) {
			uint32_t rbbmInt = 0;
			if (!nx769j_gpu::gmuReadCore(0x9315u, &rbbmInt) && (rbbmInt & 0x00120000u) != 0u) {
				/* Clear latched CP_CACHE_FLUSH_TS / CP_RB_DONE_TS so idle GX can enter IFPC. */
				nx769j_gpu::gpuWrite(0x0037u, rbbmInt & 0x00120000u);
			}
		}
		/* Only arm 578 MHz idle->active wake boost on real work or touch; ignore trivial 10 FPS idle swaps. */
		const bool realWork = (busyPermille >= 80u) || (queued != 0u) || dispWaitActive || (active && touchActive);
		lastSubmits = submits;
		if (!realWork && (now - idleAt) >= 80000ULL) {
			isIdle = true;
		}
		if (realWork && isIdle) {
			isIdle = false;
			wakeUntil = now + 50000ULL;
		}
		if (realWork) {
			idleAt = now;
		}

		const uint64_t burstAbs = __atomic_load_n(&gTouchBurstTime, __ATOMIC_RELAXED);
		uint64_t burstNs = 0;
		if (burstAbs) {
			absolutetime_to_nanoseconds(burstAbs, &burstNs);
		}
		(void)houjiGpuArmTouchWake(now, burstNs / 1000ULL, isIdle, &lastTouchBurst, &touchWakeUntil);

		unsigned thermal = Thermal::gpuCap();
		if (!thermal) {
			thermal = 1u;
		}
		static const unsigned kPressureGpuCap[4] = {HOUJI_GPU_OPP_COUNT, 11u, 8u, 5u};
		const unsigned pressure = houji_thermal_pressure_level();
		const unsigned pCap = kPressureGpuCap[pressure < 4u ? pressure : 3u];
		if (pCap < thermal) {
			thermal = pCap;
		}
		const unsigned cap = thermal < userCap ? thermal : userCap;
		const unsigned wake = ((now < wakeUntil || dispWaitActive || wakeBoost) ? 1u : 0u) | (now < touchWakeUntil ? 2u : 0u);
		const unsigned want = houjiGpuChoose(&policy, level, cap, busyPermille, realWork ? 1u : 0u,
		    touchActive ? 1u : 0u, wake, queued);
		if (!houjiGpuOppFreqKhz(want)) {
			releaseIfpcHold();
			IOLog("HOUJI GPU DVFS FAIL: invalid policy output %u; isolating\n", want);
			return;
		}
		if (ifpcHoldAllowed) {
			/* Hold GMU OOB GPU_SET during active 120 Hz framing/touch to eliminate inter-frame
			 * 300 us IFPC GX power-collapse + 74-reg pwrup replay; release after ~60 ms quiet so
			 * idle drops cleanly back to 231 MHz + bw=0 + IFPC with zero idle power penalty. */
			const bool wantIfpcHold = !effBlank &&
			    (realWork || queued != 0u || touchActive || dispWaitActive || busyPermille >= 30u || wake != 0u || (ifpcHeld && policy.quiet < 5u));
			if (wantIfpcHold && !ifpcHeld) {
				ifpcHeld = nx769j_gpu::gpuIfpcHoldAcquire();
			} else if (!wantIfpcHold && ifpcHeld) {
				releaseIfpcHold();
			}
		}
		bool wantZeroBw = bwZeroAllowed && (want == 1u) && gpuIdleForBw && !wake && !ifpcHeld && (effBlank || policy.quiet >= 8u);
		if (want != level || wantZeroBw != bwZeroed) {
			unsigned perf = 0, bw = 0, err = 0;
			int rc = nx769j_gpu::gpuVotePerfBw(want, wantZeroBw, &perf, &bw, &err);
			if (rc != 0 && wantZeroBw) {
				IOLog("HOUJI GPU DVFS: bw=0 rejected (rc=%d fw-err=%x); falling back to bw=1\n", rc, err);
				bwZeroAllowed = false;
				wantZeroBw = false;
				rc = nx769j_gpu::gpuVotePerfBw(want, false, &perf, &bw, &err);
			}
			if (rc != 0) {
				++failed;
				releaseIfpcHold();
				IOLog("HOUJI GPU DVFS FAIL: want=%u rc=%d perf=%u bw=%u fw-err=%x; isolating\n",
				    want, rc, perf, bw, err);
				return;
			}
			level = want;
			bwZeroed = wantZeroBw;
			++changes;
		}

		if (now - reportUs >= 10000000ULL) {
			reportUs = now;
			uint32_t gxSt = 0, pwrSt = 0, rintSt = 0;
			(void)nx769j_gpu::gmuReadCore(0x50d0u, &gxSt);
			(void)nx769j_gpu::gmuReadCore(0x50ecu, &pwrSt);
			(void)nx769j_gpu::gmuReadCore(0x9315u, &rintSt);
			uint32_t gpuIrqs = 0, gpuSw = 0, gpuIrqOn = 0;
			nx769j_gpu::gpuIrqStats(&gpuIrqs, &gpuSw, &gpuIrqOn);
			IOLog("HOUJI GPU DVFS: lvl=%u MHz=%u cap=%u therm=%u busy=%u chg=%u fail=%u inv=%u "
			      "win-ms=%llu busy-ms=%llu at231-ms=%llu bw0-ms=%llu hold-ms=%llu ifpc-cnt=%llu atMax-ms=%llu rsn=%u wptr-f=%u/%u/%u irq=%u/%u sw=%u fw=%llu/%llu gx=%x pwr=%x ri=%x\n",
			    level, houjiGpuOppFreqKhz(level) / 1000u, cap, thermal, busyPermille, changes, failed, invalid,
			    (unsigned long long)(winNs / 1000000ULL), (unsigned long long)(busyTotalNs / 1000000ULL),
			    (unsigned long long)(atMinNs / 1000000ULL), (unsigned long long)(bwZeroNs / 1000000ULL),
			    (unsigned long long)(ifpcHoldNs / 1000000ULL),
			    (unsigned long long)ifpcCount, (unsigned long long)(atMaxNs / 1000000ULL),
			    policy.reason, (unsigned)native_adreno_wptr_fence[1], (unsigned)native_adreno_wptr_fence[2], (unsigned)native_adreno_wptr_fence[3],
			    gpuIrqOn, gpuIrqs, gpuSw, (unsigned long long)native_adreno_fence_wake[0], (unsigned long long)native_adreno_fence_wake[3],
			    gxSt, pwrSt, rintSt);
		}
		gpuSleepMs = (level == 1u && bwZeroed && !ifpcHeld && gpuIdleForBw && !touchActive) ? (effBlank ? 500u : 40u) : 10u;
	}
}

void
start(unsigned bootLevel)
{
	if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
		return;
	}
	gBootLevel = bootLevel;
	Thermal::start();
	thread_t t = nullptr;
	if (kernel_thread_start_priority(worker, nullptr, 63, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		IOLog("HOUJI GPU DVFS: worker thread failed to start\n");
	}
}
} // namespace GpuDvfs
} // namespace

extern "C" {
uint32_t
houji_dvfs_flags(void)
{
	if (!__atomic_load_n(&gDvfsParsed, __ATOMIC_ACQUIRE)) {
		uint32_t v = 3u;
		PE_parse_boot_argn("houji_dvfs", &v, sizeof(v));
		__atomic_store_n(&gDvfsFlags, v, __ATOMIC_RELAXED);
		__atomic_store_n(&gDvfsParsed, 1u, __ATOMIC_RELEASE);
	}
	return __atomic_load_n(&gDvfsFlags, __ATOMIC_RELAXED);
}

void
houji_dvfs_touch(void)
{
	const uint64_t now = mach_absolute_time();
	uint64_t prev = __atomic_load_n(&gTouchTime, __ATOMIC_RELAXED);
	while (now > prev &&
	    !__atomic_compare_exchange_n(&gTouchTime, &prev, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	if (now <= prev) {
		return;
	}
	uint64_t gapNs = 0;
	if (prev) {
		absolutetime_to_nanoseconds(now - prev, &gapNs);
	}
	if (!prev || gapNs >= 30000000ULL) {
		uint64_t old = __atomic_load_n(&gTouchBurstTime, __ATOMIC_RELAXED);
		while (now > old &&
		    !__atomic_compare_exchange_n(&gTouchBurstTime, &old, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		}
		if (__atomic_load_n(&GpuDvfs::gStarted, __ATOMIC_ACQUIRE) != 0u) {
			__atomic_store_n(&GpuDvfs::gWakeEvent, 1u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&GpuDvfs::gWakeEvent);
		}
		if (__atomic_load_n(&CpuDvfs::gStarted, __ATOMIC_ACQUIRE) != 0u) {
			__atomic_store_n(&CpuDvfs::gWakeEvent, 1u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&CpuDvfs::gWakeEvent);
		}
	}
}

void
houji_dvfs_display_wait(void)
{
	const uint64_t now = mach_absolute_time();
	uint64_t lastObs = __atomic_load_n(&gDispWaitLastAbs, __ATOMIC_RELAXED);
	while (now > lastObs &&
	    !__atomic_compare_exchange_n(&gDispWaitLastAbs, &lastObs, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	if (now <= lastObs) {
		return;
	}
	uint64_t obsGapNs = kU64Max;
	if (lastObs) {
		absolutetime_to_nanoseconds(now - lastObs, &obsGapNs);
	}
	// boot67: Ignore isolated <=15 Hz idle ticks (e.g. Home Screen Clock icon at 10 Hz / 100 ms)
	// so idle stays at 231 MHz + bw=0 + IFPC + 364 MHz L3 + ddr=0. Only wake GPU on touch (<300 ms)
	// or consecutive display fence waits <45 ms apart (>=22 Hz real animation/scroll/video).
	uint32_t streak = 0u;
	if (obsGapNs < 45000000ULL) {
		streak = __atomic_add_fetch(&gDispWaitFastStreak, 1u, __ATOMIC_RELAXED);
	} else {
		__atomic_store_n(&gDispWaitFastStreak, 0u, __ATOMIC_RELAXED);
	}
	const uint64_t touchAbs = __atomic_load_n(&gTouchTime, __ATOMIC_RELAXED);
	uint64_t touchAgeNs = kU64Max;
	if (touchAbs && now >= touchAbs) {
		absolutetime_to_nanoseconds(now - touchAbs, &touchAgeNs);
	}
	if (touchAgeNs >= 300000000ULL && streak == 0u) {
		return;
	}
	uint64_t prev = __atomic_load_n(&gDisplayWaitTime, __ATOMIC_RELAXED);
	while (now > prev &&
	    !__atomic_compare_exchange_n(&gDisplayWaitTime, &prev, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	if (now <= prev) {
		return;
	}
	uint64_t gapNs = kU64Max;
	if (prev) {
		absolutetime_to_nanoseconds(now - prev, &gapNs);
	}
	if (!prev || gapNs >= 2000000ULL) {
		if (__atomic_load_n(&GpuDvfs::gStarted, __ATOMIC_ACQUIRE) != 0u) {
			__atomic_store_n(&GpuDvfs::gWakeEvent, 1u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&GpuDvfs::gWakeEvent);
		}
	}
}

void
houji_cpu_hotplug_wake_hint(void)
{
	__atomic_store_n(&gWakeBoostUntilNs, nowNs() + 2500000000ULL, __ATOMIC_RELEASE);
	__atomic_store_n(&CpuDvfs::gHotplugEarlyWake, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&CpuDvfs::gHotplugWakeEvent, 1u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&CpuDvfs::gHotplugWakeEvent);
	if (__atomic_load_n(&CpuDvfs::gStarted, __ATOMIC_ACQUIRE) != 0u) {
		__atomic_store_n(&CpuDvfs::gWakeEvent, 1u, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&CpuDvfs::gWakeEvent);
	}
	if (__atomic_load_n(&GpuDvfs::gStarted, __ATOMIC_ACQUIRE) != 0u) {
		__atomic_store_n(&GpuDvfs::gWakeEvent, 1u, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&GpuDvfs::gWakeEvent);
	}
}

int
houji_cpu_dvfs_start(void)
{
	return CpuDvfs::start() ? 1 : 0;
}

int
houji_cpu_dvfs_active(void)
{
	return __atomic_load_n(&gCpuDvfsActive, __ATOMIC_ACQUIRE) ? 1 : 0;
}

void
houji_gpu_dvfs_start(unsigned bootLevel)
{
	GpuDvfs::start(bootLevel);
}
}

static IOLock *gHoujiRpmhTcs2Lock = nullptr;

extern "C" IOLock *houji_rpmh_tcs2_lock(void) {
	IOLock *cur = __atomic_load_n(&gHoujiRpmhTcs2Lock, __ATOMIC_ACQUIRE);
	if (cur) return cur;
	IOLock *fresh = IOLockAlloc();
	if (!fresh) return nullptr;
	IOLock *expected = nullptr;
	if (__atomic_compare_exchange_n(&gHoujiRpmhTcs2Lock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOLockFree(fresh);
	return expected;
}
