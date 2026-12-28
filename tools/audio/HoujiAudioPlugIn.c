// SPDX-License-Identifier: BSD-2-Clause-Patent
// Houji (Xiaomi 14, SM8650) CoreAudio AudioServerPlugIn HAL for iOS 18.6.2 (22G100, arm64e).
// Phase 2: Connects to kernel HoujiAudio IOService (ADSP AudioReach + dual CS35L41 speakers)
// with graceful standalone 48 kHz clock fallback during early boot before ADSP publishes.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <os/log.h>
#include <unistd.h>
#include <dispatch/dispatch.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

#include "HoujiAudioAbi.h"

enum {
    kPlugIn = kAudioObjectPlugInObject,
    kDevice = 2,
    kOutStream = 3,
    kInStream = 4,
    kVolume = 5,
    kMute = 6,
    kActuatorDevice = 7,
    kActuatorOutStream = 8,
    kCodecDevice = 9,
    kCodecInStream = 10,
    kCodecDataSource = 11,
    kCodecInVolume = 12,
    kCodecInMute = 13,
    kReceiverDevice = 14,
    kReceiverOutStream = 15,
    kReceiverVolumePrec = 16,
    kReceiverMutePrec = 17,
    kReceiverVolumeMain = 18,
    kReceiverMuteMain = 19,
    kMaxObjectID = 19
};
#define kPlugInBundleID   "org.unixnu.houji.audio"
#define kDeviceUID        "Speaker"
#define kModelUID         "HoujiAudioModel"
#define kActuatorUID      "Actuator"
#define kActuatorModelUID "HoujiActuatorModel"
#define kCodecUID         "Codec"
#define kCodecModelUID    "HoujiCodecModel"
#define kReceiverUID      "Receiver"
#define kReceiverModelUID "HoujiReceiverModel"
#define kReceiverElement  3u /* Device_Receiver_Aspen::GetElementForPortType('prec') == 3 */
#define kMicDataSourceID  ((UInt32)'imic')
#define kPropDataSources        ((AudioObjectPropertySelector)'ssc#')
#define kPropDataSource         ((AudioObjectPropertySelector)'ssrc')
#define kPropDataSourceNameCF   ((AudioObjectPropertySelector)'lscn')
#define kPropStreamConfig       ((AudioObjectPropertySelector)'slay')
#define kPropVoiceProcessing    ((AudioObjectPropertySelector)'pvpr')
#define kPropCodecMCCs          ((AudioObjectPropertySelector)'MCCs')
#define kClassSelectorControl   ((AudioClassID)'slct')
#define kClassDataSourceControl ((AudioClassID)'dsrc')
#define kPropSelCurrentItem     ((AudioObjectPropertySelector)'scci')
#define kPropSelAvailableItems  ((AudioObjectPropertySelector)'scai')
#define kPropSelItemName        ((AudioObjectPropertySelector)'scin')
#define kPropSelItemKind        ((AudioObjectPropertySelector)'clkk')

static const Float64 kRate = (Float64)HOUJI_AUDIO_RATE;
static const UInt32  kZeroPeriod = HOUJI_AUDIO_RING_FRAMES;
static const Float32 kMinDb = -84.0f;

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static UInt32 gIoUsers = 0;
static Float32 gVolume = 1.0f;
static UInt32 gMuted = 0;
static Float64 gHostTicksPerFrame = 400.0;
static uint64_t gFallbackAnchor = 0;
static uint64_t gZeroOrigin = 0;
static uint64_t gZeroSeed = 1;
static atomic_uint gWriteCount = 0;
static atomic_uint gReadCount = 0;
static atomic_uint gInputActive = 0;
static UInt32 gCodecIoUsers = 0;
static uint64_t gCodecFallbackAnchor = 0;
static uint64_t gCodecZeroOrigin = 0;
static uint64_t gCodecZeroSeed = 1;
#define kMaxCodecDataSources 8u
static UInt32 gCodecDataSources[kMaxCodecDataSources] = { kMicDataSourceID };
static UInt32 gCodecDataSourceCount = 1u;
static UInt32 gCodecAvailDataSources[kMaxCodecDataSources] = { kMicDataSourceID };
static UInt32 gCodecAvailDataSourceCount = 1u;

static void codecRememberAvailDataSource(UInt32 ds) {
    for (UInt32 i = 0; i < gCodecAvailDataSourceCount; ++i) {
        if (gCodecAvailDataSources[i] == ds) return;
    }
    if (gCodecAvailDataSourceCount < kMaxCodecDataSources) {
        gCodecAvailDataSources[gCodecAvailDataSourceCount++] = ds;
    }
}
static Float32 gCodecInVolume = 1.0f;
static UInt32 gCodecInMuted = 0;
static uint64_t gInReadFrame = 0;
static Float64 gCodecRate = (Float64)HOUJI_AUDIO_RATE;
static UInt32 gCodecChannels = 1u;
static atomic_uint gCodecSessReads = 0;
static atomic_uint gInResyncs = 0;

/* Receiver (earpiece) CoreAudio output device sharing kernel gOut ring with hardware route switch. */
static UInt32 gRcvIoUsers = 0;
static Float32 gRcvVolume = 1.0f;
static UInt32 gRcvMuted = 0;
static uint64_t gRcvFallbackAnchor = 0;
static uint64_t gRcvZeroOrigin = 0;
static uint64_t gRcvZeroSeed = 1;
static atomic_uint gRcvWriteCount = 0;
static atomic_uint gSpkSessWrites = 0;
static atomic_uint gRcvSessWrites = 0;
static atomic_uint gVoiceProcEnabled = 0;
static uint32_t gDesiredRoute = HoujiAudioRouteSpeaker;
static uint32_t gSentRoute = 0xffffffffu;
static uint32_t gSentVoiceMode = 0xffffffffu;

/* Kernel HoujiAudio service connection (guarded by gLock on connect/StartIO/StopIO). */
static io_connect_t gConnect = 0;
static HoujiAudioControl *gControl = NULL;
static int16_t *gOut = NULL;
static int16_t *gIn = NULL;

/* Actuator (PM8550B linear motor) independent CoreAudio device + RT-safe SPSC worker. */
static const UInt32 kActZeroPeriod = 1024u; /* 21.3 ms @ 48 kHz (Apple haptic HAL standard) */
static UInt32 gActIoUsers = 0;
static uint64_t gActAnchor = 0;
static uint64_t gActZeroSeed = 1;
static atomic_uint gActWriteCount = 0;
static atomic_uint gActTriggerCount = 0;
static uint64_t gActStartHost = 0;
static uint64_t gActFirstTrigHost = 0;
static int32_t gActLastAheadMs = 0;
static uint32_t gActLastFrames = 0;
static int gHostClockPatched = 0;

#define kHapRingCap 16u
static uint64_t gHapRing[kHapRingCap];
static atomic_uint gHapHead = 0; /* producer (RT audio thread) */
static atomic_uint gHapTail = 0; /* consumer (hapticWorkerThread) */
static dispatch_semaphore_t gHapSem = NULL;
static int gHapWorkerStarted = 0;
static io_connect_t gHapConnect = 0;
static int gActWasActive = 0;
static uint32_t gActSilentFrames = 0;
static uint32_t gActLastAmp = 0;
static uint64_t gActLastPostHost = 0;

static void hapPostCmd(uint32_t mode, uint32_t amp, uint32_t hz) {
    const uint32_t head = atomic_load_explicit(&gHapHead, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&gHapTail, memory_order_acquire);
    const uint64_t pkt = ((uint64_t)(mode & 0xfu) << 28) |
                         ((uint64_t)(hz & 0xfffu) << 16) |
                         ((uint64_t)(amp & 0xffffu));
    if ((head - tail) >= kHapRingCap) {
        /* Ring full: overwrite newest slot in-place rather than dropping latest edge */
        gHapRing[(head - 1u) & (kHapRingCap - 1u)] = pkt;
        return;
    }
    gHapRing[head & (kHapRingCap - 1u)] = pkt;
    atomic_store_explicit(&gHapHead, head + 1u, memory_order_release);
    if (gHapSem) dispatch_semaphore_signal(gHapSem);
}

static void *hapticWorkerThread(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        dispatch_semaphore_wait(gHapSem, DISPATCH_TIME_FOREVER);
        for (;;) {
            const uint32_t tail = atomic_load_explicit(&gHapTail, memory_order_relaxed);
            const uint32_t head = atomic_load_explicit(&gHapHead, memory_order_acquire);
            if (tail == head) break;
            const uint64_t pkt = gHapRing[tail & (kHapRingCap - 1u)];
            atomic_store_explicit(&gHapTail, tail + 1u, memory_order_release);

            const uint32_t mode = (uint32_t)((pkt >> 28) & 0xfu);
            const uint32_t hz   = (uint32_t)((pkt >> 16) & 0xfffu);
            const uint32_t amp  = (uint32_t)(pkt & 0xffffu);

            if (!gHapConnect) {
                io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HoujiHaptics"));
                if (svc) {
                    io_connect_t conn = 0;
                    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
                    IOObjectRelease(svc);
                    if (kr == KERN_SUCCESS) {
                        gHapConnect = conn;
                        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: connected to kernel HoujiHaptics");
                    }
                }
            }
            if (!gHapConnect) continue;

            uint64_t in[4] = {
                (uint64_t)mode,
                (uint64_t)amp,
                (uint64_t)(amp ? 55u : 0u),
                (uint64_t)(hz ? hz : 175u)
            };
            kern_return_t kr = IOConnectCallScalarMethod(gHapConnect, 0, in, 4, NULL, NULL);
            if (kr != KERN_SUCCESS) {
                IOServiceClose(gHapConnect);
                gHapConnect = 0;
            }
        }
    }
    return NULL;
}

static void ensureHapticWorkerLocked(void) {
    if (gHapWorkerStarted) return;
    gHapSem = dispatch_semaphore_create(0);
    if (!gHapSem) return;
    pthread_t th;
    if (pthread_create(&th, NULL, hapticWorkerThread, NULL) == 0) {
        pthread_detach(th);
        gHapWorkerStarted = 1;
    }
}

static void initHostTicksPerFrame(void) {
    mach_timebase_info_data_t tb = {0, 0};
    if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer != 0) {
        gHostTicksPerFrame = (1000000000.0 / kRate) * ((Float64)tb.denom / (Float64)tb.numer);
    }
}

static kern_return_t callService(uint32_t selector) {
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
}

static kern_return_t callService1(uint32_t selector, uint64_t val) {
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, &val, 1, NULL, NULL) : KERN_FAILURE;
}

/* Caller holds gLock. Synchronizes kernel earpiece/speaker route and voice-call DTX hold mode. */
static void syncAudioRouteAndVoiceLocked(void) {
    if (!gControl || !gConnect) return;
    uint32_t route = gDesiredRoute;
    if (gRcvIoUsers > 0 && gIoUsers == 0) {
        route = HoujiAudioRouteReceiver;
    } else if (gIoUsers > 0 && gRcvIoUsers == 0) {
        route = HoujiAudioRouteSpeaker;
    }
    const uint32_t voice = (gRcvIoUsers > 0 || atomic_load(&gVoiceProcEnabled) != 0u ||
                            (gIoUsers > 0 && gCodecIoUsers > 0)) ? 1u : 0u;
    if (route != gSentRoute) {
        if (callService1(HoujiAudioSetRoute, route) == KERN_SUCCESS) {
            gSentRoute = route;
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: kernel route -> %{public}s (spkUsers=%u rcvUsers=%u)",
                         route == HoujiAudioRouteReceiver ? "RECEIVER" : "SPEAKER",
                         (unsigned)gIoUsers, (unsigned)gRcvIoUsers);
        }
    }
    if (voice != gSentVoiceMode) {
        if (callService1(HoujiAudioSetVoiceMode, voice) == KERN_SUCCESS) {
            gSentVoiceMode = voice;
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: kernel voice_mode -> %u (vp=%u spk=%u rcv=%u mic=%u)",
                         (unsigned)voice, atomic_load(&gVoiceProcEnabled),
                         (unsigned)gIoUsers, (unsigned)gRcvIoUsers, (unsigned)gCodecIoUsers);
        }
    }
}

static int codecRateRatio(Float64 rate, UInt32 *num, UInt32 *den) {
    if (fabs(rate - 48000.0) < 1.0) { *num = 1u; *den = 1u; return 1; }
    if (fabs(rate - 32000.0) < 1.0) { *num = 3u; *den = 2u; return 1; }
    if (fabs(rate - 24000.0) < 1.0) { *num = 2u; *den = 1u; return 1; }
    if (fabs(rate - 16000.0) < 1.0) { *num = 3u; *den = 1u; return 1; }
    return 0;
}

static CFDictionaryRef getCodecMCCsDict(void) {
    static CFDictionaryRef sDict = NULL;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        const SInt32 maxCh = 4;
        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &maxCh);
        const void *keys[1] = { CFSTR("MaxInputChannelCount") };
        const void *vals[1] = { num };
        sDict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (num) CFRelease(num);
    });
    return sDict;
}

static void setHostClock(void) {
    if (!gConnect || !gControl) return;
    HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)gControl + HOUJI_AUDIO_DIAG_OFFSET);
    void *const signed_symbol = dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
#if __has_feature(ptrauth_calls)
    const uintptr_t symbol = signed_symbol ? (uintptr_t)ptrauth_strip(signed_symbol, ptrauth_key_function_pointer) : 0;
    Float64 (*frequency)(void) = (Float64 (*)(void))signed_symbol;
#else
    const uintptr_t symbol = (uintptr_t)signed_symbol & (((uintptr_t)1 << 47) - 1);
    Float64 (*frequency)(void) = (Float64 (*)(void))symbol;
#endif
    if (!symbol) { diag->host_clock_result = -1; return; }
    const uint32_t *code = (const uint32_t *)symbol;
    const uint32_t adrp = code[0], ldr = code[1];
    if ((adrp & 0x9f000000u) != 0x90000000u || (ldr & 0xffc00000u) != 0xfd400000u || ((ldr >> 5) & 31u) != (adrp & 31u)) {
        diag->host_clock_result = -1;
        return;
    }
    int64_t page = (int64_t)(((adrp >> 5) & 0x7ffffu) << 2 | ((adrp >> 29) & 3u));
    if (page & (1 << 20)) page -= 1 << 21;
    const uint64_t address = ((uintptr_t)code & ~(uintptr_t)0xfffu) + (uint64_t)(page << 12) + ((ldr >> 10) & 0xfffu) * 8u;
    const kern_return_t r = IOConnectCallScalarMethod(gConnect, HoujiAudioSetHostClock, &address, 1, NULL, NULL);
    diag->host_clock_result = r;
    diag->host_clock = (uint32_t)frequency();
    if (r == KERN_SUCCESS) gHostClockPatched = 1;
    os_log_error(OS_LOG_DEFAULT, "HoujiAudio: setHostClock rc=0x%x hz=%u addr=0x%llx",
                 (unsigned)r, (unsigned)diag->host_clock, (unsigned long long)address);
}

static int mapMemType(uint32_t type, void **out) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gConnect, type, mach_task_self(), &addr, &size, kIOMapAnywhere) != kIOReturnSuccess)
        return -1;
    *out = (void *)(uintptr_t)addr;
    return 0;
}

/* Caller holds gLock. Returns 0 if connected, -1 otherwise. */
static int connectServiceLocked(void) {
    if (gControl) return 0;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(HOUJI_AUDIO_CLASS));
    if (!svc) return -1;
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return -1;
    gConnect = conn;
    void *ctrl = NULL, *out = NULL, *in = NULL;
    if (mapMemType(HoujiAudioMemoryControl, &ctrl) ||
        mapMemType(HoujiAudioMemoryOutput,  &out)  ||
        mapMemType(HoujiAudioMemoryInput,   &in)) {
        IOServiceClose(gConnect); gConnect = 0;
        return -1;
    }
    HoujiAudioControl *c = (HoujiAudioControl *)ctrl;
    if (c->magic != HOUJI_AUDIO_MAGIC || c->version != HOUJI_AUDIO_VERSION) {
        IOServiceClose(gConnect); gConnect = 0;
        return -1;
    }
    gOut = (int16_t *)out;
    gIn  = (int16_t *)in;
    gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    __atomic_store_n(&gControl, c, __ATOMIC_RELEASE);
    HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)c + HOUJI_AUDIO_DIAG_OFFSET);
    diag->loads += 1;
    diag->volume_milli = (UInt32)(gVolume * 1000.0f);
    setHostClock();
    os_log_error(OS_LOG_DEFAULT, "HoujiAudio: connected to kernel HoujiAudio (ticksPerFrame=%.3f lead=%u)",
                 gHostTicksPerFrame, (unsigned)c->lead_frames);
    return 0;
}

static AudioStreamBasicDescription makeFormatRate(UInt32 channels, Float64 rate) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4u * channels;
    f.mFramesPerPacket = 1u;
    f.mBytesPerFrame = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 32u;
    return f;
}

static AudioStreamBasicDescription makeFormat(UInt32 channels) {
    return makeFormatRate(channels, kRate);
}

static Float32 toDb(Float32 scalar) {
    Float32 s = scalar < 0.0f ? 0.0f : (scalar > 1.0f ? 1.0f : scalar);
    Float32 r = 1.0f - s;
    return kMinDb * r * r;
}

static Float32 toScalar(Float32 db) {
    if (db <= kMinDb) return 0.0f;
    if (db >= 0.0f) return 1.0f;
    return 1.0f - sqrtf(db / kMinDb);
}

static Float32 gain(void) {
    return (gMuted || gVolume <= 0.0f) ? 0.0f : powf(10.0f, toDb(gVolume) / 20.0f);
}

static Float32 rcvGain(void) {
    return (gRcvMuted || gRcvVolume <= 0.0f) ? 0.0f : powf(10.0f, toDb(gRcvVolume) / 20.0f);
}

static int16_t toS16(Float32 x) {
    if (x >= 1.0f) return 32767;
    if (x <= -1.0f) return -32768;
    return (int16_t)(x * 32767.0f);
}

#define REPLY(type, value) do { \
    if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
    *(type *)outData = (value); \
    *outDataSize = (UInt32)sizeof(type); \
    return 0; \
} while (0)
#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

static UInt32 childObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *out) {
    if (o == kPlugIn) {
        if (scope == kAudioObjectPropertyScopeGlobal) {
            out[0] = kDevice;
            out[1] = kActuatorDevice;
            out[2] = kCodecDevice;
            out[3] = kReceiverDevice;
            return 4;
        }
        if (scope == kAudioObjectPropertyScopeOutput) {
            out[0] = kDevice;
            out[1] = kActuatorDevice;
            out[2] = kReceiverDevice;
            return 3;
        }
        if (scope == kAudioObjectPropertyScopeInput) {
            out[0] = kCodecDevice;
            return 1;
        }
        return 0;
    }
    if (o == kDevice) {
        UInt32 n = 0;
        if (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) {
            out[n++] = kOutStream;
            out[n++] = kVolume;
            out[n++] = kMute;
        }
        return n;
    }
    if (o == kReceiverDevice) {
        UInt32 n = 0;
        if (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) {
            out[n++] = kReceiverOutStream;
            out[n++] = kReceiverVolumePrec;
            out[n++] = kReceiverMutePrec;
            out[n++] = kReceiverVolumeMain;
            out[n++] = kReceiverMuteMain;
        }
        return n;
    }
    if (o == kActuatorDevice) {
        if (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) {
            out[0] = kActuatorOutStream;
            return 1;
        }
        return 0;
    }
    if (o == kCodecDevice) {
        if (scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput) {
            out[0] = kCodecInStream;
            out[1] = kCodecDataSource;
            out[2] = kCodecInVolume;
            out[3] = kCodecInMute;
            return 4;
        }
        return 0;
    }
    return 0;
}

static void keepImageResident(void) {
    Dl_info info;
    if (!dladdr((const void *)&keepImageResident, &info) || !info.dli_fbase) return;
    const struct mach_header_64 *header = (const struct mach_header_64 *)info.dli_fbase;
    if (header->magic != MH_MAGIC_64) return;
    intptr_t slide = 0;
    const struct load_command *cmd = (const struct load_command *)(header + 1);
    const struct load_command *first = cmd;
    for (uint32_t i = 0; i < header->ncmds; ++i, cmd = (const struct load_command *)((const uint8_t *)cmd + cmd->cmdsize)) {
        const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
        if (cmd->cmd == LC_SEGMENT_64 && !strcmp(seg->segname, "__TEXT")) slide = (intptr_t)header - (intptr_t)seg->vmaddr;
    }
    cmd = first;
    for (uint32_t i = 0; i < header->ncmds; ++i, cmd = (const struct load_command *)((const uint8_t *)cmd + cmd->cmdsize)) {
        const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
        if (cmd->cmd != LC_SEGMENT_64 || !seg->vmsize || !strcmp(seg->segname, "__LINKEDIT")) continue;
        (void)mlock((const void *)(uintptr_t)(seg->vmaddr + (uint64_t)slide), (size_t)seg->vmsize);
    }
}

static void *connectThread(void *arg) {
    (void)arg;
    for (int i = 0; i < 120; ++i) {
        pthread_mutex_lock(&gLock);
        const int ok = (connectServiceLocked() == 0);
        if (ok && (gIoUsers > 0 || gRcvIoUsers > 0)) {
            syncAudioRouteAndVoiceLocked();
            callService(HoujiAudioStartOutput);
            const uint64_t host = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            const uint64_t orig = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
            if (gIoUsers > 0) {
                gZeroOrigin = orig;
                gZeroSeed++;
            }
            if (gRcvIoUsers > 0) {
                gRcvZeroOrigin = orig;
                gRcvZeroSeed++;
            }
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: late-attached while IO active (origin=%llu spk=%u rcv=%u)",
                         (unsigned long long)orig, (unsigned)gIoUsers, (unsigned)gRcvIoUsers);
        }
        if (ok && gCodecIoUsers > 0) {
            syncAudioRouteAndVoiceLocked();
            callService(HoujiAudioStartInput);
            const uint64_t host = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            UInt32 num = 1u, den = 1u;
            (void)codecRateRatio(gCodecRate, &num, &den);
            const Float64 cTpf = gHostTicksPerFrame * ((Float64)num / (Float64)den);
            gCodecZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / cTpf) : 0ULL;
            gCodecZeroSeed++;
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec late-attached while IO active (origin=%llu seed=%llu)",
                         (unsigned long long)gCodecZeroOrigin, (unsigned long long)gCodecZeroSeed);
        }
        pthread_mutex_unlock(&gLock);
        if (ok) break;
        usleep(500000);
    }
    return NULL;
}

static HRESULT QueryInterface(void *d, REFIID uuid, LPVOID *out) {
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (!match) return E_NOINTERFACE;
    atomic_fetch_add(&gRefs, 1);
    *out = d;
    return S_OK;
}
static ULONG AddRef(void *d) { (void)d; return atomic_fetch_add(&gRefs, 1) + 1; }
static ULONG Release(void *d) { (void)d; return atomic_fetch_sub(&gRefs, 1) - 1; }

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    keepImageResident();
    initHostTicksPerFrame();
    gHost = host;
    pthread_mutex_lock(&gLock);
    const int connected = connectServiceLocked();
    ensureHapticWorkerLocked();
    pthread_mutex_unlock(&gLock);
    os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Initialize OK (service=%{public}s rate=%.0f ticksPerFrame=%.3f)",
                 connected == 0 ? "connected" : "pending", kRate, gHostTicksPerFrame);
    if (connected != 0) {
        pthread_t th;
        if (pthread_create(&th, NULL, connectThread, NULL) == 0) pthread_detach(th);
    }
    return 0;
}
static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {
    (void)d; (void)o; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c; return 0;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c; return 0;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i; return 0;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i; return 0;
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                             UInt32 inDataSize, UInt32 *outDataSize, void *outData, Boolean retainCF) {
    (void)qs; (void)q;
    const AudioObjectPropertySelector s = a->mSelector;
    if (o <= kMaxObjectID && s == kAudioObjectPropertyCustomPropertyInfoList) {
        if (o == kCodecDevice || o == kPlugIn) {
            static const AudioServerPlugInCustomPropertyInfo kCustomProps[1] = {
                {
                    kPropCodecMCCs,
                    kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
                    kAudioServerPlugInCustomPropertyDataTypeNone
                }
            };
            const UInt32 bytes = (UInt32)sizeof(kCustomProps);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, kCustomProps, bytes);
            *outDataSize = bytes;
            return 0;
        }
        *outDataSize = 0;
        return 0;
    }
    if (o <= kMaxObjectID && (
        ((s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList) && o == kPlugIn) ||
        ((s == 'taps') && (o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream || o == kReceiverOutStream)))) {
        *outDataSize = 0;
        return 0;
    }
    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID list[4];
            UInt32 n = childObjects(kPlugIn, a->mScope, list);
            UInt32 bytes = n * (UInt32)sizeof(AudioObjectID);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, list, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            if (qs < sizeof(CFStringRef) || !q) return kAudioHardwareBadPropertySizeError;
            CFStringRef uid = *(const CFStringRef *)q;
            AudioObjectID id = kAudioObjectUnknown;
            if (uid && CFEqual(uid, CFSTR(kDeviceUID))) id = kDevice;
            else if (uid && CFEqual(uid, CFSTR(kActuatorUID))) id = kActuatorDevice;
            else if (uid && CFEqual(uid, CFSTR(kCodecUID))) id = kCodecDevice;
            else if (uid && CFEqual(uid, CFSTR(kReceiverUID))) id = kReceiverDevice;
            REPLY(AudioObjectID, id);
        }
        case kAudioPlugInPropertyResourceBundle: REPLY_STR("");
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY_STR("Speaker");
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID: REPLY_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID: REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR("Speaker");
        case kAudioObjectPropertySerialNumber: REPLY_STR("0001");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("2.0");
        case kAudioObjectPropertyIdentify: REPLY(UInt32, 0);
        case 'accs': REPLY(UInt32, 0);
        case 'auto': REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, kDevice);
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 1u);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, gIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 1);
        case kAudioDevicePropertyLatency: {
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            UInt32 lead = (c && c->lead_frames) ? c->lead_frames : (4u * HOUJI_AUDIO_PERIOD_FRAMES);
            REPLY(UInt32, lead);
        }
        case kAudioDevicePropertySafetyOffset: {
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            UInt32 lead = (c && c->lead_frames) ? c->lead_frames : (4u * HOUJI_AUDIO_PERIOD_FRAMES);
            REPLY(UInt32, lead + 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        }
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kPropVoiceProcessing: REPLY(UInt32, atomic_load(&gVoiceProcEnabled));
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1;
            ((UInt32 *)outData)[1] = (a->mScope == kAudioObjectPropertyScopeInput) ? 1 : 2;
            *outDataSize = 2u * (UInt32)sizeof(UInt32);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 channels = (a->mScope == kAudioObjectPropertyScopeInput) ? 1u : 2u;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = channels;
            l->mChannelDescriptions[0].mChannelLabel = (channels == 1u) ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (channels == 2u) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[4];
            UInt32 n = childObjects(kDevice, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const Boolean isCtrl = (list[i] == kVolume || list[i] == kMute);
                if (s == kAudioDevicePropertyStreams && isCtrl) continue;
                if (s == kAudioObjectPropertyControlList && !isCtrl) continue;
                if ((out + 1u) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kActuatorDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY_STR("Actuator");
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID: REPLY_STR(kActuatorUID);
        case kAudioDevicePropertyModelUID: REPLY_STR(kActuatorModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR("Actuator");
        case kAudioObjectPropertySerialNumber: REPLY_STR("0002");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("2.0");
        case kAudioObjectPropertyIdentify: REPLY(UInt32, 0);
        case 'accs': REPLY(UInt32, 0);
        case 'auto': REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, kActuatorDevice);
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 1u);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, gActIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 0);
        case kAudioDevicePropertyLatency: {
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            UInt32 lead = (c && c->lead_frames) ? c->lead_frames : (4u * HOUJI_AUDIO_PERIOD_FRAMES);
            UInt32 spkTotal = lead + lead + 2u * HOUJI_AUDIO_PERIOD_FRAMES;
            if (spkTotal > 24000u) spkTotal = 24000u;
            REPLY(UInt32, spkTotal);
        }
        case kAudioDevicePropertySafetyOffset: REPLY(UInt32, 32);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kActZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1;
            ((UInt32 *)outData)[1] = 1;
            *outDataSize = 2u * (UInt32)sizeof(UInt32);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = 1u;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            AudioObjectID list[1];
            UInt32 n = childObjects(kActuatorDevice, a->mScope, list);
            UInt32 bytes = n * (UInt32)sizeof(AudioObjectID);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, list, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyControlList:
            *outDataSize = 0;
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kCodecDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY_STR("Codec");
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID: REPLY_STR(kCodecUID);
        case kAudioDevicePropertyModelUID: REPLY_STR(kCodecModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR("Codec");
        case kAudioObjectPropertySerialNumber: REPLY_STR("0003");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("2.0");
        case kAudioObjectPropertyIdentify: REPLY(UInt32, 0);
        case 'accs': REPLY(UInt32, 0);
        case 'auto': REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, kCodecDevice);
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 1u);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, gCodecIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            REPLY(UInt32, a->mScope == kAudioObjectPropertyScopeOutput ? 0u : 1u);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 0);
        case kAudioDevicePropertyLatency: REPLY(UInt32, 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertySafetyOffset: REPLY(UInt32, 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, gCodecRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            const AudioValueRange rates[4] = {
                { 16000.0, 16000.0 },
                { 24000.0, 24000.0 },
                { 32000.0, 32000.0 },
                { 48000.0, 48000.0 }
            };
            const UInt32 bytes = (UInt32)sizeof(rates);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, rates, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: {
            UInt32 num = 1u, den = 1u;
            (void)codecRateRatio(gCodecRate, &num, &den);
            REPLY(UInt32, (UInt32)(((uint64_t)kZeroPeriod * (uint64_t)den) / (uint64_t)num));
        }
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kPropVoiceProcessing: REPLY(UInt32, atomic_load(&gVoiceProcEnabled));
        case kPropCodecMCCs: {
            if (a->mScope != kAudioObjectPropertyScopeGlobal) return kAudioHardwareUnknownPropertyError;
            if (inDataSize < sizeof(CFDictionaryRef)) return kAudioHardwareBadPropertySizeError;
            CFDictionaryRef dict = getCodecMCCsDict();
            if (!dict) return kAudioHardwareUnspecifiedError;
            if (retainCF) {
                CFRetain(dict);
                static atomic_uint sMccsReads = 0;
                if (atomic_fetch_add(&sMccsReads, 1u) < 4u) {
                    os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec MCCs read -> MaxInputChannelCount=4");
                }
            }
            *(CFDictionaryRef *)outData = dict;
            *outDataSize = (UInt32)sizeof(CFDictionaryRef);
            return 0;
        }
        case kPropDataSources: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) { *outDataSize = 0; return 0; }
            UInt32 bytes = gCodecAvailDataSourceCount * (UInt32)sizeof(UInt32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, gCodecAvailDataSources, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kPropDataSource: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) return kAudioHardwareUnknownPropertyError;
            UInt32 bytes = gCodecDataSourceCount * (UInt32)sizeof(UInt32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, gCodecDataSources, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kPropDataSourceNameCF: {
            if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
            AudioValueTranslation *t = (AudioValueTranslation *)outData;
            if (t->mInputData && t->mInputDataSize >= sizeof(UInt32) &&
                t->mOutputData && t->mOutputDataSize >= sizeof(CFStringRef)) {
                *(CFStringRef *)t->mOutputData = CFSTR("Bottom Microphone");
                t->mOutputDataSize = (UInt32)sizeof(CFStringRef);
            }
            *outDataSize = (UInt32)sizeof(AudioValueTranslation);
            return 0;
        }
        case kPropStreamConfig: {
            const UInt32 nbuf = (a->mScope == kAudioObjectPropertyScopeOutput) ? 0u : 1u;
            const UInt32 bytes = (UInt32)(offsetof(AudioBufferList, mBuffers) + nbuf * sizeof(AudioBuffer));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioBufferList *abl = (AudioBufferList *)outData;
            abl->mNumberBuffers = nbuf;
            if (nbuf) {
                abl->mBuffers[0].mNumberChannels = gCodecChannels;
                abl->mBuffers[0].mDataByteSize = 0;
                abl->mBuffers[0].mData = NULL;
            }
            *outDataSize = bytes;
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1;
            ((UInt32 *)outData)[1] = (gCodecChannels >= 2u) ? 2u : 1u;
            *outDataSize = 2u * (UInt32)sizeof(UInt32);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 ch = gCodecChannels ? gCodecChannels : 1u;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + ch * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = ch;
            if (ch == 1u) {
                l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            } else {
                for (UInt32 ci = 0; ci < ch; ++ci)
                    l->mChannelDescriptions[ci].mChannelLabel = kAudioChannelLabel_Discrete_0 + ci;
            }
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects: {
            AudioObjectID list[4];
            UInt32 n = childObjects(kCodecDevice, a->mScope, list);
            UInt32 bytes = n * (UInt32)sizeof(AudioObjectID);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, list, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kAudioDevicePropertyStreams: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) { *outDataSize = 0; return 0; }
            REPLY(AudioObjectID, kCodecInStream);
        }
        case kAudioObjectPropertyControlList: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) { *outDataSize = 0; return 0; }
            AudioObjectID list[3] = { kCodecDataSource, kCodecInVolume, kCodecInMute };
            UInt32 bytes = (UInt32)sizeof(list);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, list, bytes);
            *outDataSize = bytes;
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kReceiverDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY_STR("Receiver");
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID: REPLY_STR(kReceiverUID);
        case kAudioDevicePropertyModelUID: REPLY_STR(kReceiverModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR("Receiver");
        case kAudioObjectPropertySerialNumber: REPLY_STR("0004");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("2.0");
        case kAudioObjectPropertyIdentify: REPLY(UInt32, 0);
        case 'accs': REPLY(UInt32, 0);
        case 'auto': REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, kReceiverDevice);
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 1u);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, gRcvIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            REPLY(UInt32, a->mScope == kAudioObjectPropertyScopeInput ? 0u : 1u);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 0);
        case kAudioDevicePropertyLatency: {
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            UInt32 lead = (c && c->lead_frames) ? c->lead_frames : (4u * HOUJI_AUDIO_PERIOD_FRAMES);
            REPLY(UInt32, lead);
        }
        case kAudioDevicePropertySafetyOffset: {
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            UInt32 lead = (c && c->lead_frames) ? c->lead_frames : (4u * HOUJI_AUDIO_PERIOD_FRAMES);
            REPLY(UInt32, lead + 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        }
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kPropVoiceProcessing: REPLY(UInt32, atomic_load(&gVoiceProcEnabled));
        case kPropStreamConfig: {
            const UInt32 nbuf = (a->mScope == kAudioObjectPropertyScopeInput) ? 0u : 1u;
            const UInt32 bytes = (UInt32)(offsetof(AudioBufferList, mBuffers) + nbuf * sizeof(AudioBuffer));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioBufferList *abl = (AudioBufferList *)outData;
            abl->mNumberBuffers = nbuf;
            if (nbuf) {
                abl->mBuffers[0].mNumberChannels = 1u;
                abl->mBuffers[0].mDataByteSize = 0;
                abl->mBuffers[0].mData = NULL;
            }
            *outDataSize = bytes;
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1;
            ((UInt32 *)outData)[1] = 1;
            *outDataSize = 2u * (UInt32)sizeof(UInt32);
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = 1u;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[5];
            UInt32 n = childObjects(kReceiverDevice, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const Boolean isCtrl = (list[i] != kReceiverOutStream);
                if (s == kAudioDevicePropertyStreams && isCtrl) continue;
                if (s == kAudioObjectPropertyControlList && !isCtrl) continue;
                if ((out + 1u) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kOutStream:
    case kInStream:
    case kActuatorOutStream:
    case kCodecInStream:
    case kReceiverOutStream: {
        const Boolean isIn = (o == kInStream || o == kCodecInStream);
        const UInt32 channels = (o == kOutStream) ? 2u : ((o == kCodecInStream) ? gCodecChannels : 1u);
        const Float64 sRate = (o == kCodecInStream) ? gCodecRate : kRate;
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:
            if (o == kCodecInStream) REPLY(AudioObjectID, kCodecDevice);
            if (o == kActuatorOutStream) REPLY(AudioObjectID, kActuatorDevice);
            if (o == kReceiverOutStream) REPLY(AudioObjectID, kReceiverDevice);
            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyName:
            if (o == kActuatorOutStream) REPLY_STR("Actuator");
            if (o == kReceiverOutStream) REPLY_STR("Receiver");
            if (o == kOutStream) REPLY_STR("Speaker");
            REPLY_STR("Microphone");
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive: REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection: REPLY(UInt32, isIn ? 1u : 0u);
        case kAudioStreamPropertyTerminalType: REPLY(UInt32, isIn ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency: REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, makeFormatRate(channels, sRate));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            if (o == kCodecInStream) {
                static const Float64 kCodecRates[4] = { 16000.0, 24000.0, 32000.0, 48000.0 };
                AudioStreamRangedDescription descs[4];
                UInt32 idx = 0;
                for (UInt32 ri = 0; ri < 4u; ++ri) {
                    descs[idx].mFormat = makeFormatRate(1u, kCodecRates[ri]);
                    descs[idx].mSampleRateRange.mMinimum = kCodecRates[ri];
                    descs[idx].mSampleRateRange.mMaximum = kCodecRates[ri];
                    idx++;
                }
                const UInt32 bytes = (UInt32)sizeof(descs);
                if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
                memcpy(outData, descs, bytes);
                *outDataSize = bytes;
                return 0;
            }
            AudioStreamRangedDescription r = { makeFormat(channels), { kRate, kRate } };
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case kVolume:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: REPLY(Float32, gVolume);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(gVolume));
        case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){kMinDb, 0.0}));
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kMute:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: REPLY(UInt32, gMuted);
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kCodecDataSource:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kClassSelectorControl);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kClassDataSourceControl);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kCodecDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kPropSelCurrentItem: {
            UInt32 bytes = gCodecDataSourceCount * (UInt32)sizeof(UInt32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, gCodecDataSources, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kPropSelAvailableItems: {
            UInt32 bytes = gCodecAvailDataSourceCount * (UInt32)sizeof(UInt32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            if (bytes) memcpy(outData, gCodecAvailDataSources, bytes);
            *outDataSize = bytes;
            return 0;
        }
        case kPropSelItemName: REPLY_STR("Bottom Microphone");
        case kPropSelItemKind: REPLY(UInt32, 0);
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kCodecInVolume:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kCodecDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: REPLY(Float32, gCodecInVolume);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(gCodecInVolume));
        case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){kMinDb, 0.0}));
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kCodecInMute:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kCodecDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: REPLY(UInt32, gCodecInMuted);
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kReceiverVolumePrec:
    case kReceiverVolumeMain:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kReceiverDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:
            REPLY(AudioObjectPropertyElement,
                  o == kReceiverVolumePrec ? kReceiverElement : kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: REPLY(Float32, gRcvVolume);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(gRcvVolume));
        case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){kMinDb, 0.0}));
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kReceiverMutePrec:
    case kReceiverMuteMain:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kReceiverDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:
            REPLY(AudioObjectPropertyElement,
                  o == kReceiverMutePrec ? kReceiverElement : kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: REPLY(UInt32, gRcvMuted);
        default: return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a) {
    (void)d; (void)pid;
    uint8_t scratch[2048] = {0};
    UInt32 sz = 0;
    return propertyData(o, a, 0, NULL, sizeof(scratch), &sz, scratch, false) != kAudioHardwareUnknownPropertyError;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)d; (void)pid;
    *out = ((o == kVolume || o == kReceiverVolumePrec || o == kReceiverVolumeMain) &&
            (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           ((o == kMute || o == kReceiverMutePrec || o == kReceiverMuteMain) &&
            a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream || o == kReceiverOutStream) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat || a->mSelector == kAudioStreamPropertyIsActive)) ||
           ((o == kDevice || o == kActuatorDevice || o == kCodecDevice || o == kReceiverDevice) &&
            a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
           ((o == kDevice || o == kCodecDevice || o == kReceiverDevice) &&
            a->mSelector == kPropVoiceProcessing) ||
           (o == kCodecDevice && a->mSelector == kPropDataSource) ||
           (o == kCodecDataSource && a->mSelector == kPropSelCurrentItem) ||
           (o == kCodecInVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (o == kCodecInMute && a->mSelector == kAudioBooleanControlPropertyValue);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size) {
    (void)d; (void)pid;
    uint8_t scratch[2048] = {0};
    UInt32 sz = 0;
    OSStatus r = propertyData(o, a, qs, q, sizeof(scratch), &sz, scratch, false);
    if (r == 0) *size = sz;
    return r;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                UInt32 qs, const void *q, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    return propertyData(o, a, qs, q, inDataSize, outDataSize, outData, true);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                UInt32 qs, const void *q, UInt32 inDataSize, const void *inData) {
    (void)d; (void)pid; (void)qs; (void)q;
    if (o == kVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        if (a->mSelector == kAudioLevelControlPropertyScalarValue) {
            gVolume = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        } else if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            gVolume = toScalar(v);
        }
        HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
        if (c) {
            HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)c + HOUJI_AUDIO_DIAG_OFFSET);
            diag->volume_milli = (UInt32)(gVolume * 1000.0f);
            diag->volume_sets += 1;
        }
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: SetVolume scalar=%.3f db=%.1f", gVolume, toDb(gVolume));
        if (gHost) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            };
            gHost->PropertiesChanged(gHost, kVolume, 2, changed);
        }
        return 0;
    }
    if (o == kMute && a->mSelector == kAudioBooleanControlPropertyValue && inDataSize >= sizeof(UInt32)) {
        gMuted = (*(const UInt32 *)inData) ? 1u : 0u;
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: SetMute muted=%u", (unsigned)gMuted);
        if (gHost) {
            AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            gHost->PropertiesChanged(gHost, kMute, 1, &changed);
        }
        return 0;
    }
    if ((o == kReceiverVolumePrec || o == kReceiverVolumeMain) && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        if (a->mSelector == kAudioLevelControlPropertyScalarValue) {
            gRcvVolume = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        } else if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            gRcvVolume = toScalar(v);
        }
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: SetReceiverVolume(o=%u) scalar=%.3f db=%.1f",
                     (unsigned)o, gRcvVolume, toDb(gRcvVolume));
        if (gHost) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            };
            gHost->PropertiesChanged(gHost, kReceiverVolumePrec, 2, changed);
            gHost->PropertiesChanged(gHost, kReceiverVolumeMain, 2, changed);
        }
        return 0;
    }
    if ((o == kReceiverMutePrec || o == kReceiverMuteMain) &&
        a->mSelector == kAudioBooleanControlPropertyValue && inDataSize >= sizeof(UInt32)) {
        gRcvMuted = (*(const UInt32 *)inData) ? 1u : 0u;
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: SetReceiverMute(o=%u) muted=%u", (unsigned)o, (unsigned)gRcvMuted);
        if (gHost) {
            AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            gHost->PropertiesChanged(gHost, kReceiverMutePrec, 1, &changed);
            gHost->PropertiesChanged(gHost, kReceiverMuteMain, 1, &changed);
        }
        return 0;
    }
    if ((o == kDevice || o == kCodecDevice || o == kReceiverDevice) &&
        a->mSelector == kPropVoiceProcessing && inDataSize >= sizeof(UInt32)) {
        const UInt32 vp = (*(const UInt32 *)inData) ? 1u : 0u;
        atomic_store(&gVoiceProcEnabled, vp);
        pthread_mutex_lock(&gLock);
        syncAudioRouteAndVoiceLocked();
        pthread_mutex_unlock(&gLock);
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: SetVoiceProcessing(o=%u)=%u", (unsigned)o, (unsigned)vp);
        if (gHost) {
            AudioObjectPropertyAddress ch = { kPropVoiceProcessing, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            gHost->PropertiesChanged(gHost, o, 1, &ch);
        }
        return 0;
    }
    if ((o == kCodecDevice && a->mSelector == kPropDataSource) ||
        (o == kCodecDataSource && a->mSelector == kPropSelCurrentItem)) {
        if ((inDataSize % sizeof(UInt32)) != 0) return kAudioHardwareBadPropertySizeError;
        UInt32 cnt = inDataSize / (UInt32)sizeof(UInt32);
        if (cnt > kMaxCodecDataSources) cnt = kMaxCodecDataSources;
        const UInt32 *vals = (const UInt32 *)inData;
        for (UInt32 i = 0; i < cnt; ++i) {
            gCodecDataSources[i] = vals[i];
            codecRememberAvailDataSource(vals[i]);
        }
        gCodecDataSourceCount = cnt;
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec SetDataSource(o=%u) cnt=%u [0]=0x%08x [1]=0x%08x [2]=0x%08x [3]=0x%08x",
                     (unsigned)o, (unsigned)cnt,
                     cnt > 0 ? (unsigned)gCodecDataSources[0] : 0u,
                     cnt > 1 ? (unsigned)gCodecDataSources[1] : 0u,
                     cnt > 2 ? (unsigned)gCodecDataSources[2] : 0u,
                     cnt > 3 ? (unsigned)gCodecDataSources[3] : 0u);
        /* Keep physical Codec stream strictly 1-channel mono (WCD9395 ADC1).
         * Switching Codec to 4-ch interleaved triggers AQMEIO_HAL 960->240 frame mismatch and
         * puts Voice_Processor into permanent downlink state-fault ('stft') on Receiver calls!
         * Still notify sfmt/pft on multi-source sets so VirtualAudio's HALPropertySynchronizer
         * wakes immediately instead of timing out after 2 seconds. */
        if (gHost) {
            if (o == kCodecDataSource) {
                AudioObjectPropertyAddress chCtl = { kPropSelCurrentItem, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                gHost->PropertiesChanged(gHost, kCodecDataSource, 1, &chCtl);
            } else {
                AudioObjectPropertyAddress chDev = { kPropDataSource, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain };
                gHost->PropertiesChanged(gHost, kCodecDevice, 1, &chDev);
            }
            if (cnt > 1u) {
                AudioObjectPropertyAddress chStream[2] = {
                    { kAudioStreamPropertyVirtualFormat,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                    { kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                };
                gHost->PropertiesChanged(gHost, kCodecInStream, 2, chStream);
            }
        }
        return 0;
    }
    if (o == kCodecInVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        gCodecInVolume = (a->mSelector == kAudioLevelControlPropertyDecibelValue) ? toScalar(v) : (v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v));
        if (gHost) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            };
            gHost->PropertiesChanged(gHost, kCodecInVolume, 2, changed);
        }
        return 0;
    }
    if (o == kCodecInMute && a->mSelector == kAudioBooleanControlPropertyValue && inDataSize >= sizeof(UInt32)) {
        gCodecInMuted = (*(const UInt32 *)inData) ? 1u : 0u;
        if (gHost) {
            AudioObjectPropertyAddress ch = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            gHost->PropertiesChanged(gHost, kCodecInMute, 1, &ch);
        }
        return 0;
    }
    if ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream || o == kReceiverOutStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
        if (inDataSize < sizeof(*f)) return kAudioHardwareBadPropertySizeError;
        if (o == kCodecInStream) {
            UInt32 rnum = 1u, rden = 1u;
            if (f->mChannelsPerFrame != 1u ||
                !codecRateRatio(f->mSampleRate, &rnum, &rden))
                return kAudioDeviceUnsupportedFormatError;
            if (fabs(f->mSampleRate - gCodecRate) >= 1.0) {
                pthread_mutex_lock(&gLock);
                gCodecRate = f->mSampleRate;
                gCodecChannels = 1u;
                gCodecZeroSeed++;
                pthread_mutex_unlock(&gLock);
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec stream format -> %.0f Hz %u ch",
                             gCodecRate, (unsigned)gCodecChannels);
                if (gHost) {
                    AudioObjectPropertyAddress chStream[2] = {
                        { kAudioStreamPropertyVirtualFormat,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                        { kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                    };
                    gHost->PropertiesChanged(gHost, kCodecInStream, 2, chStream);
                    AudioObjectPropertyAddress chRate = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                    gHost->PropertiesChanged(gHost, kCodecDevice, 1, &chRate);
                }
            }
            return 0;
        }
        return (f->mSampleRate == kRate && f->mChannelsPerFrame == (o == kOutStream ? 2u : 1u))
            ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (o == kCodecDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        const Float64 sr = *(const Float64 *)inData;
        UInt32 rnum = 1u, rden = 1u;
        if (!codecRateRatio(sr, &rnum, &rden)) return kAudioDeviceUnsupportedFormatError;
        if (fabs(sr - gCodecRate) >= 1.0) {
            pthread_mutex_lock(&gLock);
            gCodecRate = sr;
            gCodecZeroSeed++;
            pthread_mutex_unlock(&gLock);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec NominalSampleRate -> %.0f", gCodecRate);
            if (gHost) {
                AudioObjectPropertyAddress ch = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                gHost->PropertiesChanged(gHost, kCodecDevice, 1, &ch);
            }
        }
        return 0;
    }
    if ((o == kDevice || o == kActuatorDevice || o == kReceiverDevice) && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (inDataSize >= sizeof(Float64) && *(const Float64 *)inData == kRate) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream || o == kReceiverOutStream) && a->mSelector == kAudioStreamPropertyIsActive) {
        return inDataSize >= sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o == kActuatorDevice) {
        pthread_mutex_lock(&gLock);
        ensureHapticWorkerLocked();
        if (gActIoUsers == 0) {
            if (!gHostClockPatched) {
                (void)connectServiceLocked();
                if (gControl) setHostClock();
            }
            gActAnchor = mach_absolute_time();
            gActStartHost = gActAnchor;
            gActFirstTrigHost = 0;
            gActZeroSeed++;
            gActWasActive = 0;
            gActSilentFrames = 0;
            gActLastAmp = 0;
            gActLastPostHost = 0;
            HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Actuator StartIO (seed=%llu spkLead=%u clk=%d)",
                         (unsigned long long)gActZeroSeed, c ? (unsigned)c->lead_frames : 0u, gHostClockPatched);
        }
        gActIoUsers++;
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o == kCodecDevice) {
        pthread_mutex_lock(&gLock);
        if (gCodecIoUsers == 0) {
            (void)connectServiceLocked();
            const uint64_t host = mach_absolute_time();
            if (gControl) {
                setHostClock();
                callService(HoujiAudioStartInput);
                const uint64_t anchor = gControl->out_anchor_host;
                UInt32 num = 1u, den = 1u;
                (void)codecRateRatio(gCodecRate, &num, &den);
                const Float64 cTpf = gHostTicksPerFrame * ((Float64)num / (Float64)den);
                gCodecZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / cTpf) : 0ULL;
            } else {
                gCodecFallbackAnchor = host;
                gCodecZeroOrigin = 0ULL;
            }
            gCodecZeroSeed++;
            gInReadFrame = 0;
            atomic_store(&gCodecSessReads, 0u);
            atomic_store(&gInResyncs, 0u);
            atomic_store(&gInputActive, 1u);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec StartIO (kernel=%d rate=%.0f origin=%llu seed=%llu)",
                         gControl != NULL, gCodecRate, (unsigned long long)gCodecZeroOrigin, (unsigned long long)gCodecZeroSeed);
        }
        gCodecIoUsers++;
        syncAudioRouteAndVoiceLocked();
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o == kReceiverDevice) {
        pthread_mutex_lock(&gLock);
        gDesiredRoute = HoujiAudioRouteReceiver;
        const int wasIdle = (gIoUsers == 0 && gRcvIoUsers == 0);
        if (gRcvIoUsers == 0) {
            (void)connectServiceLocked();
            const uint64_t host = mach_absolute_time();
            if (gControl) {
                setHostClock();
                if (wasIdle) callService(HoujiAudioStartOutput);
                const uint64_t anchor = gControl->out_anchor_host;
                gRcvZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
            } else {
                gRcvFallbackAnchor = host;
                gRcvZeroOrigin = 0ULL;
            }
            gRcvZeroSeed++;
            atomic_store(&gRcvSessWrites, 0u);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Receiver StartIO (kernel=%d origin=%llu seed=%llu vol=%.2f)",
                         gControl != NULL, (unsigned long long)gRcvZeroOrigin, (unsigned long long)gRcvZeroSeed, gRcvVolume);
        }
        gRcvIoUsers++;
        syncAudioRouteAndVoiceLocked();
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    gDesiredRoute = HoujiAudioRouteSpeaker;
    const int wasIdle = (gIoUsers == 0 && gRcvIoUsers == 0);
    if (gIoUsers == 0) {
        (void)connectServiceLocked();
        const uint64_t host = mach_absolute_time();
        if (gControl) {
            setHostClock();
            if (wasIdle) callService(HoujiAudioStartOutput);
            const uint64_t anchor = gControl->out_anchor_host;
            gZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
        } else {
            gFallbackAnchor = host;
            gZeroOrigin = 0ULL;
        }
        gZeroSeed++;
        atomic_store(&gSpkSessWrites, 0u);
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: StartIO (kernel=%d origin=%llu seed=%llu vol=%.2f)",
                     gControl != NULL, (unsigned long long)gZeroOrigin, (unsigned long long)gZeroSeed, gVolume);
    }
    gIoUsers++;
    syncAudioRouteAndVoiceLocked();
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o == kActuatorDevice) {
        pthread_mutex_lock(&gLock);
        if (gActIoUsers > 0 && --gActIoUsers == 0) {
            gActWasActive = 0;
            gActSilentFrames = 0;
            hapPostCmd(0u, 0u, 175u);
            const int32_t startToTrigMs = (gActFirstTrigHost > gActStartHost && gHostTicksPerFrame > 0.0)
                ? (int32_t)((Float64)(gActFirstTrigHost - gActStartHost) / (gHostTicksPerFrame * 48.0)) : -1;
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Actuator StopIO (writes=%u triggers=%u frames=%u start2trig=%dms ahead=%dms)",
                         atomic_load(&gActWriteCount), atomic_load(&gActTriggerCount),
                         (unsigned)gActLastFrames, (int)startToTrigMs, (int)gActLastAheadMs);
        }
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o == kCodecDevice) {
        pthread_mutex_lock(&gLock);
        if (gCodecIoUsers > 0 && --gCodecIoUsers == 0) {
            atomic_store(&gInputActive, 0u);
            if (gControl) callService(HoujiAudioStopInput);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec StopIO (kernel=%d reads=%u)",
                         gControl != NULL, atomic_load(&gReadCount));
        }
        syncAudioRouteAndVoiceLocked();
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o == kReceiverDevice) {
        pthread_mutex_lock(&gLock);
        if (gRcvIoUsers > 0 && --gRcvIoUsers == 0) {
            if (gIoUsers == 0 && gControl) callService(HoujiAudioStopOutput);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Receiver StopIO (kernel=%d rcvWrites=%u spkUsers=%u)",
                         gControl != NULL, atomic_load(&gRcvWriteCount), (unsigned)gIoUsers);
        }
        syncAudioRouteAndVoiceLocked();
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIoUsers > 0 && --gIoUsers == 0) {
        if (gRcvIoUsers == 0 && gControl) callService(HoujiAudioStopOutput);
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: StopIO (kernel=%d writes=%u reads=%u rcvUsers=%u)",
                     gControl != NULL, atomic_load(&gWriteCount), atomic_load(&gReadCount), (unsigned)gRcvIoUsers);
    }
    syncAudioRouteAndVoiceLocked();
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)client;
    const uint64_t now = mach_absolute_time();
    const Float64 period = gHostTicksPerFrame * (Float64)kZeroPeriod;
    if (o == kActuatorDevice) {
        const Float64 actPeriod = gHostTicksPerFrame * (Float64)kActZeroPeriod;
        const uint64_t anchor = gActAnchor ? gActAnchor : now;
        const uint64_t wraps  = now > anchor ? (uint64_t)((Float64)(now - anchor) / actPeriod) : 0ULL;
        *sampleTime = (Float64)(wraps * (uint64_t)kActZeroPeriod);
        *hostTime   = anchor + (uint64_t)((Float64)wraps * actPeriod);
        *seed       = gActZeroSeed;
        return 0;
    }
    HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
    if (o == kCodecDevice) {
        UInt32 num = 1u, den = 1u;
        (void)codecRateRatio(gCodecRate, &num, &den);
        const UInt32 cZeroPeriod = (UInt32)(((uint64_t)kZeroPeriod * (uint64_t)den) / (uint64_t)num);
        const Float64 cTpf = gHostTicksPerFrame * ((Float64)num / (Float64)den);
        const Float64 cPeriod = cTpf * (Float64)cZeroPeriod;
        if (c) {
            const uint64_t anchor = c->out_anchor_host;
            const uint64_t origin = anchor + (uint64_t)((Float64)gCodecZeroOrigin * cTpf);
            const uint64_t wraps  = now > origin ? (uint64_t)((Float64)(now - origin) / cPeriod) : 0ULL;
            *sampleTime = (Float64)(gCodecZeroOrigin + wraps * (uint64_t)cZeroPeriod);
            *hostTime   = origin + (uint64_t)((Float64)wraps * cPeriod);
            *seed       = gCodecZeroSeed;
        } else {
            const uint64_t anchor = gCodecFallbackAnchor ? gCodecFallbackAnchor : now;
            const uint64_t wraps  = now > anchor ? (uint64_t)((Float64)(now - anchor) / cPeriod) : 0ULL;
            *sampleTime = (Float64)(wraps * (uint64_t)cZeroPeriod);
            *hostTime   = anchor + (uint64_t)((Float64)wraps * cPeriod);
            *seed       = gCodecZeroSeed;
        }
        return 0;
    }
    if (o == kReceiverDevice) {
        if (c) {
            const uint64_t anchor = c->out_anchor_host;
            const uint64_t origin = anchor + (uint64_t)((Float64)gRcvZeroOrigin * gHostTicksPerFrame);
            const uint64_t wraps  = now > origin ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
            *sampleTime = (Float64)(gRcvZeroOrigin + wraps * (uint64_t)kZeroPeriod);
            *hostTime   = origin + (uint64_t)((Float64)wraps * period);
            *seed       = gRcvZeroSeed;
        } else {
            const uint64_t anchor = gRcvFallbackAnchor ? gRcvFallbackAnchor : now;
            const uint64_t wraps  = now > anchor ? (uint64_t)((Float64)(now - anchor) / period) : 0ULL;
            *sampleTime = (Float64)(wraps * (uint64_t)kZeroPeriod);
            *hostTime   = anchor + (uint64_t)((Float64)wraps * period);
            *seed       = gRcvZeroSeed;
        }
        return 0;
    }
    if (c) {
        const uint64_t anchor = c->out_anchor_host;
        const uint64_t origin = anchor + (uint64_t)((Float64)gZeroOrigin * gHostTicksPerFrame);
        const uint64_t wraps  = now > origin ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
        *sampleTime = (Float64)(gZeroOrigin + wraps * (uint64_t)kZeroPeriod);
        *hostTime   = origin + (uint64_t)((Float64)wraps * period);
        *seed       = gZeroSeed;
    } else {
        const uint64_t anchor = gFallbackAnchor ? gFallbackAnchor : now;
        const uint64_t wraps  = now > anchor ? (uint64_t)((Float64)(now - anchor) / period) : 0ULL;
        *sampleTime = (Float64)(wraps * (uint64_t)kZeroPeriod);
        *hostTime   = anchor + (uint64_t)((Float64)wraps * period);
        *seed       = gZeroSeed;
    }
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)client;
    if (o == kActuatorDevice || o == kDevice || o == kReceiverDevice) {
        *will = (op == kAudioServerPlugInIOOperationWriteMix);
    } else if (o == kCodecDevice) {
        *will = (op == kAudioServerPlugInIOOperationReadInput);
    } else {
        *will = false;
    }
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary) {
    (void)d; (void)o; (void)client; (void)secondary;
    HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kOutStream && main) {
        const unsigned wc = atomic_fetch_add(&gWriteCount, 1);
        const unsigned swc = atomic_fetch_add(&gSpkSessWrites, 1u);
        if (c && gOut && info) {
            const Float32 *src = (const Float32 *)main;
            const Float32 g = gain();
            uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
            Float32 peak = 0.0f;
            for (UInt32 i = 0; i < frames; ++i, ++t) {
                const Float32 l = src[2u * i] * g;
                const Float32 r = src[2u * i + 1u] * g;
                const Float32 al = fabsf(l), ar = fabsf(r);
                if (al > peak) peak = al;
                if (ar > peak) peak = ar;
                int16_t *dst = gOut + 2u * (t % HOUJI_AUDIO_RING_FRAMES);
                dst[0] = toS16((Float32)dst[0] / 32767.0f + l);
                dst[1] = toS16((Float32)dst[1] / 32767.0f + r);
            }
            if (t > c->out_written) c->out_written = t;
            c->out_written_host = mach_absolute_time();
            HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)c + HOUJI_AUDIO_DIAG_OFFSET);
            diag->writes += 1;
            diag->io_frames = frames;
            const UInt32 p = (UInt32)(fminf(peak, 1.0f) * 32767.0f);
            if (p > diag->mix_peak) diag->mix_peak = p;
            if (swc == 0 || swc == 50 || swc == 150 || (swc % 250u) == 0u) {
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: WriteMix #%u(s=%u) frames=%u peak=%u vol=%.2f muted=%u out_written=%llu",
                             wc + 1u, swc + 1u, (unsigned)frames, (unsigned)p, gVolume, (unsigned)gMuted, (unsigned long long)c->out_written);
            }
        } else if (wc == 0 || (wc % 2000u) == 0u) {
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: WriteMix #%u (standalone, no kernel yet) frames=%u",
                         wc + 1u, (unsigned)frames);
        }
    } else if (op == kAudioServerPlugInIOOperationWriteMix && stream == kReceiverOutStream && main) {
        const unsigned rwc = atomic_fetch_add(&gRcvWriteCount, 1u);
        const unsigned rswc = atomic_fetch_add(&gRcvSessWrites, 1u);
        if (c && gOut && info) {
            const Float32 *src = (const Float32 *)main;
            const Float32 g = rcvGain();
            uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
            Float32 peak = 0.0f;
            for (UInt32 i = 0; i < frames; ++i, ++t) {
                const Float32 s = src[i] * g;
                const Float32 as = fabsf(s);
                if (as > peak) peak = as;
                int16_t *dst = gOut + 2u * (t % HOUJI_AUDIO_RING_FRAMES);
                dst[0] = toS16((Float32)dst[0] / 32767.0f + s);
                dst[1] = toS16((Float32)dst[1] / 32767.0f + s);
            }
            if (t > c->out_written) c->out_written = t;
            c->out_written_host = mach_absolute_time();
            HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)c + HOUJI_AUDIO_DIAG_OFFSET);
            diag->writes += 1;
            diag->io_frames = frames;
            const UInt32 p = (UInt32)(fminf(peak, 1.0f) * 32767.0f);
            if (p > diag->mix_peak) diag->mix_peak = p;
            if (rswc == 0 || rswc == 50 || rswc == 150 || (rswc % 250u) == 0u) {
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Receiver WriteMix #%u(s=%u) frames=%u peak=%u vol=%.2f muted=%u out_written=%llu",
                             rwc + 1u, rswc + 1u, (unsigned)frames, (unsigned)p, gRcvVolume, (unsigned)gRcvMuted, (unsigned long long)c->out_written);
            }
        } else if (rwc == 0 || (rwc % 2000u) == 0u) {
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Receiver WriteMix #%u (standalone) frames=%u",
                         rwc + 1u, (unsigned)frames);
        }
    } else if (op == kAudioServerPlugInIOOperationWriteMix && stream == kActuatorOutStream && main) {
        atomic_fetch_add(&gActWriteCount, 1u);
        const Float32 *src = (const Float32 *)main;
        Float32 peak = 0.0f;
        uint32_t zc = 0;
        Float32 prev = 0.0f;
        for (UInt32 i = 0; i < frames; ++i) {
            const Float32 x = src[i];
            const Float32 ax = fabsf(x);
            if (ax > peak) peak = ax;
            if (i > 0 && prev <= 0.0f && x > 0.01f) zc++;
            prev = x;
        }
        if (peak >= 0.005f) {
            const uint64_t now = mach_absolute_time();
            const uint64_t refreshTicks = (uint64_t)(gHostTicksPerFrame * 1200.0); /* ~25 ms */
            Float32 norm = peak > 1.0f ? 1.0f : peak;
            uint32_t amp = (uint32_t)(220.0f + 780.0f * powf(norm, 0.65f));
            if (amp > 1000u) amp = 1000u;
            uint32_t hz = 175u;
            if (frames >= 128u && zc >= 1u) {
                uint32_t est = (uint32_t)(((uint64_t)zc * (uint64_t)HOUJI_AUDIO_RATE) / (uint64_t)frames);
                if (est >= 135u && est <= 220u) hz = est;
            }
            const int rising = !gActWasActive;
            const int ampDelta = (amp > gActLastAmp) ? (int)(amp - gActLastAmp) : (int)(gActLastAmp - amp);
            const int needRefresh = (now - gActLastPostHost) >= refreshTicks;
            gActSilentFrames = 0;
            if (rising || ampDelta >= 50 || needRefresh) {
                if (rising) {
                    atomic_fetch_add(&gActTriggerCount, 1u);
                    if (!gActFirstTrigHost) gActFirstTrigHost = now;
                    gActLastFrames = frames;
                    if (info && info->mOutputTime.mHostTime && gHostTicksPerFrame > 0.0) {
                        const int64_t diff = (int64_t)info->mOutputTime.mHostTime - (int64_t)now;
                        gActLastAheadMs = (int32_t)((Float64)diff / (gHostTicksPerFrame * 48.0));
                    }
                }
                gActWasActive = 1;
                gActLastAmp = amp;
                gActLastPostHost = now;
                hapPostCmd(2u, amp, hz);
            }
        } else if (gActWasActive) {
            gActSilentFrames += frames;
            if (gActSilentFrames >= 512u) {
                gActWasActive = 0;
                gActSilentFrames = 0;
                gActLastAmp = 0;
                hapPostCmd(0u, 0u, 175u);
            }
        }
    } else if (op == kAudioServerPlugInIOOperationReadInput && (stream == kCodecInStream || stream == kInStream) && main) {
        const unsigned rc = atomic_fetch_add(&gReadCount, 1u);
        const unsigned sc = atomic_fetch_add(&gCodecSessReads, 1u);
        if (atomic_exchange(&gInputActive, 1u) == 0u) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                pthread_mutex_lock(&gLock);
                if (gControl && gCodecIoUsers > 0) callService(HoujiAudioStartInput);
                pthread_mutex_unlock(&gLock);
            });
        }
        Float32 *dst = (Float32 *)main;
        HoujiAudioControl *c = __atomic_load_n(&gControl, __ATOMIC_ACQUIRE);
        if (c && gIn && !gCodecInMuted) {
            const uint64_t written = __atomic_load_n(&c->in_written, __ATOMIC_ACQUIRE);
            HoujiAudioDiag *diag = (HoujiAudioDiag *)((uint8_t *)c + HOUJI_AUDIO_DIAG_OFFSET);
            int32_t peak = 0;
            uint64_t readStart = 0;
            const UInt32 ch = (stream == kCodecInStream && gCodecChannels >= 1u && gCodecChannels <= 4u) ? gCodecChannels : 1u;
            UInt32 rnum = 1u, rden = 1u;
            (void)codecRateRatio(gCodecRate, &rnum, &rden);
            const uint64_t need48 = ((uint64_t)frames * (uint64_t)rnum + (uint64_t)(rden - 1u)) / (uint64_t)rden;
            if (written >= need48 + 1ULL) {
                /* Self-synchronizing FIFO read cursor: lock ~960 frames (20ms @ 48 kHz) behind kernel
                 * write pointer so mInputTime/in_written startup offset or clock drift never
                 * causes silent zero-filled reads. */
                if (gInReadFrame == 0 ||
                    gInReadFrame + need48 + 1ULL > written ||
                    (written - gInReadFrame) > 8192ULL) {
                    const uint64_t targetLag = need48 + 960ULL;
                    gInReadFrame = (written > targetLag) ? (written - targetLag) : 0ULL;
                    atomic_fetch_add(&gInResyncs, 1u);
                    diag->in_misses += 1;
                }
                readStart = gInReadFrame;
                const Float32 inGain = gCodecInVolume > 0.0f ? gCodecInVolume : 1.0f;
                if (rden == 1u) {
                    const Float32 invStep = 1.0f / (Float32)rnum;
                    for (UInt32 i = 0; i < frames; ++i) {
                        int32_t acc = 0;
                        for (UInt32 k = 0; k < rnum; ++k, ++gInReadFrame) {
                            const int16_t s16 = gIn[gInReadFrame % HOUJI_AUDIO_RING_FRAMES];
                            const int32_t av = s16 < 0 ? -s16 : s16;
                            if (av > peak) peak = av;
                            acc += (int32_t)s16;
                        }
                        Float32 fv = (((Float32)acc * invStep) / 32768.0f) * inGain;
                        if (fv > 1.0f) fv = 1.0f;
                        else if (fv < -1.0f) fv = -1.0f;
                        for (UInt32 ci = 0; ci < ch; ++ci) dst[i * ch + ci] = fv;
                    }
                } else {
                    /* Exact rational linear interpolation (e.g. 48 kHz -> 32 kHz, rnum=3, rden=2). */
                    const uint64_t base = gInReadFrame;
                    for (UInt32 i = 0; i < frames; ++i) {
                        const uint64_t posNum = (uint64_t)i * (uint64_t)rnum;
                        const uint64_t idx0 = base + (posNum / (uint64_t)rden);
                        const uint64_t frac = posNum % (uint64_t)rden;
                        const int16_t s0 = gIn[idx0 % HOUJI_AUDIO_RING_FRAMES];
                        const int16_t s1 = gIn[(idx0 + 1ULL) % HOUJI_AUDIO_RING_FRAMES];
                        const int32_t av = s0 < 0 ? -s0 : s0;
                        if (av > peak) peak = av;
                        const Float32 s = frac ? ((Float32)s0 * (Float32)(rden - frac) + (Float32)s1 * (Float32)frac) / (Float32)rden : (Float32)s0;
                        Float32 fv = (s / 32768.0f) * inGain;
                        if (fv > 1.0f) fv = 1.0f;
                        else if (fv < -1.0f) fv = -1.0f;
                        for (UInt32 ci = 0; ci < ch; ++ci) dst[i * ch + ci] = fv;
                    }
                    gInReadFrame = base + ((uint64_t)frames * (uint64_t)rnum) / (uint64_t)rden;
                }
            } else {
                memset(dst, 0, (size_t)frames * (size_t)ch * sizeof(Float32));
            }
            if (sc == 0 || sc == 25 || sc == 100 || sc == 300 || (sc > 0 && (sc % 1000u) == 0u)) {
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: ReadInput #%u(s=%u) frames=%u rate=%.0f ch=%u peak=%d rd=%llu wr=%llu resync=%u",
                             rc + 1u, sc + 1u, (unsigned)frames, gCodecRate, (unsigned)ch, (int)peak,
                             (unsigned long long)readStart, (unsigned long long)written,
                             atomic_load(&gInResyncs));
            }
        } else {
            const UInt32 ch = (stream == kCodecInStream && gCodecChannels >= 1u && gCodecChannels <= 4u) ? gCodecChannels : 1u;
            memset(main, 0, (size_t)frames * (size_t)ch * sizeof(Float32));
        }
    }
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice,
    AddDeviceClient, RemoveDeviceClient, PerformDeviceConfigurationChange, AbortDeviceConfigurationChange,
    HasProperty, IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData,
    StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation, DoIOOperation, EndIOOperation
};
static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

__attribute__((visibility("default")))
void *HoujiAudio_Create(CFAllocatorRef allocator, CFUUIDRef typeUUID) {
    (void)allocator;
    if (!typeUUID || !CFEqual(typeUUID, kAudioServerPlugInTypeUUID)) return NULL;
    return &gDriverInterfacePtr;
}
