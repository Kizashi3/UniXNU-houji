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
