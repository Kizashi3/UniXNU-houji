// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry + AFNetworkAvailability / dictation storm probe.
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
#include <mach/mach_time.h>
#include <notify.h>
#include <pthread.h>
#include <unistd.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif

@interface HoujiAvailProbe : NSObject
@property (nonatomic, assign) int hits;
@property (nonatomic, assign) int lastAvail;
- (void)networkAvailability:(id)na isAvailable:(BOOL)avail;
- (void)dictationConnnectionDidChangeAvailability:(id)conn;
@end

using MacSyscallFn = int (*)(const char *, int, void *);
static MacSyscallFn gMacSyscall = nullptr;
static constexpr int kHoujiKbDiagCall = 0x484b4231;

static void initMacSyscall() {
    if (!gMacSyscall) gMacSyscall = (MacSyscallFn)dlsym(RTLD_DEFAULT, "__mac_syscall");
}

static void kbLogC(const char *msg) {
    if (gMacSyscall && msg && msg[0]) (void)gMacSyscall("HOUJI_KB", kHoujiKbDiagCall, (void *)msg);
}

static void report(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    if (line.UTF8String) kbLogC(line.UTF8String);
}

namespace {

uintptr_t stripPtr(void *p) {
#if __has_feature(ptrauth_calls)
    p = ptrauth_strip(p, ptrauth_key_function_pointer);
#endif
    return (uintptr_t)p;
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

void dumpClassInfo(const char *name, const char *filter) {
    Class cls = NSClassFromString([NSString stringWithUTF8String:name]);
    if (!cls) { report(@"AF-CLS %s=<nil>", name); return; }
    unsigned int ic = 0;
    Ivar *ivs = class_copyIvarList(cls, &ic);
    NSMutableString *is = [NSMutableString string];
    for (unsigned int i = 0; i < ic; i++) {
        [is appendFormat:@"%s(%s) ", ivar_getName(ivs[i]), ivar_getTypeEncoding(ivs[i])];
    }
    free(ivs);
    report(@"AF-IVARS %s: %@", name, is);

    for (int meta = 0; meta < 2; meta++) {
        Class c = meta ? object_getClass(cls) : cls;
        unsigned int mc = 0;
        Method *ms = class_copyMethodList(c, &mc);
        NSMutableString *ml = [NSMutableString string];
        for (unsigned int i = 0; i < mc; i++) {
            const char *sn = sel_getName(method_getName(ms[i]));
            if (filter && !strcasestr(sn, filter)) continue;
            [ml appendFormat:@"%c%s ", meta ? '+' : '-', sn];
            if (ml.length > 150) {
                report(@"AF-M %s: %@", name, ml);
                [ml setString:@""];
            }
        }
        if (ml.length) report(@"AF-M %s: %@", name, ml);
        free(ms);
    }
}

void runSpringBoardDictationProbe() {
    @autoreleasepool {
        (void)dlopen("/System/Library/PrivateFrameworks/AssistantServices.framework/AssistantServices", RTLD_NOW);
        Class afna = NSClassFromString(@"AFNetworkAvailability");
        Class afdc = NSClassFromString(@"AFDictationConnection");
        Class uidc = NSClassFromString(@"UIDictationConnection");

        uintptr_t initAddr = 0;
        if (afna) {
            Method m = class_getInstanceMethod(afna, sel_registerName("init"));
            if (m) initAddr = stripPtr((void *)method_getImplementation(m));
        }
        report(@"AF-INIT afna=%p afdc=%p uidc=%p init=0x%lx", afna, afdc, uidc, (unsigned long)initAddr);

        // Find ALL ObjC methods within [initAddr - 0x400, initAddr + 0x400]
        if (initAddr) {
            int num = objc_getClassList(nullptr, 0);
            Class *clss = (Class *)malloc((size_t)num * sizeof(Class));
            if (clss) {
                num = objc_getClassList(clss, num);
                for (int i = 0; i < num; i++) {
                    for (int meta = 0; meta < 2; meta++) {
                        Class c = meta ? object_getClass(clss[i]) : clss[i];
                        unsigned int mc = 0;
                        Method *ms = class_copyMethodList(c, &mc);
                        for (unsigned int j = 0; j < mc; j++) {
                            uintptr_t a = stripPtr((void *)method_getImplementation(ms[j]));
                            if (a >= initAddr - 0x200 && a <= initAddr + 0x400) {
                                long diff = (long)(a - initAddr);
                                report(@"AF-NEAR %+ld %c[%s %s]", diff, meta ? '+' : '-',
                                       class_getName(clss[i]), sel_getName(method_getName(ms[j])));
                            }
                        }
                        free(ms);
                    }
                }
                free(clss);
            }
            // Dump 96 ARM64 insns (0x180 bytes -> up to +0x220 = 136 insns -> 17 lines of 8)
            const uint32_t *code = (const uint32_t *)initAddr;
            for (int off = 0; off < 128; off += 8) {
                report(@"AF-CODE +0x%03x: %08x %08x %08x %08x %08x %08x %08x %08x",
                    off * 4, code[off], code[off+1], code[off+2], code[off+3],
                    code[off+4], code[off+5], code[off+6], code[off+7]);
            }
        }

        dumpClassInfo("AFNetworkAvailability", nullptr);
        dumpClassInfo("AFDictationConnection", "avail");
        dumpClassInfo("AFDictationConnection", "dict");
        dumpClassInfo("UIDictationConnection", "avail");

        // Live probe: test AFNetworkAvailability + AFDictationConnection + Darwin notify tokens!
        static HoujiAvailProbe *probe = nil;
        probe = [HoujiAvailProbe new];

        static const char *keys[] = {
            "com.apple.system.config.network_change",
            "com.apple.assistant.dictation.availability",
            "com.apple.assistant.dictation_availability",
            "com.apple.siri.client.state.changed",
            "com.apple.assistant.network_availability",
            "com.apple.networkd.network_change",
            "com.apple.system.network_change",
            "com.apple.MobileInternetSharing.state",
        };
        static int toks[8] = {-1,-1,-1,-1,-1,-1,-1,-1};
        static uint64_t st0[8] = {0};
        for (int i = 0; i < 8; i++) {
            uint32_t rc = notify_register_check(keys[i], &toks[i]);
            if (rc == NOTIFY_STATUS_OK) {
                int ch = 0;
                notify_check(toks[i], &ch);
                notify_get_state(toks[i], &st0[i]);
            }
        }

        // Hook into AFNetworkAvailability sharedAvailability
        id na = nil;
        if (afna && [afna respondsToSelector:sel_registerName("sharedAvailability")]) {
            na = ((id (*)(id, SEL))objc_msgSend)(afna, sel_registerName("sharedAvailability"));
            BOOL avail = [na respondsToSelector:sel_registerName("isAvailable")]
                ? ((BOOL (*)(id, SEL))objc_msgSend)(na, sel_registerName("isAvailable")) : NO;
            int ntok = -1;
            int nst = -1;
            Ivar ivTok = class_getInstanceVariable(afna, "_notifyToken");
            if (ivTok) memcpy(&ntok, (const char *)(__bridge void *)na + ivar_getOffset(ivTok), sizeof(int));
            Ivar ivSt = class_getInstanceVariable(afna, "_state");
            if (ivSt) memcpy(&nst, (const char *)(__bridge void *)na + ivar_getOffset(ivSt), sizeof(int));
            uint64_t tokVal = 0;
            uint32_t gsr = (ntok >= 0) ? notify_get_state(ntok, &tokVal) : 999;
            report(@"AF-NA obj=%p isAvail=%d _state=%d _tok=%d st=0x%llx(rc=%u)",
                na, avail ? 1 : 0, nst, ntok, (unsigned long long)tokVal, gsr);
            if ([na respondsToSelector:sel_registerName("addObserver:")]) {
                ((void (*)(id, SEL, id))objc_msgSend)(na, sel_registerName("addObserver:"), probe);
            }
        }

        // Also test AFDictationConnection live!
        id dc = nil;
        if (afdc) {
            BOOL clsAvail = [afdc respondsToSelector:sel_registerName("dictationIsEnabled")]
                ? ((BOOL (*)(id, SEL))objc_msgSend)(afdc, sel_registerName("dictationIsEnabled")) : NO;
            BOOL clsSupp = [afdc respondsToSelector:sel_registerName("dictationIsSupportedForLanguageCode:error:")]
                ? ((BOOL (*)(id, SEL, id, id *))objc_msgSend)(afdc, sel_registerName("dictationIsSupportedForLanguageCode:error:"), @"zh-Hans-CN", nullptr) : NO;
            dc = [[afdc alloc] init];
            if (dc && [dc respondsToSelector:sel_registerName("setDelegate:")]) {
                ((void (*)(id, SEL, id))objc_msgSend)(dc, sel_registerName("setDelegate:"), probe);
            }
            if (dc && [dc respondsToSelector:sel_registerName("beginAvailabilityMonitoring")]) {
                ((void (*)(id, SEL))objc_msgSend)(dc, sel_registerName("beginAvailabilityMonitoring"));
            }
            report(@"AF-DC obj=%p enabled=%d suppZh=%d", dc, clsAvail ? 1 : 0, clsSupp ? 1 : 0);
        }

        // Also count UIKeyboardDictationAvailabilityDidChangeNotification in SpringBoard
        static std::atomic<int> gDictNotifs{0};
        [[NSNotificationCenter defaultCenter] addObserverForName:@"UIKeyboardDictationAvailabilityDidChangeNotification"
            object:nil queue:nil usingBlock:^(NSNotification *) {
            gDictNotifs.fetch_add(1, std::memory_order_relaxed);
        }];

        // Wait 3 seconds on background thread and report counts + Darwin notify changes
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
                       dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            report(@"AF-LIVE-3S probeHits=%d lastAvail=%d dictNotifs=%d",
                probe.hits, probe.lastAvail, gDictNotifs.load());
            for (int i = 0; i < 8; i++) {
                if (toks[i] >= 0) {
                    int ch = 0;
                    uint64_t st1 = 0;
                    notify_check(toks[i], &ch);
                    notify_get_state(toks[i], &st1);
                    if (ch || st1 != st0[i]) {
                        report(@"AF-NOTIFY-CHG %s ch=%d st0=0x%llx st1=0x%llx",
                            keys[i], ch, (unsigned long long)st0[i], (unsigned long long)st1);
                    }
                    notify_cancel(toks[i]);
                }
            }
            // Keep dc/na alive until after 3s
            (void)dc;
            (void)na;
        });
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
        static bool ran = false;
        if (!ran) {
            ran = true;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                runSpringBoardDictationProbe();
            });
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

@implementation HoujiAvailProbe
- (void)networkAvailability:(id)na isAvailable:(BOOL)avail {
    self.hits++;
    self.lastAvail = avail ? 1 : 0;
    if (self.hits == 1 || self.hits == 10 || self.hits == 50) {
        report(@"AF-PROBE-NA hit=%d avail=%d", self.hits, avail ? 1 : 0);
    }
}
- (void)dictationConnnectionDidChangeAvailability:(id)conn {
    self.hits++;
    if (self.hits == 1 || self.hits == 10 || self.hits == 50 || self.hits == 200) {
        report(@"AF-PROBE-DC hit=%d conn=%p", self.hits, conn);
    }
}
@end
