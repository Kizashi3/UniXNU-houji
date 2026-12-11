// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX769J Adreno 750 command processor start (nx769j-gpu=9) and zap shader (nx769j-gpu=10), after GpuPower.cpp left the GMU
// running and GX on. Ported from UniXNU-sheng package/GpuPowerProbe.cpp gpuStart / gpuHwInit / zapAndSecure (2d4b58b7,
// SM8550 / A740), with the A750 branches of Linux v6.16 a6xx_gpu.c hw_init:
//   - no hwcg table: a6xx_set_hwcg takes the global clock-gating path (RBBM_CLOCK_CNTL_GLOBAL, CGC_GLOBAL_LOAD_CMD,
//     CGC_P2S_TRIG_CMD, wait CGC_P2S_STATUS.TXDONE, CLOCK_CNTL_GLOBAL 0) after the GMU CGC mode/delay/hysteresis writes
//   - RB_CMP_DBG_ECO_CNTL bit 19 (bit 11 is the a7xx default) and TPL1_DBG_ECO_CNTL1 0xc0700
// UBWC (a6xx_calc_ubwc_config, a740 family), CP protect (a730_protect), APRIV and the A7XX interrupt mask equal A740's.
//
// Steps, each reported as a line: GPU context (bank 0, ASID 2, SMR 0/1 for streams 0/1), SQE copy without its first dword,
// hw_init, ring 0 and the power-up list, CP_INIT with a fence, then CP_MEM_WRITE of a known word into the scratch page with a
// second fence. Interrupts are not attached: completion is polled.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <stdarg.h>

extern "C" {
#include "AdrenoPM4.h"
extern const uint8_t native_adreno_sqe_firmware_image[];
extern const uint64_t native_adreno_sqe_firmware_image_size;
extern const uint8_t native_adreno_zap_image[];
extern const uint64_t native_adreno_zap_image_size;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
    uint32_t *readback, uint64_t *router);
bool native_adreno_preempt_irq(void);
void native_adreno_gpu_interrupt(uint32_t status);
int get_preemption_level(void);
extern volatile uint32_t native_adreno_cp_aperture[4];
volatile uint32_t native_gpu_irq[6];
volatile uint32_t native_gpu_preempt[8];
}
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoPwrup.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoA740HwInit.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoPreempt.h"
#include "GpuBridge.h"

namespace nx769j_gpu {
namespace {
// a6xx.xml (Linux v6.16), A7XX-only registers the A750 path uses beyond NativeAdrenoA740HwInit.h.
constexpr uint32_t kRbbmClockCntlGlobal = 0x000ad, kRbbmCgcGlobalLoadCmd = 0x0011e, kRbbmCgcP2sTrigCmd = 0x0011f;
constexpr uint32_t kRbbmCgcP2sStatus = 0x00122, kTpl1DbgEcoCntl1 = 0x0b602;
constexpr uint32_t kGbifScacheCntl0 = 0x03c01, kGbifScacheCntl1 = 0x03c02; // a6xx.xml GBIF_SCACHE_CNTL0/1
constexpr uint32_t kGmuCgcMode = 0x00020202;   // a6xx_catalog.c A750 gmu_cgc_mode

// SM8650 (pineapple / houji) LLCC v5.0 4-bank system-level cache activation (sm8650.dtsi @ 0x25000000,
// broadcast @ 0x25800000): SCID 9 Graphics (3096 KiB) + SCID 11 GPUHTW (512 KiB).
// Boot-arg kill-switch: houji-gpu-llcc=0 (default 1).
struct HoujiLlccSliceState {
	unsigned stage;
	uint32_t version, banks, config, ways, before, after, route[2];
};
HoujiLlccSliceState gLlccGfx{}, gLlccHtw{};

struct HoujiLlccMap {
	IOMemoryMap *map = nullptr;
	uintptr_t va = 0;
	~HoujiLlccMap() { if (map) map->release(); }
	bool open(uint64_t phys, bool writable) {
		IODeviceMemory *m = IODeviceMemory::withRange(phys, 0x1000ULL);
		if (!m) return false;
		map = m->map(kIOMapAnywhere | kIOMapInhibitCache | (writable ? 0 : kIOMapReadOnly));
		m->release();
		va = map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0;
		return va != 0;
	}
	uint32_t rd(uint32_t off) const {
		const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(va + off);
		__asm__ volatile("dmb oshld" ::: "memory");
		return v;
	}
	void wr(uint32_t off, uint32_t val) const {
		__asm__ volatile("dmb oshst" ::: "memory");
		*reinterpret_cast<volatile uint32_t *>(va + off) = val;
	}
};

void activateGpuLlccSlice(HoujiLlccSliceState &s, uint32_t slice, bool walk)
{
	constexpr uint64_t kBase = 0x25000000ULL;
	constexpr uint64_t kBroadcast = 0x25800000ULL;
	const uint32_t capacityKiB = walk ? 512u : 3096u;
	const uint32_t attr = ((capacityKiB * 1024u / 4u / 64u) << 16) | (1u << 4) | (walk ? (1u << 3) : 0u);
	s = {};
	s.stage = 1;
	HoujiLlccMap common;
	if (!common.open(kBase + 0x34000ULL, false)) return;
	s.version = common.rd(0x0u);
	s.banks = common.rd(0xcu) >> 28;
	if ((s.version >> 24) != 5u || s.banks != 4u) return;

	HoujiLlccMap configs[4], states[4];
	bool active = true;
	unsigned emptyBanks = 0;
	const uint32_t bit = 1u << slice;
	constexpr uint32_t kRegs[] = {0xf00, 0xf0c, 0xf10, 0xf14, 0xf18, 0xf1c,
	                              0xf20, 0xf24, 0xf28, 0xf30, 0xf2c};
	constexpr unsigned kRegCount = sizeof(kRegs) / sizeof(kRegs[0]);
	uint32_t original[kRegCount]{}, wanted[kRegCount]{};

	for (unsigned i = 0; i < 4u; ++i) {
		if (!configs[i].open(kBase + (uint64_t)i * 0x200000ULL + 0x21000ULL, false)) return;
		if (!states[i].open(kBase + (uint64_t)i * 0x200000ULL + (uint64_t)slice * 0x1000ULL, false)) return;
		s.config = configs[i].rd(4u + slice * 8u);
		s.ways = configs[i].rd(0x100u + slice * 4u);
		s.before = states[i].rd(4u);
		const uint32_t lowAttr = configs[i].rd(slice * 8u);
		if (lowAttr != 0u || ((s.before & 3u) != 1u && (s.before & 3u) != 2u)) return;
		const bool empty = (!s.config && !s.ways && (s.before & 3u) == 2u);
		if (empty) {
			++emptyBanks;
		} else if (s.config != attr || s.ways != 0xffffffu) {
			return;
		}
		for (unsigned j = 0; j < kRegCount; ++j) {
			const uint32_t obs = configs[i].rd(kRegs[j]);
			if ((obs == 0xffffffffu && kRegs[j] != 0xf30u) || (i > 0u && original[j] != obs)) return;
			original[j] = obs;
			wanted[j] = (!walk && kRegs[j] == 0xf2cu) ? (obs | bit) : (obs & ~bit);
			if (!empty && obs != wanted[j]) return;
		}
		active = active && ((s.before & 3u) == 1u);
	}
	if (emptyBanks) {
		if (emptyBanks != 4u) return;
		HoujiLlccMap bcastCfg;
		if (!bcastCfg.open(kBroadcast + 0x21000ULL, true)) return;
		for (unsigned j = 0; j < kRegCount; ++j) {
			if (bcastCfg.rd(kRegs[j]) != original[j]) return;
		}
		bcastCfg.wr(4u + slice * 8u, attr);
		bcastCfg.wr(0x100u + slice * 4u, 0xffffffu);
		for (unsigned j = 0; j < kRegCount; ++j) {
			if (original[j] != wanted[j]) bcastCfg.wr(kRegs[j], wanted[j]);
		}
		__asm__ volatile("dsb sy" ::: "memory");
		bool verified = true;
		for (unsigned i = 0; i < 4u && verified; ++i) {
			s.config = configs[i].rd(4u + slice * 8u);
			s.ways = configs[i].rd(0x100u + slice * 4u);
			verified = (s.config == attr && s.ways == 0xffffffu);
			for (unsigned j = 0; j < kRegCount && verified; ++j) {
				if (configs[i].rd(kRegs[j]) != wanted[j]) verified = false;
			}
		}
		if (!verified) {
			for (unsigned j = 0; j < kRegCount; ++j) {
				if (original[j] != wanted[j]) bcastCfg.wr(kRegs[j], original[j]);
			}
			bcastCfg.wr(0x100u + slice * 4u, 0u);
			bcastCfg.wr(4u + slice * 8u, 0u);
			__asm__ volatile("dsb sy" ::: "memory");
			return;
		}
	}
	s.stage = 2;
	s.after = s.before;
	if (!active) {
		HoujiLlccMap bcastCtl;
		if (!bcastCtl.open(kBroadcast + (uint64_t)slice * 0x1000ULL, true)) return;
		bcastCtl.wr(0u, 3u);
		__asm__ volatile("dsb sy" ::: "memory");
		bcastCtl.wr(0u, 2u);
		__asm__ volatile("dsb sy" ::: "memory");
		for (unsigned us = 0; us < 100u; ++us) {
			active = true;
			for (unsigned i = 0; i < 4u; ++i) {
				s.after = states[i].rd(4u);
				active = active && ((s.after & 0x13u) == 0x11u);
			}
			if (active) break;
			IODelay(1);
		}
		if (!active) return;
		bcastCtl.wr(8u, 1u);
		__asm__ volatile("dsb sy" ::: "memory");
	}
	s.stage = 3;
}

void configureGpuLlcc()
{
	unsigned enabled = 1u;
	PE_parse_boot_argn("houji-gpu-llcc", &enabled, sizeof(enabled));
	if (!enabled) {
		IOLog("HOUJI-LLCC: disabled by boot-arg houji-gpu-llcc=0\n");
		return;
	}
	activateGpuLlccSlice(gLlccGfx, 9u, false);
	if (gLlccGfx.stage == 3u) {
		constexpr uint32_t kGfxSlice = 9u;
		const uint32_t route0 = (kGfxSlice << 10) | (1u << 8);
		const uint32_t route1 = kGfxSlice * 0x2108421u;
		const uint32_t prev0 = gpuRead(kGbifScacheCntl0);
		const uint32_t prev1 = gpuRead(kGbifScacheCntl1);
		if (prev0 != 0xffffffffu && prev1 != 0xffffffffu) {
			gpuWrite(kGbifScacheCntl1, route1);
			gpuWrite(kGbifScacheCntl0, route0);
			__asm__ volatile("dsb sy" ::: "memory");
			gLlccGfx.route[0] = gpuRead(kGbifScacheCntl0);
			gLlccGfx.route[1] = gpuRead(kGbifScacheCntl1);
			if (gLlccGfx.route[0] == route0 && gLlccGfx.route[1] == route1) {
				gLlccGfx.stage = 4u;
				activateGpuLlccSlice(gLlccHtw, 11u, true);
			} else {
				gpuWrite(kGbifScacheCntl0, prev0);
				gpuWrite(kGbifScacheCntl1, prev1);
				__asm__ volatile("dsb sy" ::: "memory");
			}
		}
	}
	IOLog("HOUJI-LLCC: gfx=stage%u(v=%x b=%u cfg=%x ways=%x st=%x->%x r0=%x r1=%x) htw=stage%u(st=%x->%x)\n",
	    gLlccGfx.stage, gLlccGfx.version, gLlccGfx.banks, gLlccGfx.config, gLlccGfx.ways,
	    gLlccGfx.before, gLlccGfx.after, gLlccGfx.route[0], gLlccGfx.route[1],
	    gLlccHtw.stage, gLlccHtw.before, gLlccHtw.after);
}

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
	char text[168];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	report(text);
}

NativeAdrenoGmuContextReport gContext;
NativeAdrenoGpuBuffer gBuffers[GpuBufferCount];
OSSharedPtr<IOMemoryMap> gMaps[GpuBufferCount];
volatile uint8_t *gCpu[GpuBufferCount];
NativeAdrenoRing gRing;
NativeAdrenoRing gRing1;
NativeAdrenoCpInit gCpInit;
bool gIrqWanted = true;
bool gPreemptWanted = true;
unsigned gPreemptMode = 1;
unsigned gPauseUs = 1000;
volatile bool gIrqAttached = false;
volatile uint32_t gIrqCount = 0;
volatile uint32_t gIrqLast = 0;
volatile uint32_t gIrqSeen = 0;
volatile uint32_t gIrqEmpty = 0;
thread_call_t gPreemptCall = nullptr;

void contextProgress(uint32_t s) { progress(0x90 + s); }

// Context bank 0 base in the SMMU window: banks follow 2^(NUMPAGENDXB+1) global pages.
size_t bank0()
{
	const uint32_t id1 = gContext.id1;
	if (!id1) {
		return 0;
	}
	const size_t page = (id1 >> 31) ? 0x10000 : 0x1000;
	const size_t base = page << (((id1 >> 28) & 7) + 1);
	return base + 0x800 <= smmuBytes() ? base : 0;
}

uint32_t fsr()
{
	const size_t b = bank0();
	return b ? *reinterpret_cast<volatile uint32_t *>(smmu() + b + 0x58) : 0xdead;
}

// MMU-500 ACTLR of the GPU bank: CMTLB | PREFETCH_DEEP with CPRE off (Linux arm_mmu500_reset clears CPRE in every bank), then a
// full TLB invalidate (TLBIALL +0x618, TLBSYNC +0x7f0, TLBSTATUS +0x7f4).
void setActlr()
{
	const size_t b = bank0();
	if (!b) {
		return;
	}
	volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(smmu());
	base[(b + 0x4) / 4] = 0x301;
	__builtin_arm_dsb(0xf);
	base[(b + 0x618) / 4] = 0;
	base[(b + 0x7f0) / 4] = 0;
	for (unsigned i = 0; i < 1000 && (base[(b + 0x7f4) / 4] & 1); ++i) {
		IODelay(1);
	}
}

void wr64(uint32_t reg, uint64_t value)
{
	gpuWrite(reg, uint32_t(value));
	gpuWrite(reg + 1, uint32_t(value >> 32));
}

// a6xx_set_hwcg(gpu, true) for a GPU without a hwcg table (A750).
bool setHwcg(uint32_t *polls)
{
	gmuWrite(A740_GPU_GMU_AO_GMU_CGC_MODE_CNTL, kGmuCgcMode);
	gmuWrite(A740_GPU_GMU_AO_GMU_CGC_DELAY_CNTL, 0x10111);
	gmuWrite(A740_GPU_GMU_AO_GMU_CGC_HYST_CNTL, 0x5555);
	gpuWrite(kRbbmClockCntlGlobal, 1);
	gpuWrite(kRbbmCgcGlobalLoadCmd, 1);
	gpuWrite(kRbbmCgcP2sTrigCmd, 1);
	bool done = false;
	for (*polls = 1; *polls <= 10 && !done; ++*polls) {
		done = gpuRead(kRbbmCgcP2sStatus) & 1;   // TXDONE
		if (!done) {
			IODelay(1);
		}
	}
	gpuWrite(kRbbmClockCntlGlobal, 0);
	return done;
}

// hw_init (a6xx_gpu.c v6.16), A750 branches, up to CP_SQE_INSTR_BASE; OOB GPU_SET is held by GpuPower.cpp.
bool hwInit()
{
	gpuWrite(A740_GBIF_HALT, 0);
	(void)gpuRead(A740_GBIF_HALT);
	gpuWrite(A740_RBBM_GBIF_HALT, 0);
	(void)gpuRead(A740_RBBM_GBIF_HALT);
	gpuWrite(A740_RBBM_SECVID_TSB_CNTL, 0);
	wr64(A740_RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	gpuWrite(A740_RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	uint32_t polls = 0;
	// nx769j-gpu-nocgc=1 leaves clock gating at the reset default (every unit clocked): a bring-up A/B test for whether the
	// A750 global clock-gating config is starving a unit (graphics hangs at the CCU cache-flush event while compute is fine).
	unsigned nocgc = 0;
	PE_parse_boot_argn("nx769j-gpu-nocgc", &nocgc, sizeof(nocgc));
	const bool cgc = nocgc ? true : setHwcg(&polls);
	gpuWrite(A740_RBBM_GBIF_CLIENT_QOS_CNTL, 0x2120212);
	gpuWrite(A740_UCHE_GBIF_GX_CONFIG, 0x10240e0);
	gpuWrite(A740_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	wr64(A740_UCHE_TRAP_BASE, 0x1fffffffff000ull);
	wr64(A740_UCHE_WRITE_THRU_BASE, 0x1fffffffff000ull);
	wr64(A740_UCHE_GMEM_RANGE_MIN, 0x1000000);                    // a740 family: SZ_16M
	wr64(A740_UCHE_GMEM_RANGE_MAX, 0x1000000 + 3 * 0x100000 - 1);  // A750 gmem 3 MiB
	gpuWrite(A740_UCHE_CACHE_WAYS, 1u << 23);
	gpuWrite(A740_CP_AHB_CNTL, 0x1);
	gpuWrite(A740_RBBM_PERFCTR_CNTL, 0x1);
	/* Enable GMU CX power counter 0 (countable 5 = GPU_BUSY on 19.2 MHz XOCLK0, Linux a6xx_gpu.c). */
	gmuWriteCore(0x930eu, 0xff000000u);
	{
		uint32_t pwrSel = 0;
		if (gmuReadCore(0x5041u, &pwrSel) == 0) {
			gmuWriteCore(0x5041u, (pwrSel & ~0xffu) | (1u << 5));
		}
		/* Turn on A7xx IFPC counter (countable 4 on XOCLK4, Linux a6xx_gpu.c). */
		gmuWriteCore(0x5042u, 0x4u);
		gmuWriteCore(0x5040u, 1u);
	}
	gpuWrite(A740_RBBM_INTERFACE_HANG_INT_CNTL, (1u << 30) | 0xcfffff);
	gpuWrite(A740_UCHE_CLIENT_PF, (1u << 7) | 0x1);
	gpuWrite(A740_CP_PROTECT_CNTL, (1u << 0) | (1u << 1) | (1u << 3));
	for (unsigned i = 0; i < NATIVE_ADRENO_A740_PROTECT_COUNT; ++i) {
		gpuWrite(A740_CP_PROTECT + NativeAdrenoA740Protect[i][0], NativeAdrenoA740Protect[i][1]);
	}
	gpuWrite(A740_UCHE_CMDQ_CONFIG, (6u << 16) | (6u << 12) | (9u << 8) | (1u << 3) | (1u << 2) | 2u);
	gpuWrite(A740_CP_APRIV_CNTL, 0x6f);
	gpuWrite(A740_CP_BV_APRIV_CNTL, 0x0f);
	gpuWrite(A740_CP_LPAC_APRIV_CNTL, 0x0f);
	// A750: disable UBWC merged UFC requests, TP flag hint and performance settings.
	gpuWrite(A740_RB_CMP_DBG_ECO_CNTL, gpuRead(A740_RB_CMP_DBG_ECO_CNTL) | (1u << 19));
	gpuWrite(kTpl1DbgEcoCntl1, 0xc0700);
	// a6xx_set_ubwc_config, a740 family: UBWC 4.0, hbb 16, AMSBC, rgb565 predicator, uavflagprd_inv 2, macrotile.
	gpuWrite(A740_RB_NC_MODE_CNTL, (1u << 11) | (1u << 4) | (3u << 1));
	gpuWrite(A740_TPL1_NC_MODE_CNTL, 3u << 1);
	// A750 TPL1 bicubic filter weights (saved/restored by IFPC pwrup list 0xb608..0xb60c).
	gpuWrite(0x0b609u, 0x3fe05ff4u);
	gpuWrite(0x0b60au, 0x3fa0ebeeu);
	gpuWrite(0x0b60bu, 0x3f5193edu);
	gpuWrite(0x0b60cu, 0x3f0243f0u);
	gpuWrite(A740_SP_NC_MODE_CNTL, (2u << 4) | (3u << 1));
	for (uint32_t pipe = 1; pipe <= 2; ++pipe) {   // PIPE_BR, PIPE_BV
		gpuWrite(A740_CP_APERTURE_CNTL_HOST, pipe << 12);
		gpuWrite(A740_GRAS_NC_MODE_CNTL, 3u << 5);
	}
	gpuWrite(A740_CP_APERTURE_CNTL_HOST, 0);
	gpuWrite(A740_UCHE_MODE_CNTL, 3u << 21);
	gpuWrite(A740_RBBM_NC_MODE_CNTL, 1);
	configureGpuLlcc();
	// A7XX_INT_MASK; polled, not attached. When IFPC is wanted, mask completion IRQs
	// (CP_CACHE_FLUSH_TS bit 20 | CP_RB_DONE_TS bit 17) so latched fence completions
	// do not pin the RBBM interrupt line high and block GMU IFPC power-collapse.
	// When SPI 300 IRQ is enabled, unmask CP_CACHE_FLUSH_TS (bit 20) + CP_SW (bit 8) and keep unused CP_RB_DONE_TS (bit 17)
	// masked; gpuIrq clears RBBM_INT_CLEAR_CMD immediately before EOI so GMU IFPC collapses cleanly when idle.
	const uint32_t intMask = gIrqWanted ? (0x33d283c2u & ~(1u << 17))
	    : (gpuIfpcWanted() ? (0x33d283c2u & ~((1u << 20) | (1u << 17))) : 0x33d283c2u);
	gpuWrite(A740_RBBM_INT_0_MASK, intMask);
	wr64(A740_CP_SQE_INSTR_BASE, gBuffers[0].iova);
	say("hw init: cgc %s (%u polls) clock-cntl %08x eco %08x status %08x", cgc ? "txdone" : "TIMEOUT", polls,
	    gpuRead(A740_RBBM_CLOCK_CNTL), gpuRead(A740_RB_CMP_DBG_ECO_CNTL), gpuRead(A740_RBBM_STATUS));
	return cgc;
}

int ringBarrier(void *)
{
	__builtin_arm_dsb(0xf);
	return 0;
}
// Ring, memptrs and lists are Normal non-cacheable on both sides (GPU MAIR 0, CPU write-combine): ordering only.
int ringPublish(void *, const volatile uint32_t *, size_t)
{
	__builtin_arm_dsb(0xf);
	return 0;
}
int ringAcquire(void *, volatile uint32_t *, size_t)
{
	__builtin_arm_dsb(0xf);
	return 0;
}
uint64_t ringNow(void *) { return nowUs(); }
void finishPreemption(thread_call_param_t, thread_call_param_t)
{
	(void)native_adreno_preempt_irq();
}

void gpuIrq(void *)
{
	const uint32_t status = gpuReadRaw(A740_RBBM_INT_0_STATUS);
	if (status) {
		gpuWriteRaw(A740_RBBM_INT_CLEAR_CMD, status);
		__builtin_arm_dsb(0xf);
	}
	gIrqLast = status;
	gIrqSeen = gIrqSeen | status;
	gIrqCount = gIrqCount + 1;
	gIrqEmpty = status ? 0 : gIrqEmpty + 1;
	if (gIrqEmpty > 100000) {
		gpuWriteRaw(A740_RBBM_INT_0_MASK, 0);
	}
	if (status & (1u << 8)) {
		native_gpu_preempt[1] = native_gpu_preempt[1] + 1;
		native_gpu_preempt[2] = status;
		if (gPreemptCall) {
			thread_call_enter(gPreemptCall);
		}
	}
	native_adreno_gpu_interrupt(status);
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gIrqCount)));
}

int gmuWrite32(void *, uint32_t dword, uint32_t value)
{
	gmuWrite(dword, value);
	__builtin_arm_dsb(0xf);
	return 0;
}

int preemptWrite(void *, uint32_t reg, uint32_t value)
{
	for (unsigned attempt = 0; attempt < 200; ++attempt) {
		if (gpuWrite32(nullptr, reg, value)) return 1;
		ringBarrier(nullptr);
		uint32_t status = 0;
		if (gmuFenceStatus(nullptr, 0, &status)) return 1;
		if (!(status & 2u)) return 0;
		(void)gmuFenceStatus(nullptr, 1, &status);
	}
	return 1;
}

bool waitGpuIrqImpl(unsigned timeoutUs)
{
	if (gIrqAttached && ml_get_interrupts_enabled() && !ml_at_interrupt_context() && get_preemption_level() == 0) {
		assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gIrqCount)), THREAD_UNINT, timeoutUs, NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
		return true;
	}
	IODelay(20);
	return false;
}

int ringIdle(void *)
{
	(void)waitGpuIrqImpl(gPauseUs);
	return 0;
}

void cpLine(const char *what, uint32_t step)
{
	const volatile uint32_t *mem = reinterpret_cast<const volatile uint32_t *>(gCpu[2]);
	say("cp %u %s: RBBM_STATUS %08x INT %08x HW_FAULT %x rptr/wptr %x/%x shadow %x fence %x smmu-fsr %x", step, what,
	    gpuRead(A740_RBBM_STATUS), gpuRead(A740_RBBM_INT_0_STATUS), gpuRead(A740_CP_HW_FAULT), gpuRead(A740_CP_RB_RPTR),
	    gpuRead(A740_CP_RB_WPTR), mem ? mem[0] : 0, mem ? mem[1] : 0, fsr());
}

// ---- zap shader (mode 10): qcom_mdt_load + qcom_scm PAS calls, then CP_SET_SECURE_MODE 0 ----
struct ScmRes {
	int64_t a0;
	uint64_t a1;
};
// SIP SMC (qcom_scm-smc.c): x0 function, x1 arginfo, x2.. arguments. INTERRUPTED (1) resumes with x0 = 1 and the returned x6;
// V2_EBUSY (-12) retries after 30 ms, at most 20 times.
ScmRes scmCall(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3 = 0)
{
	uint64_t first = fn, a6 = 0;
	for (unsigned resume = 0, busy = 0; resume < 10000;) {
		register uint64_t x0 asm("x0") = first, x1 asm("x1") = arginfo, x2 asm("x2") = p0, x3 asm("x3") = p1;
		register uint64_t x4 asm("x4") = p2, x5 asm("x5") = p3, x6 asm("x6") = a6, x7 asm("x7") = 0;
		asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (x0 == 1) {
			first = 1;
			a6 = x6;
			++resume;
			continue;
		}
		if (int64_t(x0) == -12 && busy++ < 20) {
			first = fn;
			a6 = 0;
			IOSleep(30);
			continue;
		}
		return {int64_t(x0), x1};
	}
	return {-1000, 0};
}
constexpr uint64_t kScmPil(uint32_t cmd) { return 0x42000000u | (0x02u << 8) | cmd; }
constexpr uint32_t kGpuPasId = 13;                                // a6xx_gpu.h GPU_PAS_ID
constexpr uint64_t kZapPhys = 0x9b09a000, kZapBytes = 0x2000;     // vendor gpu_microcode_region@9b09a000
NativeAdrenoMemory gZapMetadata;
uint32_t rd32le(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint16_t rd16le(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }

bool zapAndSecure()
{
	const uint8_t *fw = native_adreno_zap_image;
	const uint64_t size = native_adreno_zap_image_size;
	if (size < 52 || fw[0] != 0x7f || fw[1] != 'E' || fw[2] != 'L' || fw[3] != 'F' || fw[4] != 1) {
		say("zap: not an ELF32 image");
		return false;
	}
	const uint32_t phoff = rd32le(fw + 28);
	const unsigned phent = rd16le(fw + 42), phnum = rd16le(fw + 44);
	if (phent != 32 || phnum < 2 || phnum > 16 || phoff + uint64_t(phnum) * 32 > size) {
		say("zap: bad program headers");
		return false;
	}
	auto ph = [&](unsigned i, unsigned field) { return rd32le(fw + phoff + i * 32 + field * 4); };   // type off va pa filesz memsz flags
	unsigned hash = 0;
	for (unsigned i = 1; i < phnum && !hash; ++i) {
		if (((ph(i, 6) >> 24) & 7) == 2) {
			hash = i;
		}
	}
	uint64_t lo = ~0ull, hi = 0;
	bool relocate = false;
	for (unsigned i = 0; i < phnum; ++i) {
		if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7) == 2 || !ph(i, 5)) {
			continue;
		}
		relocate |= (ph(i, 6) & (1u << 27)) != 0;
		lo = lo < ph(i, 3) ? lo : ph(i, 3);
		const uint64_t end = (uint64_t(ph(i, 3)) + ph(i, 5) + 0xfff) & ~0xfffull;
		hi = hi > end ? hi : end;
	}
	const uint64_t ehdr = ph(0, 4), hashBytes = hash ? ph(hash, 4) : 0, hashOff = hash ? ph(hash, 1) : 0;
	if (ph(0, 0) == 1 || !hash || lo >= hi || hi - lo > kZapBytes || ehdr > size || hashOff + hashBytes > size ||
	    ehdr + hashBytes > 0x4000) {
		say("zap: layout refused (hash %u lo %llx hi %llx)", hash, (unsigned long long)lo, (unsigned long long)hi);
		return false;
	}
	const size_t metaBytes = size_t((ehdr + hashBytes + 0xfff) & ~0xfffull);
	if (gZapMetadata.allocate(metaBytes, 40, true, metaBytes) || gZapMetadata.spanCount() != 1) {
		say("zap: metadata allocation failed");
		return false;
	}
	uint8_t *meta = static_cast<uint8_t *>(gZapMetadata.mapping());
	for (uint64_t i = 0; i < ehdr; ++i) {
		meta[i] = fw[i];
	}
	for (uint64_t i = 0; i < hashBytes; ++i) {
		meta[ehdr + i] = fw[hashOff + i];
	}
	if (gZapMetadata.publishForDevice(0, metaBytes, true)) {
		say("zap: metadata publish failed");
		return false;
	}
	progress(0xa1);
	ScmRes init = scmCall(kScmPil(0x01), 2 | (2u << 6), kGpuPasId, gZapMetadata.spans()[0].physical, 0);
	ScmRes setup = {0, 0}, auth = {0, 0};
	if (!init.a0 && !init.a1 && relocate) {
		progress(0xa2);
		setup = scmCall(kScmPil(0x02), 3, kGpuPasId, kZapPhys, hi - lo);
	}
	if (!init.a0 && !init.a1 && !setup.a0 && !setup.a1) {
		IODeviceMemory *m = IODeviceMemory::withRange(kZapPhys, kZapBytes);
		OSSharedPtr<IOMemoryMap> map;
		if (m) {
			map = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
			m->release();
		}
		if (!map) {
			say("zap: region not mapped");
			return false;
		}
		volatile uint8_t *region = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
		const uint64_t base = relocate ? lo : kZapPhys;
		for (unsigned i = 0; i < phnum; ++i) {
			if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7) == 2 || !ph(i, 5)) {
				continue;
			}
			const uint64_t at = uint64_t(ph(i, 3)) - base, file = ph(i, 4), mem = ph(i, 5), off = ph(i, 1);
			if (ph(i, 3) < base || at + mem > kZapBytes || file > mem || off + file > size) {
				say("zap: segment %u outside the region", i);
				return false;
			}
			for (uint64_t b = 0; b < file; ++b) {
				region[at + b] = fw[off + b];
			}
			for (uint64_t b = file; b < mem; ++b) {
				region[at + b] = 0;
			}
		}
		__builtin_arm_dsb(0xf);
		progress(0xa3);
		auth = scmCall(kScmPil(0x05), 1, kGpuPasId, 0, 0);
	}
	const bool loaded = !init.a0 && !init.a1 && !setup.a0 && !setup.a1 && !auth.a0 && !auth.a1;
	uint32_t secure = 99;
	if (loaded) {
		progress(0xa4);
		uint32_t words[2] = {}, fence = 0, seen = 0;
		if (AdrenoPM4Type7(0x66, 1, &words[0]) == AdrenoPM4Success && !gRing.submit(words, 2, &fence)) {   // CP_SET_SECURE_MODE 0
			const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle};
			secure = gRing.wait(fence, &clock, 200000, &seen);
		}
	}
	say("zap: init %lld/%llx mem-setup %lld/%llx (relocate %u, %llx bytes) auth %lld/%llx secure-mode-off %u",
	    (long long)init.a0, (unsigned long long)init.a1, (long long)setup.a0, (unsigned long long)setup.a1, relocate,
	    (unsigned long long)(hi - lo), (long long)auth.a0, (unsigned long long)auth.a1, secure);
	return loaded && secure == 0;
}
} // namespace

// Live GPU execution state, printed by the heartbeat once clients can submit (mode 11). The ring, CP read/write pointers and
// memptrs are the shared ring the published service submits on; fsr() is the GPU SMMU context-bank 0 fault status.
void execReport()
{
	const volatile uint32_t *mem = reinterpret_cast<const volatile uint32_t *>(gCpu[2]);
	// CP_INTERRUPT_STATUS 0x823: bit 0 opcode error, 1 ucode error, 2 hw fault, 3 register protection (0x824 holds the
	// register). On an opcode error CP_SQE_STAT_ADDR=1 then CP_SQE_STAT_DATA reads the offending opcode (a6xx_gpu.c).
	gpuWrite(A740_CP_SQE_STAT_ADDR, 1);
	const uint32_t opcode = gpuRead(A740_CP_SQE_STAT_DATA);
	const uint32_t rptr = gpuRead(A740_CP_RB_RPTR), wptr = gpuRead(A740_CP_RB_WPTR);
	const volatile uint32_t *ring = reinterpret_cast<const volatile uint32_t *>(gCpu[1]);
	const size_t rwords = gBuffers[1].bytes / 4;
	printf("NX769J GPU exec: RBBM_STATUS %08x INT %08x cp-int %05x protect %08x opcode %08x rptr/wptr %x/%x shadow %x "
	    "fence %x smmu-fsr %x\n",
	    gpuRead(A740_RBBM_STATUS), gpuRead(A740_RBBM_INT_0_STATUS), gpuRead(A740_CP_INTERRUPT_STATUS), gpuRead(0x824),
	    opcode, rptr, wptr, mem ? mem[0] : 0, mem ? mem[1] : 0, fsr());
	if (ring && rwords) {
		printf("NX769J GPU ring@%x:", rptr);
		for (int i = -2; i <= 5; ++i) {
			printf(" %08x", ring[(rptr + i) & (rwords - 1)]);
		}
		printf("\n");
	}
}

NativeAdrenoRing *commandRing() { return &gRing; }
NativeAdrenoRingClock commandClock() { return NativeAdrenoRingClock{nullptr, ringNow, ringIdle}; }

bool gpuWaitIrq(unsigned timeoutUs) { return waitGpuIrqImpl(timeoutUs); }

void gpuIrqStats(uint32_t *irqs, uint32_t *cpSw, uint32_t *attached)
{
	if (irqs) *irqs = gIrqCount;
	if (cpSw) *cpSw = native_gpu_preempt[1];
	if (attached) *attached = gIrqAttached ? 1u : 0u;
}

void openCpAperture()
{
	unsigned enable = 1;
	PE_parse_boot_argn("houji-cp-aperture", &enable, sizeof(enable));
	if (!enable) {
		native_adreno_cp_aperture[0] = 0;
		native_adreno_cp_aperture[1] = 0xffffffffu;
		IOLog("HOUJI GPU APERTURE: disabled by boot-arg\n");
		return;
	}
	const ScmRes avail = scmCall(0x42000601u, 1, 0x02000000u | (0x0cu << 8) | 0x1bu, 0, 0, 0);
	native_adreno_cp_aperture[0] = avail.a0 ? (0x80000000u | uint32_t(avail.a0)) : uint32_t(avail.a1);
	if (avail.a0 || !avail.a1) {
		native_adreno_cp_aperture[1] = 0xffffffffu;
		IOLog("HOUJI GPU APERTURE: unavailable a0=%lld a1=0x%llx\n", (long long)avail.a0, (unsigned long long)avail.a1);
		return;
	}
	const ScmRes r = scmCall(0x42000c1bu, 4, 0xffff0000u | (0u << 8) | 0u, 0xffffffffu, 0xffffffffu, 0xffffffffu);
	native_adreno_cp_aperture[1] = uint32_t(r.a0);
	IOLog("HOUJI GPU APERTURE: avail=0x%x rc=0x%x\n", (unsigned)native_adreno_cp_aperture[0], (unsigned)native_adreno_cp_aperture[1]);
}

void configurePreemption(NativeAdrenoSubmit *submit)
{
	if (!submit || !gPreemptWanted || !gIrqAttached) {
		native_gpu_preempt[0] = 0xffffffffu;
		IOLog("HOUJI GPU PREEMPT: skipped (want=%u irq=%u)\n", gPreemptWanted ? 1u : 0u, gIrqAttached ? 1u : 0u);
		return;
	}
	NativeAdrenoSubmit::PreemptSetup setup{};
	setup.io = NativeAdrenoPreemptIo{nullptr, preemptWrite, gpuRead32, ringBarrier, nullptr, gmuWrite32};
	setup.pages.record[0] = gBuffers[5].iova;
	setup.pages.record[1] = gBuffers[6].iova;
	setup.pages.smmu_info[0] = gBuffers[7].iova;
	setup.pages.smmu_info[1] = gBuffers[8].iova;
	setup.pages.record_cpu[0] = const_cast<uint8_t *>(gCpu[5]);
	setup.pages.record_cpu[1] = const_cast<uint8_t *>(gCpu[6]);
	setup.pages.smmu_cpu[0] = const_cast<uint8_t *>(gCpu[7]);
	setup.pages.smmu_cpu[1] = const_cast<uint8_t *>(gCpu[8]);
	setup.now = ringNow;
	setup.clock = nullptr;
	setup.mode = gPreemptMode;
	const IOReturn on = submit->setPreemption(&gRing, &gRing1, setup, true);
	native_gpu_preempt[0] = uint32_t(on);
	IOLog("HOUJI GPU PREEMPT: mode=%u rc=0x%x\n", gPreemptMode, (unsigned)on);
}

bool
commandStart(bool zap)
{
	{
		unsigned irqEn = 1;
		PE_parse_boot_argn("houji-gpu-irq", &irqEn, sizeof(irqEn));
		gIrqWanted = irqEn != 0;
		unsigned preempt = 1;
		PE_parse_boot_argn("gpu-preempt", &preempt, sizeof(preempt));
		gPreemptWanted = gIrqWanted && (preempt == 1 || preempt == 2);
		gPreemptMode = preempt == 2 ? 2u : 1u;
		unsigned pauseUs = 1000;
		PE_parse_boot_argn("gpu-pause-us", &pauseUs, sizeof(pauseUs));
		if (pauseUs >= 50 && pauseUs <= 20000) gPauseUs = pauseUs;
	}
	// 1. The GPU's own context bank (arm-smmu-qcom gives the GPU bank 0; iommus streams 0 and 1).
	progress(0x90);
	if (!smmu()) {
		say("gpu context: no SMMU window");
		return false;
	}
	const IOReturn ctx = NativeAdrenoGpuContextBringup(smmu(), smmuBytes(), 0, 2, 0, 0, 1, 1, contextProgress, &gContext);
	say("gpu context: step %u status %x program %u/%u phase %u enabled %u route %u verified %u spans %u", gContext.step,
	    unsigned(ctx), gContext.program_status, gContext.route_status, gContext.program_phase, gContext.program_enabled,
	    gContext.route_phase, gContext.routes_verified, gContext.spans);
	if (ctx) {
		return false;
	}
	setActlr();
	if (NativeAdrenoGpuContextBuffers(gBuffers)) {
		say("gpu context: buffers refused");
		return false;
	}
	for (unsigned i = 0; i < GpuBufferCount; ++i) {
		IODeviceMemory *m = IODeviceMemory::withRange(gBuffers[i].physical, gBuffers[i].bytes);
		if (m) {
			gMaps[i] = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
			m->release();
		}
		if (!gMaps[i]) {
			say("gpu context: buffer %u not mapped", i);
			return false;
		}
		gCpu[i] = reinterpret_cast<volatile uint8_t *>(gMaps[i]->getVirtualAddress());
	}
	// 2. SQE: adreno_fw_create_bo copies the firmware without its first dword.
	progress(0xb2);
	const uint64_t sqe = native_adreno_sqe_firmware_image_size;
	if (sqe < 8 || sqe - 4 > gBuffers[0].bytes) {
		say("sqe: %llu bytes do not fit the %llu-byte buffer", (unsigned long long)sqe, (unsigned long long)gBuffers[0].bytes);
		return false;
	}
	for (uint64_t i = 4; i < sqe; ++i) {
		gCpu[0][i - 4] = native_adreno_sqe_firmware_image[i];
	}
	__builtin_arm_dsb(0xf);
	for (uint64_t i = 4; i < sqe; ++i) {
		if (gCpu[0][i - 4] != native_adreno_sqe_firmware_image[i]) {
			say("sqe: readback differs at %llx", (unsigned long long)i);
			return false;
		}
	}
	// 3. hw_init.
	progress(0xb3);
	hwInit();
	// 4. Ring 0 (32 KiB), memptrs, BV rptr shadow, SQE start.
	progress(0xb4);
	const NativeAdrenoRingIo rio{nullptr, gpuWrite32, gpuRead32, ringBarrier, nullptr, gmuFenceStatus};
	const NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};
	const IOReturn attached = gRing.attach(&rio, &cache, const_cast<uint8_t *>(gCpu[1]), gBuffers[1].bytes, gBuffers[1].iova,
	    const_cast<uint8_t *>(gCpu[2]), gBuffers[2].bytes, gBuffers[2].iova);
	if (attached) {
		say("ring: attach %x", unsigned(attached));
		return false;
	}
	wr64(A740_CP_BV_RB_RPTR_ADDR, gBuffers[2].iova + 8);
	if (gPreemptWanted) {
		const IOReturn second = gRing1.attachSecondary(&rio, &cache, const_cast<uint8_t *>(gCpu[9]), gBuffers[9].bytes,
		    gBuffers[9].iova, const_cast<uint8_t *>(gCpu[10]), gBuffers[10].bytes, gBuffers[10].iova);
		const IOReturn p0 = second ? second : gRing.setPreempt(gBuffers[5].iova, gBuffers[7].iova, gBuffers[2].iova + 8);
		const IOReturn p1 = (second || p0) ? (second ? second : p0) : gRing1.setPreempt(gBuffers[6].iova, gBuffers[8].iova, gBuffers[10].iova + 8);
		if (second || p0 || p1) {
			say("preempt ring setup failed %x/%x/%x; staying single-ring", unsigned(second), unsigned(p0), unsigned(p1));
			gPreemptWanted = false;
		} else {
			/* Enable RB GMEM save/restore BEFORE capturing the IFPC pwrup reglist (0x8e50 is in kPwrupRegs). */
			gpuWrite(0x8e50u, 1u);
		}
	}
	gpuWrite(A740_CP_SQE_CNTL, 1);
	// 5. Power-up list (mainline Linux A750 ifpc + pwrup + dyn_pwrup reglists when IFPC is enabled) and CP_INIT.
	progress(0xb5);
	size_t written = 0;
	IOReturn list = kIOReturnError;
	if (gpuIfpcWanted()) {
		static constexpr uint32_t kIfpcBaseRegs[10] = {
		    0x0b608u, 0x0b609u, 0x0b60au, 0x0b60bu, 0x0b60cu,   // TPL1_BICUBIC_WEIGHTS_TABLE(0..4)
		    A740_RBBM_PERFCTR_CNTL,
		    A740_TPL1_NC_MODE_CNTL,
		    A740_SP_NC_MODE_CNTL,
		    0x00843u,                                           // CP_DBG_ECO_CNTL
		    A740_CP_PROTECT_CNTL,
		};
		static constexpr uint32_t kPwrupRegs[16] = {
		    0x00e09u, 0x00e0au, 0x00e07u, 0x00e08u,
		    0x00e0bu, 0x00e0cu, 0x00e0du, 0x00e0eu,
		    0x00e17u, 0x00e01u, 0x08e08u, 0x08e28u,
		    0x08e50u, 0x00e3au, 0x00e19u, 0x0b602u,
		};
		uint32_t ifpcRegs[58], ifpcVals[58], pwrupVals[16], dynTriplets[6];
		bool rdOk = true;
		for (unsigned i = 0; i < 10u; ++i) {
			ifpcRegs[i] = kIfpcBaseRegs[i];
			if (gpuRead32(nullptr, ifpcRegs[i], &ifpcVals[i])) rdOk = false;
		}
		for (unsigned i = 0; i < 48u; ++i) {
			ifpcRegs[10u + i] = A740_CP_PROTECT + i;
			if (gpuRead32(nullptr, ifpcRegs[10u + i], &ifpcVals[10u + i])) rdOk = false;
		}
		for (unsigned i = 0; i < 16u; ++i) {
			if (gpuRead32(nullptr, kPwrupRegs[i], &pwrupVals[i])) rdOk = false;
		}
		for (uint32_t pipe = 1u; pipe <= 2u; ++pipe) {
			gpuWrite(A740_CP_APERTURE_CNTL_HOST, pipe << 12);
			uint32_t v = 0;
			if (gpuRead32(nullptr, A740_GRAS_NC_MODE_CNTL, &v)) rdOk = false;
			const unsigned idx = (pipe - 1u) * 3u;
			dynTriplets[idx + 0u] = pipe << 12;
			dynTriplets[idx + 1u] = A740_GRAS_NC_MODE_CNTL;
			dynTriplets[idx + 2u] = v;
		}
		gpuWrite(A740_CP_APERTURE_CNTL_HOST, 0);
		if (rdOk) {
			const NativeAdrenoPwrupCounts counts{58u, 16u, 2u};
			list = NativeAdrenoPwrupList::pack(counts, ifpcRegs, ifpcVals, kPwrupRegs, pwrupVals, dynTriplets,
			    const_cast<uint8_t *>(gCpu[3]), gBuffers[3].bytes, &written);
		}
	} else {
		list = NativeAdrenoPwrupList::buildA740(gpuRead32, nullptr, const_cast<uint8_t *>(gCpu[3]),
		    gBuffers[3].bytes, &written);
	}
	if (list) {
		say("pwrup list: %x", unsigned(list));
		return false;
	}
	say("pwrup list: %zu B (ifpc=%u)", written, gpuIfpcWanted() ? 1u : 0u);
	__builtin_arm_dsb(0xf);
	const NativeAdrenoCpInitConfig config{gBuffers[0].iova, gBuffers[3].iova, 1};
	uint32_t fence = 0, seen = 0;
	const IOReturn init = gCpInit.run(&rio, &gRing, &config, &fence);
	if (init) {
		say("cp init: refused %x", unsigned(init));
		return false;
	}
	const NativeAdrenoRingClock clock{nullptr, ringNow, ringIdle};
	progress(0xb6);
	const uint32_t cpWait = gRing.wait(fence, &clock, 200000, &seen);
	cpLine(cpWait ? "CP_INIT fence timeout" : "CP_INIT done", 6);
	if (cpWait) {
		return false;
	}
	// 6. CP_MEM_WRITE (opcode 0x3d: address lo/hi, data) into the scratch page, then its fence.
	progress(0xb7);
	volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(gCpu[4]);
	scratch[0] = 0;
	__builtin_arm_dsb(0xf);
	uint32_t words[4] = {};
	if (AdrenoPM4Type7(0x3d, 3, &words[0]) != AdrenoPM4Success) {
		say("pm4: encode failed");
		return false;
	}
	words[1] = uint32_t(gBuffers[4].iova);
	words[2] = uint32_t(gBuffers[4].iova >> 32);
	words[3] = 0x5e9a750;
	if (gRing.submit(words, 4, &fence)) {
		say("mem write: submit refused");
		return false;
	}
	const uint32_t writeWait = gRing.wait(fence, &clock, 200000, &seen);
	const uint32_t word = scratch[0];
	const bool ok = !writeWait && word == 0x5e9a750;
	cpLine(ok ? "GPU WROTE MEMORY" : writeWait ? "mem write fence timeout" : "mem write missing", 7);
	say("mem write: scratch %08x (want 05e9a750) fence %u seen %u", word, fence, seen);
	if (ok) {
		gpuRegisterRptrShadow(reinterpret_cast<const volatile uint32_t *>(gCpu[2]));
		markVerified();
	}
	if (!ok) {
		return false;
	}
	if (zap) {
		progress(0xa0);
		if (!zapAndSecure()) {
			return false;
		}
	}
	if (gpuIfpcWanted()) {
		uint32_t ifpcWords[4] = {}, ifpcFence = 0, ifpcSeen = 0;
		if (AdrenoPM4Type7(0x17, 1, &ifpcWords[0]) == AdrenoPM4Success &&
		    AdrenoPM4Type7(0x65, 1, &ifpcWords[2]) == AdrenoPM4Success) {
			ifpcWords[1] = 3u;       // CP_THREAD_CONTROL: CP_SET_THREAD_BOTH
			ifpcWords[3] = 0x100u;   // CP_SET_MARKER: IFPC enable (Linux a6xx_gpu.c)
			if (!gRing.submit(ifpcWords, 4, &ifpcFence)) {
				const uint32_t w = gRing.wait(ifpcFence, &clock, 200000, &ifpcSeen);
				gpuWrite(A740_RBBM_INT_CLEAR_CMD, 0xffffffffu);
				say("ifpc marker: %s fence %u seen %u int %x", w ? "timeout" : "enabled", ifpcFence, ifpcSeen,
				    gpuRead(A740_RBBM_INT_0_STATUS));
			}
		}
	}
	if (gIrqWanted) {
		if (!gPreemptCall) {
			gPreemptCall = thread_call_allocate_with_options(finishPreemption, nullptr,
			    THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
		}
		uint32_t rb = 0;
		uint64_t rt = ~0ull;
		const IOReturn irc = armcpu_spi_attach(332u, false, gpuIrq, nullptr, &rb, &rt);
		native_gpu_irq[0] = uint32_t(irc);
		native_gpu_irq[1] = rb;
		gIrqAttached = (irc == kIOReturnSuccess);
		IOSleep(10);
		const uint32_t cnt0 = gIrqCount;
		uint32_t nop = 0, nf = 0, ns = 0;
		bool fenced = false;
		if (AdrenoPM4Type7(0x10, 0, &nop) == AdrenoPM4Success && !gRing.submit(&nop, 1, &nf)) {
			fenced = (gRing.wait(nf, &clock, 200000, &ns) == 0);
		}
		IOSleep(10);
		const uint32_t cnt1 = gIrqCount;
		native_gpu_irq[2] = cnt0;
		native_gpu_irq[3] = cnt1;
		native_gpu_irq[4] = gIrqSeen;
		native_gpu_irq[5] = gpuRead(A740_RBBM_INT_0_STATUS);
		IOLog("HOUJI GPU IRQ: spi=332 rc=0x%x rb=0x%x rt=0x%llx cnt=%u->%u fence=%u seen=0x%x st=0x%x\n",
		    (unsigned)irc, rb, (unsigned long long)rt, cnt0, cnt1, fenced ? 1u : 0u, (unsigned)gIrqSeen, (unsigned)native_gpu_irq[5]);
	}
	return true;
}
} // namespace nx769j_gpu
