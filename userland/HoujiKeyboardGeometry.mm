// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + UIKitCore/TextInput de-redactor & Dictation benchmark.
#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif

namespace {

using MacSyscallFn = int (*)(const char *, int, void *);
MacSyscallFn gMacSyscall = nullptr;
constexpr int kHoujiKbDiagCall = 0x484b4231;

void initMacSyscall() {
    if (!gMacSyscall) {
        gMacSyscall = (MacSyscallFn)dlsym(RTLD_DEFAULT, "__mac_syscall");
    }
}

void kbLogC(const char *msg) {
    if (gMacSyscall && msg && msg[0]) {
        (void)gMacSyscall("HOUJI_KB", kHoujiKbDiagCall, (void *)msg);
    }
}

void report(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    const char *utf8 = line.UTF8String;
    if (utf8) kbLogC(utf8);
}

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
mach_timebase_info_data_t gTimebase = {1, 1};

uint64_t ticksToMs(uint64_t ticks) {
    return gTimebase.denom ? (ticks * gTimebase.numer) / ((uint64_t)gTimebase.denom * 1000000ULL) : 0;
}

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

uintptr_t stripImp(IMP imp) {
    uintptr_t p = (uintptr_t)imp;
#if __has_feature(ptrauth_calls)
    p = (uintptr_t)ptrauth_strip((void *)p, ptrauth_key_function_pointer);
#endif
    return p;
}

void resolveObjCOffset(const char *imageSuffix, uintptr_t relOff) {
    const char *fullPath = nullptr;
    uintptr_t base = 0;
    const uint32_t nImg = _dyld_image_count();
    for (uint32_t i = 0; i < nImg; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        const size_t nlen = strlen(name), slen = strlen(imageSuffix);
        if (nlen >= slen && strcmp(name + nlen - slen, imageSuffix) == 0) {
            fullPath = name;
            base = (uintptr_t)_dyld_get_image_header(i);
            break;
        }
    }
    if (!fullPath || !base) {
        report(@"KB-DERED %s+0x%lx image-not-found", imageSuffix, (unsigned long)relOff);
        return;
    }
    const uintptr_t target = base + relOff;
    uintptr_t bestAddr = 0;
    char bestName[160] = "<none>";

    unsigned int clsCount = 0;
    const char **classes = objc_copyClassNamesForImage(fullPath, &clsCount);
    if (classes) {
        for (unsigned int i = 0; i < clsCount; i++) {
            Class cls = objc_getClass(classes[i]);
            if (!cls) continue;
            for (int meta = 0; meta < 2; meta++) {
                Class c = meta ? object_getClass(cls) : cls;
                unsigned int mCount = 0;
                Method *methods = class_copyMethodList(c, &mCount);
                if (!methods) continue;
                for (unsigned int j = 0; j < mCount; j++) {
                    uintptr_t addr = stripImp(method_getImplementation(methods[j]));
                    if (addr <= target && addr > bestAddr) {
                        bestAddr = addr;
                        snprintf(bestName, sizeof(bestName), "%c[%s %s]",
                            meta ? '+' : '-', classes[i], sel_getName(method_getName(methods[j])));
                    }
                }
                free(methods);
            }
        }
        free(classes);
    }
    report(@"KB-DERED %s+0x%lx -> %s +0x%lx (nCls=%u)",
        imageSuffix, (unsigned long)relOff, bestName,
        bestAddr ? (unsigned long)(target - bestAddr) : 0UL, clsCount);
}

NSString *descShort(id obj) {
    if (!obj) return @"<nil>";
    NSString *s = [obj description];
    s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    if (s.length > 140) s = [s substringToIndex:140];
    return s;
}

void runSpringBoardDiagnostics() {
    mach_timebase_info(&gTimebase);
    @try {
        // 1. De-redact exact hot/stall addresses from boot58b-live & boot58d-live!
        resolveObjCOffset("/UIKitCore", 0x1dbc0e4);
        resolveObjCOffset("/UIKitCore", 0x1e4c0e0);
        resolveObjCOffset("/TextInput", 0xccd60);

        // 2. Benchmark TIGetSuggestedDictationLanguagesForDeviceLanguage & AFOfflineDictationLanguageForKeyboardLanguage!
        using SugFn = CFTypeRef (*)(CFStringRef);
        SugFn sugFn = (SugFn)dlsym(RTLD_DEFAULT, "TIGetSuggestedDictationLanguagesForDeviceLanguage");
        if (sugFn) {
            uint64_t t0 = mach_continuous_time();
            CFTypeRef r = sugFn(CFSTR("zh-Hans-US"));
            uint64_t t1 = mach_continuous_time();
            report(@"KB-BENCH TIGetSuggestedDictation(zh-Hans-US) = %llums res=%@",
                (unsigned long long)ticksToMs(t1 - t0), descShort((__bridge id)r));
        } else {
            report(@"KB-BENCH TIGetSuggestedDictation not found");
        }

        // Load AssistantServices if needed and benchmark AFOfflineDictationLanguageForKeyboardLanguage
        dlopen("/System/Library/PrivateFrameworks/AssistantServices.framework/AssistantServices", RTLD_LAZY);
        using AfOffFn = CFTypeRef (*)(CFStringRef, CFTypeRef);
        AfOffFn afFn = (AfOffFn)dlsym(RTLD_DEFAULT, "AFOfflineDictationLanguageForKeyboardLanguage");
        if (afFn) {
            uint64_t t0 = mach_continuous_time();
            CFTypeRef r1 = afFn(CFSTR("zh_Hans-Pinyin@sw=Pinyin-Simplified;hw=Automatic"), nullptr);
            uint64_t t1 = mach_continuous_time();
            CFTypeRef r2 = afFn(CFSTR("en_US"), nullptr);
            uint64_t t2 = mach_continuous_time();
            report(@"KB-BENCH AFOfflineDictation zh=%llums(%@) en=%llums(%@)",
                (unsigned long long)ticksToMs(t1 - t0), descShort((__bridge id)r1),
                (unsigned long long)ticksToMs(t2 - t1), descShort((__bridge id)r2));
        }

        // 3. Benchmark UIKeyboardInputModeController dictation & active/suggested methods!
        Class ctrlCls = NSClassFromString(@"UIKeyboardInputModeController");
        if (ctrlCls) {
            id ctrl = ((id (*)(id, SEL))objc_msgSend)(ctrlCls, sel_registerName("sharedInputModeController"));
            const char *sels[] = {
                "enabledDictationLanguages",
                "suggestedDictationLanguagesForDeviceLanguage",
                "defaultDictationLanguages:",
                "normalizedEnabledInputModeIdentifiers",
                "activeDictationSupportedInputModeIdentifiers",
                "activeDictationLanguages",
                "updateEnabledDictationAndDynamicDictionariesForInputModes:",
                "keyboardInputModes",
            };
            for (const char *sn : sels) {
                SEL s = sel_registerName(sn);
                if (![ctrl respondsToSelector:s]) continue;
                if (strchr(sn, ':') == nullptr) {
                    uint64_t t0 = mach_continuous_time();
                    id res = ((id (*)(id, SEL))objc_msgSend)(ctrl, s);
                    uint64_t t1 = mach_continuous_time();
                    report(@"KB-BENCH IMC.%s = %llums res=%@",
                        sn, (unsigned long long)ticksToMs(t1 - t0), descShort(res));
                } else {
                    report(@"KB-BENCH IMC.%s responds=1", sn);
                }
            }
            // Dump all Dictation-related selectors on UIKeyboardInputModeController
            unsigned int mc = 0;
            Method *ms = class_copyMethodList(ctrlCls, &mc);
            NSMutableArray *dsels = [NSMutableArray array];
            for (unsigned int i = 0; i < mc; i++) {
                const char *n = sel_getName(method_getName(ms[i]));
                if (strstr(n, "Dictation") || strstr(n, "dictation") || strstr(n, "Multilingual")) {
                    [dsels addObject:[NSString stringWithUTF8String:n]];
                }
            }
            free(ms);
            report(@"KB-IMC-SELS n=%lu: %@", (unsigned long)dsels.count, descShort([dsels componentsJoinedByString:@","]));
        }

        // 4. Inspect com.apple.assistant.support & com.apple.Preferences dictation/keyboard keys
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        NSDictionary *asDom = [ud persistentDomainForName:@"com.apple.assistant.support"];
        NSDictionary *prDom = [ud persistentDomainForName:@"com.apple.Preferences"];
        report(@"KB-DOM as=%@", descShort(asDom));
        report(@"KB-DOM prefs=%@", descShort(prDom));
    } @catch (NSException *ex) {
        report(@"KB-DIAG-EXC %@ %@", ex.name, ex.reason);
    }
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
    if (proc && strcmp(proc, "SpringBoard") == 0) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            runSpringBoardDiagnostics();
        });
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
