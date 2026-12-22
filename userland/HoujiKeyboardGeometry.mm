// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + dictation availability loop root-cause fix.
#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <unistd.h>

@interface HoujiDictVerifyDelegate : NSObject
@property (nonatomic, assign) int hits;
- (void)dictationConnnectionDidChangeAvailability:(id)conn;
@end

using MacSyscallFn = int (*)(const char *, int, void *);
static MacSyscallFn gMacSyscall = nullptr;
static constexpr int kHoujiKbDiagCall = 0x484b4231;
static constexpr int kHoujiTopCpuCall = 0x484b4232;

static void initMacSyscall() {
    if (!gMacSyscall) gMacSyscall = (MacSyscallFn)dlsym(RTLD_DEFAULT, "__mac_syscall");
}

static void kbLogC(const char *msg) {
    if (gMacSyscall && msg && msg[0]) (void)gMacSyscall("HOUJI_KB", kHoujiKbDiagCall, (void *)msg);
}

static void topCpu(const char *tag) {
    if (gMacSyscall && tag) (void)gMacSyscall("HOUJI_KB", kHoujiTopCpuCall, (void *)tag);
}

static void report(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    if (line.UTF8String) kbLogC(line.UTF8String);
}

namespace {

struct Insets { CGFloat top, left, bottom, right; };
using SizeMethod = CGSize (*)(id, SEL, NSInteger);
using PaddingMethod = Insets (*)(id, SEL, NSInteger, id);
using WidthMethod = CGFloat (*)(id, SEL);

struct Entry { const char *name; SEL selector; SizeMethod original; };
Entry gSizeEntries[] = {
    {"defaultSizeForInterfaceOrientation:", nullptr, nullptr},
    {"keyboardSizeForInterfaceOrientation:", nullptr, nullptr},
    {"sizeForInterfaceOrientation:", nullptr, nullptr},
};
PaddingMethod gPaddingOriginal = nullptr;
SEL gPaddingSelector = nullptr;
WidthMethod gTraitsWidthOriginal = nullptr;
SEL gTraitsWidthSelector = nullptr;
thread_local bool gInGeometry = false;

bool exactType(Method method, unsigned argument, const char *expected) {
    char *type = (argument == UINT_MAX) ? method_copyReturnType(method) : method_copyArgumentType(method, argument);
    const bool same = type && !strcmp(type, expected);
    free(type);
    return same;
}

bool queryHoujiMainScreen(CGRect *outBounds, CGRect *outNative, CGFloat *outScale, NSInteger *outIdiom) {
    Class screenClass = NSClassFromString(@"UIScreen");
    Class deviceClass = NSClassFromString(@"UIDevice");
    if (!screenClass || !deviceClass) return false;
    id screen = ((id (*)(id, SEL))objc_msgSend)(screenClass, sel_registerName("mainScreen"));
    id device = ((id (*)(id, SEL))objc_msgSend)(deviceClass, sel_registerName("currentDevice"));
    if (!screen || !device) return false;
    const NSInteger idiom = ((NSInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("userInterfaceIdiom"));
    const CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("bounds"));
    const CGRect native = ((CGRect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("nativeBounds"));
    const CGFloat scale = ((CGFloat (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale"));
    if (outBounds) *outBounds = bounds;
    if (outNative) *outNative = native;
    if (outScale) *outScale = scale;
    if (outIdiom) *outIdiom = idiom;
    return idiom == 0 && scale == 3.0 &&
        native.size.width == 1200.0 && native.size.height == 2670.0 &&
        bounds.size.width == 400.0 && bounds.size.height == 890.0;
}

CGSize adjustedSize(id receiver, SEL selector, NSInteger orientation, CGSize original) {
    if (gInGeometry || !NSThread.isMainThread || (orientation != 1 && orientation != 2)) return original;
    gInGeometry = true;
    CGSize result = original;
    @try {
        CGRect bounds = CGRectZero, native = CGRectZero;
        CGFloat scale = 0; NSInteger idiom = -1;
        const bool target = queryHoujiMainScreen(&bounds, &native, &scale, &idiom);
        Insets pad = {0, 0, 0, 0};
        if (gPaddingOriginal && gPaddingSelector) pad = gPaddingOriginal(receiver, gPaddingSelector, orientation, nil);
        const CGFloat width = bounds.size.width - pad.left - pad.right;
        if (target && std::isfinite(width) && std::isfinite(original.width) &&
            std::isfinite(original.height) && original.height > 0 && original.height < 890 &&
            std::isfinite(pad.left) && std::isfinite(pad.right) && pad.left >= 0 && pad.right >= 0 &&
            width >= 300.0 && width <= 400.0) {
            result.width = width;
        }
    } @catch (NSException *ex) { result = original; }
    gInGeometry = false;
    return result;
}

CGSize sizeReplacement(id receiver, SEL selector, NSInteger orientation) {
    for (const auto &entry : gSizeEntries) {
        if (entry.selector == selector && entry.original) {
            return adjustedSize(receiver, selector, orientation, entry.original(receiver, selector, orientation));
        }
    }
    return CGSizeMake(400.0, 291.0);
}

CGFloat traitsWidthReplacement(id receiver, SEL selector) {
    const CGFloat orig = gTraitsWidthOriginal ? gTraitsWidthOriginal(receiver, selector) : 400.0;
    if (gInGeometry || !NSThread.isMainThread) return orig;
    gInGeometry = true;
    CGFloat result = orig;
    @try {
        CGRect bounds = CGRectZero, native = CGRectZero;
        CGFloat scale = 0; NSInteger idiom = -1;
        if (queryHoujiMainScreen(&bounds, &native, &scale, &idiom) && std::isfinite(orig) && orig >= 370.0 && orig <= 435.0) {
            result = bounds.size.width;
        }
    } @catch (NSException *ex) { result = orig; }
    gInGeometry = false;
    return result;
}

// Safety fallback if any sandboxed process still reads nil before/without com.apple.assistant.support key.
using OfflineStatusFn = id (*)(id, SEL);
OfflineStatusFn gOrigOfflineStatus = nullptr;
id safeOfflineDictationStatus(id self, SEL _cmd) {
    id res = gOrigOfflineStatus ? gOrigOfflineStatus(self, _cmd) : nil;
    return [res isKindOfClass:[NSDictionary class]] ? res : @{};
}

void installOfflineStatusGuard() {
    Class afp = NSClassFromString(@"AFPreferences");
    if (!afp) return;
    SEL s = sel_registerName("offlineDictationStatus");
    Method m = class_getInstanceMethod(afp, s);
    if (m && !gOrigOfflineStatus) {
        gOrigOfflineStatus = (OfflineStatusFn)method_getImplementation(m);
        class_replaceMethod(afp, s, (IMP)safeOfflineDictationStatus, method_getTypeEncoding(m));
    }
}

void seedKeyboardAndDictationPrefsInSpringBoard() {
    @autoreleasepool {
        // 1. Ensure AppleKeyboards is seeded on fresh Data volumes.
        CFPropertyListRef curKb = CFPreferencesCopyValue(
            CFSTR("AppleKeyboards"), kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        if (!curKb || CFGetTypeID(curKb) != CFArrayGetTypeID() || CFArrayGetCount((CFArrayRef)curKb) == 0) {
            NSArray *defaults = @[
                @"zh_Hans-Pinyin@sw=Pinyin-Simplified;hw=Automatic",
                @"emoji@sw=Emoji",
                @"en_US@sw=QWERTY;hw=Automatic",
            ];
            CFPreferencesSetValue(CFSTR("AppleKeyboards"), (__bridge CFPropertyListRef)defaults,
                kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPreferencesSetValue(CFSTR("AppleKeyboardsExpanded"), (__bridge CFPropertyListRef)@1,
                kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            report(@"KB-SEED wrote AppleKeyboards(3)");
        }
        if (curKb) CFRelease(curKb);

        // 2. Seed com.apple.assistant.support["Offline Dictation Status"] = {} if absent.
        // Without this key, AFDictationConnection -forcedOfflineDictationIsAvailableForLanguage:synchronous:
        // leaves _knownOfflineInstalledLanguages == nil and dispatches _availabilityChanged on EVERY
        // call while offline, causing a 150Hz UIKeyboardDictationAvailabilityDidChangeNotification storm.
        CFStringRef domain = CFSTR("com.apple.assistant.support");
        CFStringRef key = CFSTR("Offline Dictation Status");
        CFPropertyListRef curDict = CFPreferencesCopyValue(
            key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        const bool hadDict = curDict && CFGetTypeID(curDict) == CFDictionaryGetTypeID();
        if (curDict) CFRelease(curDict);
        if (!hadDict) {
            NSDictionary *empty = @{};
            CFPreferencesSetValue(key, (__bridge CFPropertyListRef)empty,
                domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            Boolean syncOk = CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPropertyListRef verify = CFPreferencesCopyValue(
                key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            const bool ok = verify && CFGetTypeID(verify) == CFDictionaryGetTypeID();
            if (verify) CFRelease(verify);
            report(@"KB-DICT-SEED wrote OfflineDictationStatus={} sync=%d verify=%d",
                syncOk ? 1 : 0, ok ? 1 : 0);
        } else {
            report(@"KB-DICT-SEED OfflineDictationStatus already present");
        }

        // 3. Self-verify AFDictationConnection no longer loops (before installing fallback guard!).
        (void)dlopen("/System/Library/PrivateFrameworks/AssistantServices.framework/AssistantServices", RTLD_NOW);
        Class afp = NSClassFromString(@"AFPreferences");
        Class afdc = NSClassFromString(@"AFDictationConnection");
        id prefs = (afp && [afp respondsToSelector:sel_registerName("sharedPreferences")])
            ? ((id (*)(id, SEL))objc_msgSend)(afp, sel_registerName("sharedPreferences")) : nil;
        id st = (prefs && [prefs respondsToSelector:sel_registerName("offlineDictationStatus")])
            ? ((id (*)(id, SEL))objc_msgSend)(prefs, sel_registerName("offlineDictationStatus")) : nil;
        report(@"KB-DICT-VERIFY native offlineDictationStatus=%@ (nonNil=%d)",
            st ? NSStringFromClass([st class]) : @"<nil>", st != nil ? 1 : 0);

        if (afdc) {
            static HoujiDictVerifyDelegate *del = nil;
            del = [HoujiDictVerifyDelegate new];
            id dc = [[afdc alloc] init];
            if ([dc respondsToSelector:sel_registerName("setDelegate:")]) {
                ((void (*)(id, SEL, id))objc_msgSend)(dc, sel_registerName("setDelegate:"), del);
            }
            SEL availSel = sel_registerName("dictationIsAvailableForLanguage:");
            if ([dc respondsToSelector:availSel]) {
                for (int i = 0; i < 5; i++) {
                    (void)((BOOL (*)(id, SEL, id))objc_msgSend)(dc, availSel, @"zh-Hans-CN");
                }
            }
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                report(@"KB-DICT-VERIFY 5x calls -> availCallbacks=%d (expect <=1)", del.hits);
                (void)dc;
            });
        }
    }
}

void installLightweightVerifyObserver() {
    static std::atomic<int> gDictNotifs{0};
    static bool gLoggedCpu = false;
    [[NSNotificationCenter defaultCenter] addObserverForName:@"UIKeyboardDictationAvailabilityDidChangeNotification"
        object:nil queue:nil usingBlock:^(NSNotification *) {
        int c = gDictNotifs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (c == 1 || c == 5 || c == 25 || c == 100) {
            report(@"KB-VNOTIF %s(%d) dictAvail x%d", getprogname(), getpid(), c);
        }
    }];
    [[NSNotificationCenter defaultCenter] addObserverForName:@"UIKeyboardDidShowNotification"
        object:nil queue:nil usingBlock:^(NSNotification *) {
        if (!gLoggedCpu) {
            gLoggedCpu = true;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)),
                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                report(@"KB-VSHOW %s(%d) 8s-after-show dictAvailTotal=%d",
                    getprogname(), getpid(), gDictNotifs.load(std::memory_order_relaxed));
                topCpu("kb8s");
            });
        }
    }];
}


// ============================================================================
// Xiaomi 14 (houji) P1-2 Adjustable Flash LED Torch (AVFlashlight -> HoujiTorch)
// ============================================================================
namespace {

using IOServiceMatchingFn = CFMutableDictionaryRef (*)(const char *);
using IOServiceGetMatchingServiceFn = uint32_t (*)(uint32_t, CFDictionaryRef);
using IOServiceOpenFn = int32_t (*)(uint32_t, uint32_t, uint32_t, uint32_t *);
using IOConnectCallScalarMethodFn = int32_t (*)(uint32_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
using IOObjectReleaseFn = int32_t (*)(uint32_t);

struct TorchIoKit {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    bool loaded = false;
    IOServiceMatchingFn matching = nullptr;
    IOServiceGetMatchingServiceFn getSvc = nullptr;
    IOServiceOpenFn svcOpen = nullptr;
    IOConnectCallScalarMethodFn callScalar = nullptr;
    IOObjectReleaseFn objRelease = nullptr;
    uint32_t conn = 0;
    float level = 0.0f;
};

TorchIoKit gTorch;

bool torchEnsureConnLocked() {
    if (gTorch.conn) return true;
    if (!gTorch.loaded) {
        gTorch.loaded = true;
        void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        if (h) {
            gTorch.matching = (IOServiceMatchingFn)dlsym(h, "IOServiceMatching");
            gTorch.getSvc = (IOServiceGetMatchingServiceFn)dlsym(h, "IOServiceGetMatchingService");
            gTorch.svcOpen = (IOServiceOpenFn)dlsym(h, "IOServiceOpen");
            gTorch.callScalar = (IOConnectCallScalarMethodFn)dlsym(h, "IOConnectCallScalarMethod");
            gTorch.objRelease = (IOObjectReleaseFn)dlsym(h, "IOObjectRelease");
        }
    }
    if (!gTorch.matching || !gTorch.getSvc || !gTorch.svcOpen || !gTorch.callScalar || !gTorch.objRelease) return false;
    CFMutableDictionaryRef dict = gTorch.matching("HoujiTorch");
    if (!dict) return false;
    uint32_t svc = gTorch.getSvc(0, dict); /* kIOMainPortDefault = 0 */
    if (!svc) { report(@"HOUJI-TORCH-UI: IOServiceGetMatchingService(HoujiTorch) returned 0"); return false; }
    uint32_t conn = 0;
    int32_t kr = gTorch.svcOpen(svc, mach_task_self(), 0, &conn);
    gTorch.objRelease(svc);
    if (kr != 0 || !conn) {
        report(@"HOUJI-TORCH-UI: IOServiceOpen failed kr=0x%x", (unsigned)kr);
        return false;
    }
    gTorch.conn = conn;
    /* Sync existing hardware brightness (e.g. if SpringBoard restarted while torch was on) */
    uint64_t outVal = 0;
    uint32_t outCnt = 1;
    if (gTorch.callScalar(gTorch.conn, 1, nullptr, 0, &outVal, &outCnt) == 0 && outVal <= 1000ULL) {
        gTorch.level = (float)outVal / 1000.0f;
    }
    report(@"HOUJI-TORCH-UI: connected HoujiTorch conn=%u level=%.3f", conn, gTorch.level);
    return true;
}

int32_t torchSetPermille(uint64_t permille) {
    pthread_mutex_lock(&gTorch.lock);
    int32_t kr = -1;
    if (torchEnsureConnLocked()) {
        kr = gTorch.callScalar(gTorch.conn, 0, &permille, 1, nullptr, nullptr);
        if (kr == 0) gTorch.level = (permille == 0) ? 0.0f : ((float)permille / 1000.0f);
    }
    pthread_mutex_unlock(&gTorch.lock);
    return kr;
}

bool torchIsOverheated() {
    pthread_mutex_lock(&gTorch.lock);
    bool hot = false;
    if (torchEnsureConnLocked()) {
        uint64_t outVal = 0;
        uint32_t outCnt = 1;
        if (gTorch.callScalar(gTorch.conn, 2, nullptr, 0, &outVal, &outCnt) == 0) {
            hot = (outVal != 0);
        }
    }
    pthread_mutex_unlock(&gTorch.lock);
    return hot;
}

float torchGetLevel() {
    pthread_mutex_lock(&gTorch.lock);
    if (!gTorch.conn) (void)torchEnsureConnLocked();
    float lvl = gTorch.level;
    pthread_mutex_unlock(&gTorch.lock);
    return lvl;
}

using RawInitImp = void *(*)(void *, SEL);
using RawDeallocImp = void (*)(void *, SEL);
static RawInitImp gNSObjectInit = nullptr;
static RawDeallocImp gNSObjectDealloc = nullptr;

void *avfInit(void *self, SEL _cmd) {
    void *obj = gNSObjectInit ? gNSObjectInit(self, _cmd) : self;
    pthread_mutex_lock(&gTorch.lock);
    bool ok = torchEnsureConnLocked();
    pthread_mutex_unlock(&gTorch.lock);
    report(@"HOUJI-TORCH-UI: init obj=%p hw_ok=%d conn=%u", obj, ok ? 1 : 0, gTorch.conn);
    return obj;
}

void avfDealloc(void *self, SEL _cmd) {
    if (gNSObjectDealloc) gNSObjectDealloc(self, _cmd);
}

BOOL avfHasFlashlight(id, SEL) { return YES; }
BOOL avfNo(id, SEL) { return NO; }
BOOL avfYes(id, SEL) { return YES; }
int avfZeroInt(id, SEL) { return 0; }
void avfNoop(id, SEL) {}
void avfSetFloatNoop(id, SEL, float) {}
float avfBeamHalf(id, SEL) { return 0.5f; }
BOOL avfIsOverheated(id, SEL) { return torchIsOverheated() ? YES : NO; }
float avfFlashlightLevel(id, SEL) { return torchGetLevel(); }

BOOL avfTurnPowerOn(id, SEL, NSError **outError) {
    pthread_mutex_lock(&gTorch.lock);
    bool ok = torchEnsureConnLocked();
    pthread_mutex_unlock(&gTorch.lock);
    if (ok && torchIsOverheated()) {
        if (outError) *outError = [NSError errorWithDomain:@"HoujiTorch" code:1 userInfo:nil];
        return NO;
    }
    report(@"HOUJI-TORCH-UI: turnPowerOn ok=%d", ok ? 1 : 0);
    return ok ? YES : NO;
}

void avfTurnPowerOff(id self, SEL) {
    [self willChangeValueForKey:@"flashlightLevel"];
    int32_t kr = torchSetPermille(0);
    [self didChangeValueForKey:@"flashlightLevel"];
    report(@"HOUJI-TORCH-UI: turnPowerOff kr=0x%x", (unsigned)kr);
}

BOOL avfSetLevel(id self, SEL, float level, NSError **outError) {
    if (!std::isfinite(level) || level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    uint64_t pm = 0;
    if (level > 0.001f) {
        long rounded = lroundf(level * 1000.0f);
        if (rounded < 1) rounded = 1;
        if (rounded > 1000) rounded = 1000;
        pm = (uint64_t)rounded;
    }
    [self willChangeValueForKey:@"flashlightLevel"];
    int32_t kr = torchSetPermille(pm);
    [self didChangeValueForKey:@"flashlightLevel"];
    report(@"HOUJI-TORCH-UI: setLevel=%.3f pm=%llu kr=0x%x", level, (unsigned long long)pm, (unsigned)kr);
    if (kr != 0) {
        if (outError) *outError = [NSError errorWithDomain:@"HoujiTorch" code:kr userInfo:nil];
        return NO;
    }
    return YES;
}

void replaceInst(Class cls, const char *selName, IMP imp, const char *fallbackTypes) {
    SEL s = sel_registerName(selName);
    Method m = class_getInstanceMethod(cls, s);
    const char *types = m ? method_getTypeEncoding(m) : fallbackTypes;
    if (m || fallbackTypes) class_replaceMethod(cls, s, imp, types);
}

void replaceCls(Class cls, const char *selName, IMP imp, const char *fallbackTypes) {
    Class meta = object_getClass(cls);
    if (!meta) return;
    SEL s = sel_registerName(selName);
    Method m = class_getClassMethod(cls, s);
    const char *types = m ? method_getTypeEncoding(m) : fallbackTypes;
    if (m || fallbackTypes) class_replaceMethod(meta, s, imp, types);
}

void installFlashlightHooks() {
    static bool installed = false;
    if (installed) return;
    const char *proc = getprogname();
    if (!proc || strcmp(proc, "InputUI") == 0) return;
    (void)dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_LAZY);
    Class avf = NSClassFromString(@"AVFlashlight");
    if (!avf) return;
    installed = true;

    Class nsObj = [NSObject class];
    gNSObjectInit = (RawInitImp)class_getMethodImplementation(nsObj, sel_registerName("init"));
    gNSObjectDealloc = (RawDeallocImp)class_getMethodImplementation(nsObj, sel_registerName("dealloc"));

    /* Replace init & dealloc so AVFlashlight never invokes FigFlashlightCreate (no Apple ISP) or returns nil */
    replaceInst(avf, "init", (IMP)avfInit, "@16@0:8");
    replaceInst(avf, "dealloc", (IMP)avfDealloc, "v16@0:8");

    replaceCls(avf, "hasFlashlight", (IMP)avfHasFlashlight, "B16@0:8");
    if (class_getClassMethod(avf, sel_registerName("hasBeamWidth"))) {
        replaceCls(avf, "hasBeamWidth", (IMP)avfNo, "B16@0:8");
    }
    if (class_getInstanceMethod(avf, sel_registerName("_setupFlashlight"))) {
        replaceInst(avf, "_setupFlashlight", (IMP)avfZeroInt, nullptr);
    }
    if (class_getInstanceMethod(avf, sel_registerName("_teardownFlashlight"))) {
        replaceInst(avf, "_teardownFlashlight", (IMP)avfNoop, nullptr);
    }
    replaceInst(avf, "isAvailable", (IMP)avfYes, "B16@0:8");
    replaceInst(avf, "isOverheated", (IMP)avfIsOverheated, "B16@0:8");
    replaceInst(avf, "flashlightLevel", (IMP)avfFlashlightLevel, "f16@0:8");
    replaceInst(avf, "turnPowerOnWithError:", (IMP)avfTurnPowerOn, "B24@0:8^@16");
    replaceInst(avf, "turnPowerOff", (IMP)avfTurnPowerOff, "v16@0:8");
    replaceInst(avf, "setFlashlightLevel:withError:", (IMP)avfSetLevel, "B28@0:8f16^@20");
    if (class_getInstanceMethod(avf, sel_registerName("beamWidthControlSupported"))) {
        replaceInst(avf, "beamWidthControlSupported", (IMP)avfNo, nullptr);
    }
    if (class_getInstanceMethod(avf, sel_registerName("minBeamWidth"))) {
        replaceInst(avf, "minBeamWidth", (IMP)avfBeamHalf, nullptr);
    }
    if (class_getInstanceMethod(avf, sel_registerName("maxBeamWidth"))) {
        replaceInst(avf, "maxBeamWidth", (IMP)avfBeamHalf, nullptr);
    }
    if (class_getInstanceMethod(avf, sel_registerName("beamWidth"))) {
        replaceInst(avf, "beamWidth", (IMP)avfBeamHalf, nullptr);
    }
    if (class_getInstanceMethod(avf, sel_registerName("setBeamWidth:"))) {
        replaceInst(avf, "setBeamWidth:", (IMP)avfSetFloatNoop, nullptr);
    }
    report(@"HOUJI-TORCH-UI: hooked AVFlashlight(init/dealloc) in %s(%d)", proc, getpid());
}

} // namespace


// ---- CoreHaptics 19.2 MHz vs 24 MHz AVHapticServer clock bridge ----
// On SM8650 (19.2 MHz mach_absolute_time), UIKitCore/CoreHaptics passes atTime = CACurrentMediaTime()
// (ticks / 19.2e6), while AVHapticServer in audiomxd evaluates timestamps against Apple's hardcoded
// 24 MHz clock (ticks / 24.0e6 = 0.8 * real_time). That makes "play now" timestamps appear 25% of
// uptime in the future (~30s at 2 min uptime!). Remap immediate timestamps (delta <= 50ms) to
// CHHapticTimeImmediate (0.0) and future timestamps by exact ratio (ticksPerSec / 24e6).
static double gHapTicksPerSec = 0.0;
static std::atomic<uint32_t> gHapRemapLogs{0};

static double fixHapticTime(double t) {
    if (t <= 0.0) return t;
    if (gHapTicksPerSec <= 0.0) {
        mach_timebase_info_data_t tb = {0, 0};
        if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer != 0) {
            gHapTicksPerSec = 1000000000.0 * (double)tb.denom / (double)tb.numer;
        } else {
            gHapTicksPerSec = 24000000.0;
        }
    }
    if (gHapTicksPerSec >= 23000000.0) return t;
    const double nowSec = (double)mach_absolute_time() / gHapTicksPerSec;
    const double delta = t - nowSec;
    const double fixed = (delta <= 0.05) ? 0.0 : (t * (gHapTicksPerSec / 24000000.0));
    if (gHapRemapLogs.fetch_add(1, std::memory_order_relaxed) < 6u) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "HOUJI-HAPTICS-TIME: remap t=%.3f -> %.3f (now=%.3f dt=%.3f)",
                      t, fixed, nowSec, delta);
        kbLogC(buf);
    }
    return fixed;
}

using HapResetFn    = BOOL (*)(id, SEL, double, NSError **);
using HapClearFn    = BOOL (*)(id, SEL, double, NSError **);
using HapSendFn     = BOOL (*)(id, SEL, id, double, NSError **);
using HapSendImmFn  = BOOL (*)(id, SEL, id, id, double, NSError **);
using HapSetParamFn = BOOL (*)(id, SEL, NSUInteger, float, double, NSError **);
using HapCurveFn    = BOOL (*)(id, SEL, NSUInteger, id, double, NSError **);

static HapResetFn    gOrigHapReset = nullptr;
static HapClearFn    gOrigHapClear = nullptr;
static HapSendFn     gOrigHapSend = nullptr;
static HapSendImmFn  gOrigHapSendImm = nullptr;
static HapSetParamFn gOrigHapSetParam = nullptr;
static HapCurveFn    gOrigHapCurve = nullptr;

static BOOL repHapReset(id self, SEL _cmd, double t, NSError **err) {
    return gOrigHapReset ? gOrigHapReset(self, _cmd, fixHapticTime(t), err) : NO;
}
static BOOL repHapClear(id self, SEL _cmd, double t, NSError **err) {
    return gOrigHapClear ? gOrigHapClear(self, _cmd, fixHapticTime(t), err) : NO;
}
static BOOL repHapSend(id self, SEL _cmd, id events, double t, NSError **err) {
    return gOrigHapSend ? gOrigHapSend(self, _cmd, events, fixHapticTime(t), err) : NO;
}
static BOOL repHapSendImm(id self, SEL _cmd, id events, id params, double t, NSError **err) {
    return gOrigHapSendImm ? gOrigHapSendImm(self, _cmd, events, params, fixHapticTime(t), err) : NO;
}
static BOOL repHapSetParam(id self, SEL _cmd, NSUInteger param, float val, double t, NSError **err) {
    return gOrigHapSetParam ? gOrigHapSetParam(self, _cmd, param, val, fixHapticTime(t), err) : NO;
}
static BOOL repHapCurve(id self, SEL _cmd, NSUInteger param, id curve, double t, NSError **err) {
    return gOrigHapCurve ? gOrigHapCurve(self, _cmd, param, curve, fixHapticTime(t), err) : NO;
}

static bool hookHapSel(Class cls, const char *selName, unsigned expectedArgs, unsigned timeArgIdx,
                       IMP replacement, IMP *outOrig) {
    SEL s = sel_registerName(selName);
    Method m = class_getInstanceMethod(cls, s);
    if (!m || method_getNumberOfArguments(m) != expectedArgs) return false;
    char argType[32] = {0};
    method_getArgumentType(m, timeArgIdx, argType, sizeof(argType));
    if (argType[0] != 'd') return false;
    *outOrig = method_getImplementation(m);
    class_replaceMethod(cls, s, replacement, method_getTypeEncoding(m));
    return true;
}

void installHapticsTimeHooks() {
    static bool installed = false;
    if (installed) return;
    const char *proc = getprogname();
    if (!proc || strcmp(proc, "InputUI") == 0) return;
    (void)dlopen("/System/Library/Frameworks/CoreHaptics.framework/CoreHaptics", RTLD_LAZY);
    Class cls = NSClassFromString(@"AVHapticPlayerChannel");
    if (!cls) return;
    int hooked = 0;
    if (hookHapSel(cls, "resetAtTime:error:", 4, 2, (IMP)repHapReset, (IMP *)&gOrigHapReset)) hooked++;
    if (hookHapSel(cls, "clearEvents:error:", 4, 2, (IMP)repHapClear, (IMP *)&gOrigHapClear)) hooked++;
    if (hookHapSel(cls, "sendEvents:atTime:error:", 5, 3, (IMP)repHapSend, (IMP *)&gOrigHapSend)) hooked++;
    if (hookHapSel(cls, "sendEvents:withImmediateParameters:atTime:error:", 6, 4, (IMP)repHapSendImm, (IMP *)&gOrigHapSendImm)) hooked++;
    if (hookHapSel(cls, "setParameter:value:atTime:error:", 6, 4, (IMP)repHapSetParam, (IMP *)&gOrigHapSetParam)) hooked++;
    if (hookHapSel(cls, "scheduleParameterCurve:curve:atTime:error:", 6, 4, (IMP)repHapCurve, (IMP *)&gOrigHapCurve)) hooked++;
    installed = true;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "HOUJI-HAPTICS-TIME: hooked %d AVHapticPlayerChannel methods in %s(%d)",
                  hooked, proc, (int)getpid());
    kbLogC(buf);
}


// ============================================================================
// SplashBoard Launch Screen Fix for sapd/ldid-resigned App Store apps:
// XBLaunchImageProviderClient -generateImageWithContext:captureInfo:error:
// runs SecStaticCodeCheckValidity unless [LSApplicationRecord isDeletableSystemApplication]
// returns YES ("Skipping validation"). Apps decrypted & ad-hoc resigned by sapd/ldid
// fail SecStaticCodeCheckValidity with errSecCSUnsigned (error 11, fatal), causing
// SplashBoard to permanently denylist them and show a black launch screen.
// Thread-local gInSplashGen scopes the bypass strictly to generateImageWithContext:,
// and hasKnownBadLaunchImage returns NO so previously denylisted apps auto-heal and
// regenerate real Launch Screen .ktx snapshots cleanly via splashboardd.
// ============================================================================
static thread_local int gInSplashGen = 0;
using SplashGenFn = uint32_t (*)(id, SEL, id, id *, NSError **);
using SplashBoolFn = BOOL (*)(id, SEL);
static SplashGenFn gOrigSplashGen = nullptr;
static SplashBoolFn gOrigIsDeletableSysApp = nullptr;

static uint32_t repSplashGen(id self, SEL _cmd, id ctx, id *captureInfo, NSError **err) {
    gInSplashGen++;
    uint32_t cid = gOrigSplashGen ? gOrigSplashGen(self, _cmd, ctx, captureInfo, err) : 0u;
    gInSplashGen--;
    return cid;
}

static BOOL repIsDeletableSysApp(id self, SEL _cmd) {
    if (gInSplashGen > 0) return YES;
    return gOrigIsDeletableSysApp ? gOrigIsDeletableSysApp(self, _cmd) : NO;
}

static BOOL repHasKnownBadLaunchImage(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return NO;
}

void installSplashBoardHooks() {
    static bool installed = false;
    if (installed) return;
    const char *proc = getprogname();
    if (!proc || strcmp(proc, "SpringBoard") != 0) return;
    (void)dlopen("/System/Library/PrivateFrameworks/SplashBoard.framework/SplashBoard", RTLD_LAZY);
    (void)dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);

    int hooked = 0;
    Class clientCls = NSClassFromString(@"XBLaunchImageProviderClient");
    if (clientCls) {
        SEL s = sel_registerName("generateImageWithContext:captureInfo:error:");
        Method m = class_getInstanceMethod(clientCls, s);
        if (m && method_getNumberOfArguments(m) == 5) {
            gOrigSplashGen = (SplashGenFn)method_getImplementation(m);
            class_replaceMethod(clientCls, s, (IMP)repSplashGen, method_getTypeEncoding(m));
            hooked++;
        }
    }
    Class lsCls = NSClassFromString(@"LSApplicationRecord");
    if (lsCls) {
        SEL s = sel_registerName("isDeletableSystemApplication");
        Method m = class_getInstanceMethod(lsCls, s);
        if (m && method_getNumberOfArguments(m) == 2) {
            gOrigIsDeletableSysApp = (SplashBoolFn)method_getImplementation(m);
            class_replaceMethod(lsCls, s, (IMP)repIsDeletableSysApp, method_getTypeEncoding(m));
            hooked++;
        }
    }
    Class compatCls = NSClassFromString(@"XBApplicationLaunchCompatibilityInfo");
    if (compatCls) {
        SEL s = sel_registerName("hasKnownBadLaunchImage");
        Method m = class_getInstanceMethod(compatCls, s);
        if (m && method_getNumberOfArguments(m) == 2) {
            class_replaceMethod(compatCls, s, (IMP)repHasKnownBadLaunchImage, method_getTypeEncoding(m));
            hooked++;
        }
    }
    installed = true;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "HOUJI-SPLASHBOARD: hooked %d methods in SpringBoard(%d)",
                  hooked, (int)getpid());
    kbLogC(buf);
}

void installHooks() {
    Class kbCls = NSClassFromString(@"UIKeyboardImpl");
    Class kbMeta = kbCls ? object_getClass(kbCls) : Nil;
    if (kbCls && kbMeta) {
        gPaddingSelector = sel_registerName("deviceSpecificPaddingForInterfaceOrientation:inputMode:");
        Method padM = class_getClassMethod(kbCls, gPaddingSelector);
        if (padM && method_getNumberOfArguments(padM) == 4 &&
            exactType(padM, UINT_MAX, "{UIEdgeInsets=dddd}") &&
            exactType(padM, 2, @encode(NSInteger)) && exactType(padM, 3, "@")) {
            gPaddingOriginal = (PaddingMethod)method_getImplementation(padM);
        }
        for (auto &entry : gSizeEntries) {
            entry.selector = sel_registerName(entry.name);
            Method m = class_getClassMethod(kbCls, entry.selector);
            if (!m || method_getNumberOfArguments(m) != 3 ||
                !exactType(m, UINT_MAX, @encode(CGSize)) ||
                !exactType(m, 2, @encode(NSInteger))) continue;
            entry.original = (SizeMethod)method_getImplementation(m);
            class_replaceMethod(kbMeta, entry.selector, (IMP)sizeReplacement, method_getTypeEncoding(m));
        }
    }
    Class traitsCls = NSClassFromString(@"UIKBScreenTraits");
    if (traitsCls) {
        gTraitsWidthSelector = sel_registerName("keyboardWidth");
        Method wm = class_getInstanceMethod(traitsCls, gTraitsWidthSelector);
        if (wm && method_getNumberOfArguments(wm) == 2 && exactType(wm, UINT_MAX, @encode(CGFloat))) {
            gTraitsWidthOriginal = (WidthMethod)method_getImplementation(wm);
            class_replaceMethod(traitsCls, gTraitsWidthSelector, (IMP)traitsWidthReplacement, method_getTypeEncoding(wm));
        }
    }

    const char *proc = getprogname();
    if (!proc) return;
    if (strcmp(proc, "SpringBoard") == 0) {
        static bool ran = false;
        if (!ran) {
            ran = true;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                seedKeyboardAndDictationPrefsInSpringBoard();
            });
        }
    } else {
        // Belt-and-suspenders guard in apps in case AssistantServices loads later or pref hasn't synced yet.
        installOfflineStatusGuard();
        if (strcmp(proc, "Preferences") == 0 || strcmp(proc, "MobileNotes") == 0 ||
            strcmp(proc, "MobileSafari") == 0 || strcmp(proc, "Reminders") == 0) {
            installLightweightVerifyObserver();
        }
    }
}

__attribute__((constructor))
void houjiKeyboardGeometryStart() {
    initMacSyscall();
    const char *proc = getprogname();
    if (!proc) return;
    @autoreleasepool {
        installFlashlightHooks();
        installHapticsTimeHooks();
        installSplashBoardHooks();
    }
    @autoreleasepool {
        if (NSClassFromString(@"UIKeyboardImpl") != Nil) {
            installHooks();
            return;
        }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        installHooks();
    });
}

} // namespace

@implementation HoujiDictVerifyDelegate
- (void)dictationConnnectionDidChangeAvailability:(id)conn {
    self.hits++;
}
@end
