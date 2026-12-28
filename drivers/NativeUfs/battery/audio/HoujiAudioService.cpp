// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOKit IOService + IOUserClient for Xiaomi 14 (houji) CoreAudio HAL plug-in.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "HoujiAudioAbi.h"

extern "C" IOBufferMemoryDescriptor *houji_audio_memory(uint32_t type);
extern "C" int houji_audio_request(uint32_t selector);
extern "C" int houji_audio_set_route(uint32_t route);
extern "C" int houji_audio_set_voice_mode(uint32_t mode);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t pmap_find_pa(void *pmap, uint64_t va);

extern "C" {
volatile int32_t  houji_audio_service_stats[8];
volatile uint64_t houji_audio_clock_stats[4];
}

// CoreAudio hardcodes a 24 MHz host clock constant (Apple SoC timer) in the dyld shared cache.
// On SM8650 (19.2 MHz timer), patching that shared double constant to 19200000.0 eliminates 25% IO cycle drift.
static IOReturn setHostClock(task_t task, uint64_t address) {
    constexpr uint64_t kApple24MHz = 0x4176e36000000000ULL;
    houji_audio_clock_stats[1] = address;
    houji_audio_clock_stats[2] = 0;
    houji_audio_clock_stats[3] = 0;
    houji_audio_clock_stats[0] = 1;
    if ((address & 7u) || address < 0x180000000ULL || address >= 0x400000000ULL) return kIOReturnBadArgument;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!memory) return kIOReturnNoMemory;
    houji_audio_clock_stats[0] = 2;
    IOReturn r = memory->prepare();
    if (r != kIOReturnSuccess) { memory->release(); return r; }
    uint64_t seen = 0;
    houji_audio_clock_stats[0] = 3;
    r = copyin(address, &seen, 8) ? kIOReturnNotReadable : kIOReturnNoResources;
    houji_audio_clock_stats[3] = seen;
    const uint64_t pa = (r == kIOReturnNoResources) ? pmap_find_pa(get_task_pmap(task), address) : 0;
    houji_audio_clock_stats[2] = pa;
    if (pa) {
        houji_audio_clock_stats[0] = 4;
        volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        mach_timebase_info_data_t tb;
        clock_timebase_info(&tb);
        const uint64_t hz = 1000000000ULL * tb.denom / tb.numer;
        const unsigned top = 63u - (unsigned)__builtin_clzll(hz);
        const uint64_t bits = ((uint64_t)(1023u + top) << 52) | ((hz << (52u - top)) & ((1ULL << 52) - 1ULL));
        r = kIOReturnUnsupported;
        if (*value == seen && (seen == kApple24MHz || seen == bits)) {
            houji_audio_clock_stats[0] = 5;
            *value = bits;
            __asm__ volatile("dsb sy" ::: "memory");
            houji_audio_clock_stats[0] = 0;
            r = kIOReturnSuccess;
            IOLog("HOUJI-AUDIO: patched CoreAudio host clock va=0x%llx pa=0x%llx hz=%llu\n",
                  (unsigned long long)address, (unsigned long long)pa, (unsigned long long)hz);
        }
    }
    memory->complete();
    memory->release();
    return r;
}

class HoujiAudio : public IOService {
    OSDeclareDefaultStructors(HoujiAudio)
public:
    bool startAudio() {
        setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
        setProperty("IOUserClientClass", "HoujiAudioUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(HoujiAudio, IOService)

class HoujiAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(HoujiAudioUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(HoujiAudio, provider) || !IOUserClient::start(provider)) return false;
        houji_audio_service_stats[1] = houji_audio_service_stats[1] + 1;
        IOLog("HOUJI-AUDIO: userclient opened (count=%d)\n", houji_audio_service_stats[1]);
        return true;
    }
    IOReturn clientClose() override {
        houji_audio_request(HoujiAudioStopOutput);
        houji_audio_request(HoujiAudioStopInput);
        houji_audio_service_stats[2] = houji_audio_service_stats[2] + 1;
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = houji_audio_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        houji_audio_service_stats[5] = houji_audio_service_stats[5] + 1;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override {
        if (selector == HoujiAudioSetHostClock && args->scalarInputCount == 1 && !args->structureInputSize)
            return setHostClock(owner, args->scalarInput[0]);
        if (selector == HoujiAudioSetRoute && args->scalarInputCount == 1 && !args->structureInputSize)
            return houji_audio_set_route((uint32_t)args->scalarInput[0]) == 0 ? kIOReturnSuccess : kIOReturnNotReady;
        if (selector == HoujiAudioSetVoiceMode && args->scalarInputCount == 1 && !args->structureInputSize)
            return houji_audio_set_voice_mode((uint32_t)args->scalarInput[0]) == 0 ? kIOReturnSuccess : kIOReturnNotReady;
        if (selector > HoujiAudioStopInput || args->scalarInputCount || args->structureInputSize)
            return kIOReturnBadArgument;
        houji_audio_service_stats[3] = houji_audio_service_stats[3] + 1;
        if (houji_audio_request(selector)) {
            houji_audio_service_stats[4] = houji_audio_service_stats[4] + 1;
            return kIOReturnNotReady;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(HoujiAudioUserClient, IOUserClient)

extern "C" void houji_audio_service_start(void) {
    HoujiAudio *audio = OSTypeAlloc(HoujiAudio);
    if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
        if (audio) audio->release();
        houji_audio_service_stats[0] = -1;
        return;
    }
    if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
        houji_audio_service_stats[0] = -2;
        audio->detach(IOService::getPlatform());
        audio->release();
        return;
    }
    houji_audio_service_stats[0] = 1;
    audio->release();
    IOLog("HOUJI-AUDIO: IOService published (HoujiAudio)\n");
}
