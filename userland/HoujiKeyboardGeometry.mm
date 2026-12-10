// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + TextInput/InputMode diagnostics.
#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach/arm/thread_status.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <unistd.h>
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
    if (utf8) {
        kbLogC(utf8);
    }
}

struct Insets { CGFloat top, left, bottom, right; };
using SizeMethod = CGSize (*)(id, SEL, NSInteger);
using PaddingMethod = Insets (*)(id, SEL, NSInteger, id);
using WidthMethod = CGFloat (*)(id, SEL);

struct Entry {
    const char *name;
    SEL selector;
    SizeMethod original;
};

Entry gSizeEntries[] = {
    {"defaultSizeForInterfaceOrientation:", nullptr, nullptr},
    {"keyboardSizeForInterfaceOrientation:", nullptr, nullptr},
    {"sizeForInterfaceOrientation:", nullptr, nullptr},
};

PaddingMethod gPaddingOriginal = nullptr;
SEL gPaddingSelector = nullptr;
WidthMethod gTraitsWidthOriginal = nullptr;
SEL gTraitsWidthSelector = nullptr;

unsigned gReportCount = 0;
thread_local bool gInGeometry = false;
mach_timebase_info_data_t gTimebase = {1, 1};

uint64_t ticksToMs(uint64_t ticks) {
    if (gTimebase.denom == 0) return 0;
    return (ticks * gTimebase.numer) / ((uint64_t)gTimebase.denom * 1000000ULL);
}

bool exactType(Method method, unsigned argument, const char *expected) {
    char *type = (argument == UINT_MAX)
        ? method_copyReturnType(method)
        : method_copyArgumentType(method, argument);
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
    if (gInGeometry || !NSThread.isMainThread || (orientation != 1 && orientation != 2)) {
        return original;
    }
    gInGeometry = true;
    CGSize result = original;
    @try {
        CGRect bounds = CGRectZero, native = CGRectZero;
        CGFloat scale = 0;
        NSInteger idiom = -1;
        const bool target = queryHoujiMainScreen(&bounds, &native, &scale, &idiom);
        Insets pad = {0, 0, 0, 0};
        if (gPaddingOriginal && gPaddingSelector) {
            pad = gPaddingOriginal(receiver, gPaddingSelector, orientation, nil);
        }
        const CGFloat width = bounds.size.width - pad.left - pad.right;
        if (target && std::isfinite(width) && std::isfinite(original.width) &&
            std::isfinite(original.height) && original.height > 0 && original.height < 890 &&
            std::isfinite(pad.left) && std::isfinite(pad.right) && pad.left >= 0 && pad.right >= 0 &&
            width >= 300.0 && width <= 400.0) {
            result.width = width;
        }
        if (gReportCount++ < 1) {
            report(@"KB18 %s(%d) %.0fx%.0f->%.0fx%.0f",
                getprogname(), getpid(), original.width, original.height, result.width, result.height);
        }
    } @catch (NSException *ex) {
        result = original;
    }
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
        CGFloat scale = 0;
        NSInteger idiom = -1;
        const bool target = queryHoujiMainScreen(&bounds, &native, &scale, &idiom);
        if (target && std::isfinite(orig) && orig >= 370.0 && orig <= 435.0) {
            result = bounds.size.width;
        }
    } @catch (NSException *ex) {
        result = orig;
    }
    gInGeometry = false;
    return result;
}

NSString *summarizeObj(id obj) {
    if (!obj) return @"<nil>";
    if ([obj isKindOfClass:[NSArray class]]) {
        NSArray *arr = (NSArray *)obj;
        NSMutableArray *head = [NSMutableArray array];
        NSUInteger lim = arr.count < 6 ? arr.count : 6;
        for (NSUInteger i = 0; i < lim; i++) {
            id item = arr[i];
            SEL idSel = sel_registerName("identifier");
            if ([item respondsToSelector:idSel]) {
                id ident = ((id (*)(id, SEL))objc_msgSend)(item, idSel);
                [head addObject:ident ? [ident description] : @"?"];
            } else {
                [head addObject:[item description]];
            }
        }
        return [NSString stringWithFormat:@"arr(n=%lu)[%@]",
            (unsigned long)arr.count, [head componentsJoinedByString:@","]];
    }
    if ([obj isKindOfClass:[NSDictionary class]]) {
        NSDictionary *d = (NSDictionary *)obj;
        return [NSString stringWithFormat:@"dict(n=%lu) keys=%@",
            (unsigned long)d.count, [[d.allKeys subarrayWithRange:NSMakeRange(0, d.count < 6 ? d.count : 6)] componentsJoinedByString:@","]];
    }
    NSString *s = [obj description];
    if (s.length > 100) s = [s substringToIndex:100];
    return s;
}

void dumpInputModeState(const char *tag) {
    mach_timebase_info(&gTimebase);
    @try {
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        id kbs = [ud objectForKey:@"AppleKeyboards"];
        id langs = [ud objectForKey:@"AppleLanguages"];
        id loc = [ud objectForKey:@"AppleLocale"];
        id exp = [ud objectForKey:@"AppleKeyboardsExpanded"];
        id pkbs = [ud objectForKey:@"ApplePasscodeKeyboards"];
        report(@"KB-PREF[%s] kbs=%@ exp=%@", tag, summarizeObj(kbs), summarizeObj(exp));
        report(@"KB-PREF[%s] langs=%@ loc=%@", tag, summarizeObj(langs), summarizeObj(loc));
        report(@"KB-PREF[%s] passkbs=%@", tag, summarizeObj(pkbs));

        CFPropertyListRef cfKbs = CFPreferencesCopyAppValue(CFSTR("AppleKeyboards"), kCFPreferencesAnyApplication);
        CFPropertyListRef cfLangs = CFPreferencesCopyAppValue(CFSTR("AppleLanguages"), kCFPreferencesAnyApplication);
        CFPropertyListRef cfDict = CFPreferencesCopyAppValue(CFSTR("Dictation Enabled"), CFSTR("com.apple.assistant.support"));
        report(@"KB-CFP[%s] kbs=%@ langs=%@ dict=%@",
            tag,
            summarizeObj((__bridge id)cfKbs),
            summarizeObj((__bridge id)cfLangs),
            summarizeObj((__bridge id)cfDict));
        if (cfKbs) CFRelease(cfKbs);
        if (cfLangs) CFRelease(cfLangs);
        if (cfDict) CFRelease(cfDict);

        NSDictionary *imp = [ud persistentDomainForName:@"com.apple.InputModePreferences"];
        NSDictionary *kbp = [ud persistentDomainForName:@"com.apple.keyboard.preferences"];
        report(@"KB-DOM[%s] InputModePrefs=%@ kbPrefs=%@", tag, summarizeObj(imp), summarizeObj(kbp));

        Class ctrlCls = NSClassFromString(@"UIKeyboardInputModeController");
        if (ctrlCls) {
            uint64_t t0 = mach_continuous_time();
            id ctrl = ((id (*)(id, SEL))objc_msgSend)(ctrlCls, sel_registerName("sharedInputModeController"));
            uint64_t t1 = mach_continuous_time();
            id enIds = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("enabledInputModeIdentifiers")) : nil;
            uint64_t t2 = mach_continuous_time();
            id normIds = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("normalizedEnabledInputModeIdentifiers")) : nil;
            uint64_t t3 = mach_continuous_time();
            id active = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("activeInputModes")) : nil;
            uint64_t t4 = mach_continuous_time();
            id cur = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("currentInputMode")) : nil;
            uint64_t t5 = mach_continuous_time();
            id sup = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("supportedInputModeIdentifiers")) : nil;
            uint64_t t6 = mach_continuous_time();

            report(@"KB-CTRL[%s] dt(ms): sh=%llu en=%llu norm=%llu act=%llu cur=%llu sup=%llu",
                tag,
                (unsigned long long)ticksToMs(t1 - t0),
                (unsigned long long)ticksToMs(t2 - t1),
                (unsigned long long)ticksToMs(t3 - t2),
                (unsigned long long)ticksToMs(t4 - t3),
                (unsigned long long)ticksToMs(t5 - t4),
                (unsigned long long)ticksToMs(t6 - t5));
            report(@"KB-CTRL[%s] en=%@", tag, summarizeObj(enIds));
            report(@"KB-CTRL[%s] norm=%@", tag, summarizeObj(normIds));
            report(@"KB-CTRL[%s] act=%@ cur=%@", tag, summarizeObj(active), summarizeObj(cur));
            report(@"KB-CTRL[%s] sup=%@", tag, summarizeObj(sup));
        }

        // Also check TIInputModeController / TIGetDefaultInputModesForLanguage timing!
        using GetDefFn = CFTypeRef (*)(CFStringRef);
        GetDefFn fnDef = (GetDefFn)dlsym(RTLD_DEFAULT, "TIGetDefaultInputModesForLanguage");
        if (fnDef) {
            uint64_t a0 = mach_continuous_time();
            CFTypeRef r1 = fnDef(CFSTR("zh-Hans"));
            uint64_t a1 = mach_continuous_time();
            CFTypeRef r2 = fnDef(CFSTR("en_US"));
            uint64_t a2 = mach_continuous_time();
            report(@"KB-TI[%s] def(zh-Hans)=%llums %@ | def(en_US)=%llums %@",
                tag,
                (unsigned long long)ticksToMs(a1 - a0), summarizeObj((__bridge id)r1),
                (unsigned long long)ticksToMs(a2 - a1), summarizeObj((__bridge id)r2));
        }

        // Check /private/var/mobile/Library/Preferences/.GlobalPreferences.plist file existence & size
        NSFileManager *fm = [NSFileManager defaultManager];
        NSDictionary *gpAttr = [fm attributesOfItemAtPath:@"/private/var/mobile/Library/Preferences/.GlobalPreferences.plist" error:nil];
        NSData *gpData = [NSData dataWithContentsOfFile:@"/private/var/mobile/Library/Preferences/.GlobalPreferences.plist"];
        id gpPlist = gpData ? [NSPropertyListSerialization propertyListWithData:gpData options:0 format:nil error:nil] : nil;
        if ([gpPlist isKindOfClass:[NSDictionary class]]) {
            NSDictionary *d = (NSDictionary *)gpPlist;
            report(@"KB-GPFILE[%s] sz=%@ kbs=%@ langs=%@ loc=%@",
                tag, gpAttr[NSFileSize], summarizeObj(d[@"AppleKeyboards"]),
                summarizeObj(d[@"AppleLanguages"]), summarizeObj(d[@"AppleLocale"]));
        } else {
            report(@"KB-GPFILE[%s] sz=%@ err/nil", tag, gpAttr[NSFileSize]);
        }
    } @catch (NSException *ex) {
        report(@"KB-DUMP[%s] exc=%@ %@", tag, ex.name, ex.reason);
    }
}

void installHooks() {
    Class kbCls = NSClassFromString(@"UIKeyboardImpl");
    Class kbMeta = kbCls ? object_getClass(kbCls) : Nil;
    int hookedSize = 0;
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
                !exactType(m, 2, @encode(NSInteger))) {
                continue;
            }
            entry.original = (SizeMethod)method_getImplementation(m);
            class_replaceMethod(kbMeta, entry.selector, (IMP)sizeReplacement, method_getTypeEncoding(m));
            hookedSize++;
        }
    }

    int hookedTraits = 0;
    Class traitsCls = NSClassFromString(@"UIKBScreenTraits");
    if (traitsCls) {
        gTraitsWidthSelector = sel_registerName("keyboardWidth");
        Method wm = class_getInstanceMethod(traitsCls, gTraitsWidthSelector);
        if (wm && method_getNumberOfArguments(wm) == 2 && exactType(wm, UINT_MAX, @encode(CGFloat))) {
            gTraitsWidthOriginal = (WidthMethod)method_getImplementation(wm);
            class_replaceMethod(traitsCls, gTraitsWidthSelector, (IMP)traitsWidthReplacement, method_getTypeEncoding(wm));
            hookedTraits = 1;
        }
    }

    const char *proc = getprogname();
    if (proc && strcmp(proc, "SpringBoard") == 0) {
        report(@"KB18-INIT SpringBoard(%d) sz=%d tr=%d", getpid(), hookedSize, hookedTraits);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            dumpInputModeState("SB");
        });
    } else if (proc && (strcmp(proc, "Preferences") == 0 || strcmp(proc, "MobileNotes") == 0)) {
        report(@"KB18-INIT %s(%d) sz=%d tr=%d", proc, getpid(), hookedSize, hookedTraits);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            dumpInputModeState(getprogname());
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
