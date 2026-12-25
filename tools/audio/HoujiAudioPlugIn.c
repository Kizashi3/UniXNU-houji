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
    kCodecInMute = 13
};
#define kPlugInBundleID   "org.unixnu.houji.audio"
#define kDeviceUID        "Speaker"
#define kModelUID         "HoujiAudioModel"
#define kActuatorUID      "Actuator"
#define kActuatorModelUID "HoujiActuatorModel"
#define kCodecUID         "Codec"
#define kCodecModelUID    "HoujiCodecModel"
#define kMicDataSourceID  ((UInt32)'imic')
#define kPropDataSources        ((AudioObjectPropertySelector)'ssc#')
#define kPropDataSource         ((AudioObjectPropertySelector)'ssrc')
#define kPropDataSourceNameCF   ((AudioObjectPropertySelector)'lscn')
#define kPropStreamConfig       ((AudioObjectPropertySelector)'slay')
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
static UInt32 gCodecDataSource = kMicDataSourceID;
static Float32 gCodecInVolume = 1.0f;
static UInt32 gCodecInMuted = 0;
static uint64_t gInReadFrame = 0;
static atomic_uint gCodecSessReads = 0;
static atomic_uint gInResyncs = 0;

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

static AudioStreamBasicDescription makeFormat(UInt32 channels) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = kRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4u * channels;
    f.mFramesPerPacket = 1u;
    f.mBytesPerFrame = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 32u;
    return f;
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
            return 3;
        }
        if (scope == kAudioObjectPropertyScopeOutput) {
            out[0] = kDevice;
            out[1] = kActuatorDevice;
            return 2;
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
        if (ok && gIoUsers > 0) {
            callService(HoujiAudioStartOutput);
            const uint64_t host = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            gZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
            gZeroSeed++;
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: late-attached while IO active (origin=%llu seed=%llu)",
                         (unsigned long long)gZeroOrigin, (unsigned long long)gZeroSeed);
        }
        if (ok && gCodecIoUsers > 0) {
            callService(HoujiAudioStartInput);
            const uint64_t host = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            gCodecZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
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
                             UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)qs; (void)q;
    const AudioObjectPropertySelector s = a->mSelector;
    if (o <= kCodecInMute && (s == kAudioObjectPropertyCustomPropertyInfoList ||
        ((s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList) && o == kPlugIn) ||
        ((s == 'taps') && (o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream)))) {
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
            AudioObjectID list[3];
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
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 0);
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
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 0);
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
        case kAudioDevicePropertyClockDomain: REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, gCodecIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            REPLY(UInt32, a->mScope == kAudioObjectPropertyScopeOutput ? 0u : 1u);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 0);
        case kAudioDevicePropertyLatency: REPLY(UInt32, 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertySafetyOffset: REPLY(UInt32, 2u * HOUJI_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kPropDataSources: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) { *outDataSize = 0; return 0; }
            REPLY(UInt32, kMicDataSourceID);
        }
        case kPropDataSource: {
            if (a->mScope == kAudioObjectPropertyScopeOutput) return kAudioHardwareUnknownPropertyError;
            REPLY(UInt32, gCodecDataSource);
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
                abl->mBuffers[0].mNumberChannels = HOUJI_AUDIO_IN_CHANNELS;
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
    case kOutStream:
    case kInStream:
    case kActuatorOutStream:
    case kCodecInStream: {
        const Boolean isIn = (o == kInStream || o == kCodecInStream);
        const UInt32 channels = (o == kOutStream) ? 2u : 1u;
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:
            REPLY(AudioObjectID, o == kCodecInStream ? kCodecDevice : (o == kActuatorOutStream ? kActuatorDevice : kDevice));
        case kAudioObjectPropertyName:
            if (o == kActuatorOutStream) REPLY_STR("Actuator");
            if (o == kOutStream) REPLY_STR("Speaker");
            REPLY_STR("Microphone");
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive: REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection: REPLY(UInt32, isIn ? 1u : 0u);
        case kAudioStreamPropertyTerminalType: REPLY(UInt32, isIn ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency: REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, makeFormat(channels));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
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
        case kPropSelCurrentItem: REPLY(UInt32, gCodecDataSource);
        case kPropSelAvailableItems: REPLY(UInt32, kMicDataSourceID);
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
    default:
        return kAudioHardwareBadObjectError;
    }
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a) {
    (void)d; (void)pid;
    uint8_t scratch[256] = {0};
    UInt32 sz = 0;
    return propertyData(o, a, 0, NULL, sizeof(scratch), &sz, scratch) != kAudioHardwareUnknownPropertyError;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)d; (void)pid;
    *out = (o == kVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (o == kMute && a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream) && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat || a->mSelector == kAudioStreamPropertyIsActive)) ||
           ((o == kDevice || o == kActuatorDevice || o == kCodecDevice) && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
           (o == kCodecDevice && a->mSelector == kPropDataSource) ||
           (o == kCodecDataSource && a->mSelector == kPropSelCurrentItem) ||
           (o == kCodecInVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (o == kCodecInMute && a->mSelector == kAudioBooleanControlPropertyValue);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size) {
    (void)d; (void)pid;
    uint8_t scratch[256] = {0};
    UInt32 sz = 0;
    OSStatus r = propertyData(o, a, qs, q, sizeof(scratch), &sz, scratch);
    if (r == 0) *size = sz;
    return r;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                UInt32 qs, const void *q, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    return propertyData(o, a, qs, q, inDataSize, outDataSize, outData);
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
    if ((o == kCodecDevice && a->mSelector == kPropDataSource) ||
        (o == kCodecDataSource && a->mSelector == kPropSelCurrentItem)) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        gCodecDataSource = *(const UInt32 *)inData;
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec SetDataSource(o=%u)=0x%08x", (unsigned)o, (unsigned)gCodecDataSource);
        return 0;
    }
    if (o == kCodecInVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        gCodecInVolume = (a->mSelector == kAudioLevelControlPropertyDecibelValue) ? toScalar(v) : (v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v));
        return 0;
    }
    if (o == kCodecInMute && a->mSelector == kAudioBooleanControlPropertyValue && inDataSize >= sizeof(UInt32)) {
        gCodecInMuted = (*(const UInt32 *)inData) ? 1u : 0u;
        return 0;
    }
    if ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
        return (inDataSize >= sizeof(*f) && f->mSampleRate == kRate &&
                f->mChannelsPerFrame == (o == kOutStream ? 2u : 1u)) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kDevice || o == kActuatorDevice || o == kCodecDevice) && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (inDataSize >= sizeof(Float64) && *(const Float64 *)inData == kRate) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || o == kInStream || o == kActuatorOutStream || o == kCodecInStream) && a->mSelector == kAudioStreamPropertyIsActive) {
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
                gCodecZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
            } else {
                gCodecFallbackAnchor = host;
                gCodecZeroOrigin = 0ULL;
            }
            gCodecZeroSeed++;
            gInReadFrame = 0;
            atomic_store(&gCodecSessReads, 0u);
            atomic_store(&gInResyncs, 0u);
            atomic_store(&gInputActive, 1u);
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: Codec StartIO (kernel=%d origin=%llu seed=%llu)",
                         gControl != NULL, (unsigned long long)gCodecZeroOrigin, (unsigned long long)gCodecZeroSeed);
        }
        gCodecIoUsers++;
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIoUsers == 0) {
        (void)connectServiceLocked();
        const uint64_t host = mach_absolute_time();
        if (gControl) {
            setHostClock();
            callService(HoujiAudioStartOutput);
            const uint64_t anchor = gControl->out_anchor_host;
            gZeroOrigin = host > anchor ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame) : 0ULL;
        } else {
            gFallbackAnchor = host;
            gZeroOrigin = 0ULL;
        }
        gZeroSeed++;
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: StartIO (kernel=%d origin=%llu seed=%llu vol=%.2f)",
                     gControl != NULL, (unsigned long long)gZeroOrigin, (unsigned long long)gZeroSeed, gVolume);
    }
    gIoUsers++;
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
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIoUsers > 0 && --gIoUsers == 0) {
        if (gControl) callService(HoujiAudioStopOutput);
        os_log_error(OS_LOG_DEFAULT, "HoujiAudio: StopIO (kernel=%d writes=%u reads=%u)",
                     gControl != NULL, atomic_load(&gWriteCount), atomic_load(&gReadCount));
    }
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
        if (c) {
            const uint64_t anchor = c->out_anchor_host;
            const uint64_t origin = anchor + (uint64_t)((Float64)gCodecZeroOrigin * gHostTicksPerFrame);
            const uint64_t wraps  = now > origin ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
            *sampleTime = (Float64)(gCodecZeroOrigin + wraps * (uint64_t)kZeroPeriod);
            *hostTime   = origin + (uint64_t)((Float64)wraps * period);
            *seed       = gCodecZeroSeed;
        } else {
            const uint64_t anchor = gCodecFallbackAnchor ? gCodecFallbackAnchor : now;
            const uint64_t wraps  = now > anchor ? (uint64_t)((Float64)(now - anchor) / period) : 0ULL;
            *sampleTime = (Float64)(wraps * (uint64_t)kZeroPeriod);
            *hostTime   = anchor + (uint64_t)((Float64)wraps * period);
            *seed       = gCodecZeroSeed;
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
    if (o == kActuatorDevice || o == kDevice) {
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
            if (wc == 0 || wc == 50 || (wc % 2000u) == 0u) {
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: WriteMix #%u frames=%u peak=%u vol=%.2f out_written=%llu",
                             wc + 1u, (unsigned)frames, (unsigned)p, gVolume, (unsigned long long)c->out_written);
            }
        } else if (wc == 0 || (wc % 2000u) == 0u) {
            os_log_error(OS_LOG_DEFAULT, "HoujiAudio: WriteMix #%u (standalone, no kernel yet) frames=%u",
                         wc + 1u, (unsigned)frames);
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
            if (written >= (uint64_t)frames) {
                /* Self-synchronizing FIFO read cursor: lock ~960 frames (20ms) behind kernel
                 * write pointer so mInputTime/in_written startup offset or clock drift never
                 * causes silent zero-filled reads. */
                if (gInReadFrame == 0 ||
                    gInReadFrame + (uint64_t)frames > written ||
                    (written - gInReadFrame) > 8192ULL) {
                    const uint64_t targetLag = (uint64_t)frames + 960ULL;
                    gInReadFrame = (written > targetLag) ? (written - targetLag) : 0ULL;
                    atomic_fetch_add(&gInResyncs, 1u);
                    diag->in_misses += 1;
                }
                readStart = gInReadFrame;
                const Float32 gain = gCodecInVolume > 0.0f ? gCodecInVolume : 1.0f;
                for (UInt32 i = 0; i < frames; ++i, ++gInReadFrame) {
                    const int16_t s16 = gIn[gInReadFrame % HOUJI_AUDIO_RING_FRAMES];
                    const int32_t av = s16 < 0 ? -s16 : s16;
                    if (av > peak) peak = av;
                    Float32 fv = ((Float32)s16 / 32768.0f) * gain;
                    if (fv > 1.0f) fv = 1.0f;
                    else if (fv < -1.0f) fv = -1.0f;
                    dst[i] = fv;
                }
            } else {
                memset(dst, 0, (size_t)frames * sizeof(Float32));
            }
            if (sc == 0 || sc == 25 || sc == 100 || sc == 300 || (sc > 0 && (sc % 1000u) == 0u)) {
                os_log_error(OS_LOG_DEFAULT, "HoujiAudio: ReadInput #%u(s=%u) frames=%u peak=%d rd=%llu wr=%llu resync=%u",
                             rc + 1u, sc + 1u, (unsigned)frames, (int)peak,
                             (unsigned long long)readStart, (unsigned long long)written,
                             atomic_load(&gInResyncs));
            }
        } else {
            memset(main, 0, (size_t)frames * sizeof(Float32));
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
