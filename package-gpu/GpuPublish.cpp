// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX769J Adreno 750 user-space surface (nx769j-gpu=11), after GpuCommand.cpp left the CP running on ring 0:
//
//   1. UniXNU NativeAdrenoPublish: a NativeAdrenoGpuPublished service whose connections (AGXDeviceUserClient) each get a
//      NativeAdrenoUserClient core with its own GPU address space on the one ring; it carries NativeAdrenoABI.h version 2,
//      the ABI Turnip's Darwin backend and the Metal plugin are built against (scripts/build-nx769j-metal.sh).
//   2. The accelerator iOS 18's Metal discovery looks for: IOServiceMatching("IOAcceleratorES"), then MetalPluginName ->
//      /System/Library/Extensions/<name>.bundle and MetalPluginClassName. Apple's IOGPUFamily (which owns IOAcceleratorES)
//      is not in this kernelcache, so the class is defined here, empty, for NativeMetal / IOAcceleratorES discovery on iOS 18. The
//      subclass is named AGXAccelerator, the class name Apple's sandbox profiles accept, as UniXNU's and data-a-live's are.
//      Its opens (type 0x4147, Turnip's default) are NativeAdrenoPublish's connections.
//
// Device facts for Turnip (NativeAdrenoAbiDeviceInfo): chip 0x43051401, GMEM 3 MiB at 16 MiB, UCHE trap base, UBWC 4.0 with
// highest bank bit 16, swizzle levels 2 and 3, eight-channel macrotiles (a6xx_calc_ubwc_config, a740 family, Linux v6.16).
#include <IOKit/IOLib.h>
#include <libkern/c++/OSObject.h>
inline void *operator new(size_t, void *p) noexcept { return p; }
#include <mach/vm_types.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <stdarg.h>

#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoVm.h"
#include "GpuBridge.h"

extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm, NativeAdrenoSubmit *submit, NativeAdrenoRing *ring,
    const NativeAdrenoRingClock *clock, const NativeAdrenoTimer *timer, const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits, uint32_t output_bits);
extern "C" IOReturn native_adreno_new_user_client(IOService *, task_t, void *, UInt32, OSDictionary *, IOUserClient **,
    unsigned);
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed);
extern "C" {
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_owned_coherent;
extern volatile uint32_t native_adreno_walk_coherent[3];
extern bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void houji_phasegov_tick(void);
uint32_t native_adreno_present_capture_fence(void);
int native_adreno_present_begin_frame(uint32_t fence);
void native_adreno_present_end(void);
}

namespace {
volatile uint8_t *gEpssBase = nullptr;
uint32_t gPhaseGovSaved = 0;
uint32_t gPhaseGovTicks = 0;
uint32_t gPhaseGovBaseIdx[3] = {0, 0, 0}; /* domains 1, 2, 3 */

void houjiBoostCpuEpssOnce()
{
	if (gEpssBase) return;
	volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(ml_io_map(0x17d91000ULL, 0x4000));
	if (!base) return;
	gEpssBase = base;
	static const uint32_t targets[4] = {110, 148, 150, 148};
	static const uint32_t counts[4] = {2, 2, 1, 3};
	for (unsigned d = 0; d < 4; ++d) {
		volatile uint32_t *dom = reinterpret_cast<volatile uint32_t *>(base + (d << 12));
		if (!(dom[0] & 1u)) continue;
		const uint32_t oldMult = dom[0x20 / 4] & 0xffu;
		uint32_t prevMult = 0;
		uint32_t bestIdx = 0;
		for (unsigned i = 0; i < 40; ++i) {
			const uint32_t entry = dom[0x100 / 4 + i];
			if ((entry >> 30) == 0) break;
			const uint32_t mult = entry & 0xffu;
			if (mult <= prevMult) break;
			prevMult = mult;
			if (mult > targets[d]) break;
			bestIdx = i;
		}
		const uint32_t votes = (dom[0xb0 / 4] & 1u) ? counts[d] : 1u;
		for (unsigned c = 0; c < votes; ++c) {
			dom[0x320 / 4 + c] = bestIdx;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		IODelay(500);
		const uint32_t newMult = dom[0x20 / 4] & 0xffu;
		IOLog("HOUJI-CPUF: d=%u old=%u new=%u idx=%u\n",
		      d, oldMult * 19200u, newMult * 19200u, bestIdx);
	}
}
} // namespace

extern "C" uint64_t houji_gpu_submit_activity(void)
{
	uint32_t submitted = 0, completed = 0;
	return native_adreno_fences(&submitted, &completed) ? (uint64_t)submitted : 0ULL;
}

extern "C" uint32_t houji_gpu_outstanding(void)
{
	uint32_t submitted = 0, completed = 0;
	if (!native_adreno_fences(&submitted, &completed)) return 0u;
	const int32_t diff = (int32_t)(submitted - completed);
	return diff > 0 ? (uint32_t)diff : 0u;
}

extern "C" void houji_phasegov_tick(void)
{
	if (houji_cpu_dvfs_active()) return;
	volatile uint8_t *base = gEpssBase;
	if (!base) return;
	if (!gPhaseGovSaved) {
		static const uint32_t offs[3] = {0x1320u, 0x2320u, 0x3320u};
		for (unsigned i = 0; i < 3; ++i) {
			const uint32_t idx = *reinterpret_cast<volatile uint32_t *>(base + offs[i]);
			if (idx < 10u) return;
			gPhaseGovBaseIdx[i] = idx;
		}
		gPhaseGovSaved = 1;
	}
	++gPhaseGovTicks;
	const uint32_t drop = (gPhaseGovTicks >= 20u) ? 10u : 0u;
	const uint32_t i1 = gPhaseGovBaseIdx[0] - drop;
	const uint32_t i2 = gPhaseGovBaseIdx[1] - drop;
	const uint32_t i3 = gPhaseGovBaseIdx[2] - drop;
	*reinterpret_cast<volatile uint32_t *>(base + 0x1320u) = i1;
	*reinterpret_cast<volatile uint32_t *>(base + 0x1324u) = i1;
	*reinterpret_cast<volatile uint32_t *>(base + 0x2320u) = i2;
	*reinterpret_cast<volatile uint32_t *>(base + 0x3320u) = i3;
	*reinterpret_cast<volatile uint32_t *>(base + 0x3324u) = i3;
	*reinterpret_cast<volatile uint32_t *>(base + 0x3328u) = i3;
	__asm__ volatile("dsb sy" ::: "memory");
}

extern "C" uint32_t native_adreno_present_capture_fence(void)
{
	uint32_t submitted = 0, completed = 0;
	if (!native_adreno_fences(&submitted, &completed)) return 0;
	return submitted;
}

extern "C" int native_adreno_present_begin_frame(uint32_t fence)
{
	uint32_t submitted = 0, completed = 0;
	if (!native_adreno_fences(&submitted, &completed) || fence == 0) return 1;
	for (unsigned i = 0; i < 64 && (int32_t)(completed - fence) < 0; ++i) {
		(void)nx769j_gpu::gpuWaitIrq(500);
		if (!native_adreno_fences(&submitted, &completed)) break;
	}
	return 1;
}

extern "C" void native_adreno_present_end(void)
{
}

// iOS 18.6.2 (22G100) arm64e: AGXAccelerator derives from Apple's real prelinked
// IOGPUFamily::IOAcceleratorES (compiled in NativeAdrenoAccelerator.late.o).
extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
IOService *native_adreno_accelerator_allocate(void);
unsigned native_adreno_accelerator_instance_size(void);
IOService *native_adreno_published_service(void);
extern volatile uint32_t native_adreno_cp_aperture[4];
extern volatile uint32_t native_adreno_wc_enabled;
uint32_t houji_dpu_ubwc_scanout_mode(void) __attribute__((weak_import));
}
static IOService *gHoujiAcceleratorSvc = nullptr;
extern "C" void houji_gpu_set_ubwc_scanout_prop(uint32_t mode) {
	if (gHoujiAcceleratorSvc) {
		gHoujiAcceleratorSvc->setProperty("NativeDpuUbwcScanout", mode, 32);
	}
}

namespace nx769j_gpu {
namespace {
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

NativeAdrenoSubmit *gSubmitPtr = nullptr;
static inline NativeAdrenoSubmit *houjiAllocSubmit() {
    if (!gSubmitPtr) {
        void *m = IOMallocZero(sizeof(NativeAdrenoSubmit));
        if (!m) return nullptr;
        gSubmitPtr = new (m) NativeAdrenoSubmit();
    }
    return gSubmitPtr;
}
NativeAdrenoTimer gTimer;
NativeAdrenoRingClock gClock;
NativeAdrenoAbiDeviceInfo gInfo = {0x43051401u, 3u << 20, 0x1000000ull, 0x1fffffffff000ull, GpuClientVaStart, 0, 16, 6, 1, 4,
                                   NativeAdrenoDeviceClientIova, 0};

// Read CP_ALWAYS_ON_COUNTER (0x0980/0x0981) via OOB-guarded gpuRead32, matching Linux a6xx_gmu_get_timestamp().
int timerRead(void *, uint32_t reg, uint32_t *value) { return gpuRead32(nullptr, reg, value); }
const NativeAdrenoTimeIo gTimerIo{nullptr, timerRead};
} // namespace

bool
publish()
{
	progress(0xc0);
	NativeAdrenoVm *vm = NativeAdrenoGpuContextVm();
	NativeAdrenoRing *ring = commandRing();
	if (!vm || !ring) {
		say("publish: no GPU VM or ring");
		return false;
	}
	NativeAdrenoSubmit *sub = houjiAllocSubmit();
	if (!sub) return false;
	const IOReturn attached = sub->attach(vm, ring);
	if (!attached) {
		configurePreemption(sub);
	}
	openCpAperture();
	{
		unsigned wc = 1;
		PE_parse_boot_argn("gpu-wc", &wc, sizeof(wc));
		native_adreno_wc_enabled = wc ? 1u : 0u;
	}
	const IOReturn timer = gTimer.attach(&gTimerIo, NativeAdrenoTimeCp);
	uint64_t ticks = 0;
	if (!timer) {
		(void)gTimer.read(&ticks);
	}
	uint32_t gmuAo = 0;
	(void)gmuReadCore(0x5088u, &gmuAo);
	const unsigned ias = NativeAdrenoGpuContextInputBits();
	gInfo.va_size = ias > 32 ? (1ull << ias) - GpuClientVaStart : 0;
	gClock = commandClock();
	progress(0xc1);
	const IOReturn published = attached ? attached :
	    native_adreno_publish(vm, sub, ring, &gClock, timer ? nullptr : &gTimer, &gInfo, ias, 40);
	say("publish: submit %x timer %x ticks %llx gmu-ao %x ias %u va %llx -> %x", unsigned(attached), unsigned(timer),
	    (unsigned long long)ticks, gmuAo, ias, (unsigned long long)gInfo.va_size, unsigned(published));
	if (published) {
		return false;
	}
	uint32_t gpuCoh = 7;
	PE_parse_boot_argn("houji-gpu-coh", &gpuCoh, sizeof(gpuCoh));
	native_adreno_io_coherent = (gpuCoh & 1u) ? 1u : 0u;
	native_adreno_owned_coherent = (gpuCoh & 2u) ? 1u : 0u;
	native_adreno_walk_coherent[0] = (gpuCoh & 4u) ? 1u : 0u;
	__asm__ volatile("dsb ishst" ::: "memory");
	IOLog("HOUJI-COH: io=%u owned=%u walk=%u wc=%u (mask=0x%x WB+ISH + ASID-unmap)\n",
	    (unsigned)native_adreno_io_coherent, (unsigned)native_adreno_owned_coherent, (unsigned)native_adreno_walk_coherent[0],
	    (unsigned)native_adreno_wc_enabled, (unsigned)gpuCoh);
	IOLog("HOUJI GPU TTBR: aperture=0x%x/0x%x check=0x%x mode=%u preempt=%u\n",
	    (unsigned)native_adreno_cp_aperture[0], (unsigned)native_adreno_cp_aperture[1],
	    (unsigned)native_adreno_cp_aperture[2], (unsigned)native_adreno_cp_aperture[3],
	    sub->preemption() ? 1u : 0u);
	if (!(houji_dvfs_flags() & 1u) || !houji_cpu_dvfs_start()) {
		houjiBoostCpuEpssOnce();
	}
	progress(0xc2);
	const kern_return_t kextRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
	if (kextRc != KERN_SUCCESS) {
		say("accelerator: IOGPUFamily load failed 0x%x", unsigned(kextRc));
		return false;
	}
	const OSSymbol *baseName = OSSymbol::withCString("IOAcceleratorES");
	const OSMetaClass *baseMeta = baseName ? OSMetaClass::getMetaClassWithName(baseName) : nullptr;
	OSSafeReleaseNULL(baseName);
	if (!baseMeta) {
		say("accelerator: IOAcceleratorES metaclass missing");
		return false;
	}
	void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!modHandle) {
		say("accelerator: preModLoad failed");
		return false;
	}
	native_adreno_accelerator_static_init();
	const OSReturn postRc = OSMetaClass::postModLoad(modHandle);
	if (postRc != kOSReturnSuccess) {
		say("accelerator: postModLoad failed 0x%x", unsigned(postRc));
		return false;
	}
	if (native_adreno_accelerator_instance_size() != 136u) {
		say("accelerator: unexpected instance size %u", native_adreno_accelerator_instance_size());
		return false;
	}
	IOService *accelerator = native_adreno_accelerator_allocate();
	if (!accelerator || !accelerator->init()) {
		if (accelerator) accelerator->release();
		say("accelerator: allocation/init failed");
		return false;
	}
	// The keys Metal's _MTLRegisterDevices reads; the bundle reaches /System/Library/Extensions through the GPU addon
	// mount. NativeSandboxGrantProcess (zzw-native-adreno-sandbox-grant) lets every Metal client open it.
	accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal");
	accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
	accelerator->setProperty("NativeSandboxGrantProcess", "*");
	accelerator->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	// iOS/iPadOS libGFXShared reads these from IOAcceleratorES before exposing an EAGL/OpenGL ES renderer (PR #175).
	accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
	accelerator->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer");
	accelerator->setProperty("IOGLESDefaultUseMetal", true);
	IOService *attachParent = native_adreno_published_service();
	if (attachParent) {
		attachParent->setProperty("NativeSandboxGrantProcess", "*");
	} else {
		attachParent = IOService::getPlatform();
	}
	if (!accelerator->attach(attachParent)) {
		accelerator->release();
		say("accelerator: attach failed");
		return false;
	}
	gHoujiAcceleratorSvc = accelerator;
	accelerator->setProperty("NativeDpuUbwcScanout", (&houji_dpu_ubwc_scanout_mode ? houji_dpu_ubwc_scanout_mode() : 0u), 32);
	accelerator->registerService();
	say("accelerator: real 22G100 IOAcceleratorES/AGXAccelerator registered, MetalPluginName NativeAdrenoMetal");
	return true;
}

void
publishReport()
{
	uint32_t closed = 0;
	const uint32_t opened = native_adreno_publish_stats(&closed);
	char text[96];
	snprintf(text, sizeof(text), "clients opened %u closed %u", opened, closed);
	printf("NX769J GPU %s\n", text);
}
} // namespace nx769j_gpu
