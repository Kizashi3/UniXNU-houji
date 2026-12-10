// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + AppleKeyboards default bootstrap + stall guard.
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
constexpr int kHoujiKbTopCpuCall = 0x484b4232;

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

void kbTopCpu(const char *tag) {
    if (gMacSyscall) {
        (void)gMacSyscall("HOUJI_KB", kHoujiKbTopCpuCall, (void *)(tag ? tag : "kb"));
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
using SendEventMethod = void (*)(id, SEL, id);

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
SendEventMethod gSendEventOriginal = nullptr;

unsigned gReportCount = 0;
thread_local bool gInGeometry = false;
mach_timebase_info_data_t gTimebase = {1, 1};
std::atomic<uint32_t> gEventCount{0};
std::atomic<uint32_t> gSlowEventLogs{0};
std::atomic<uint32_t> gMaxEventMs{0};
std::atomic<uint32_t> gPingSeq{0};
std::atomic<uint32_t> gPongSeq{0};
thread_act_t gMainMachThread = MACH_PORT_NULL;
bool gWatchdogStarted = false;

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

void ensureGlobalKeyboardDefaultsInSpringBoard() {
    @try {
        CFPropertyListRef curKbs = CFPreferencesCopyValue(
            CFSTR("AppleKeyboards"), kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPropertyListRef curExp = CFPreferencesCopyValue(
            CFSTR("AppleKeyboardsExpanded"), kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        const bool hasKbs = (curKbs != nullptr) && [(__bridge id)curKbs isKindOfClass:[NSArray class]] &&
            ((__bridge NSArray *)curKbs).count > 0;
        const bool hasExp = (curExp != nullptr);
        if (curKbs) CFRelease(curKbs);
        if (curExp) CFRelease(curExp);

        if (hasKbs && hasExp) {
            report(@"KB-FIX-OK already persisted");
            return;
        }

        NSArray *toWrite = nil;
        Class ctrlCls = NSClassFromString(@"UIKeyboardInputModeController");
        if (ctrlCls) {
            id ctrl = ((id (*)(id, SEL))objc_msgSend)(ctrlCls, sel_registerName("sharedInputModeController"));
            id enIds = ctrl ? ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("enabledInputModeIdentifiers")) : nil;
            if ([enIds isKindOfClass:[NSArray class]] && ((NSArray *)enIds).count > 0) {
                toWrite = (NSArray *)enIds;
            }
        }
        if (!toWrite) {
            toWrite = @[
                @"zh_Hans-Pinyin@sw=Pinyin-Simplified;hw=Automatic",
                @"emoji@sw=Emoji",
                @"en_US@sw=QWERTY;hw=Automatic"
            ];
        }

        if (!hasKbs) {
            CFPreferencesSetValue(
                CFSTR("AppleKeyboards"), (__bridge CFPropertyListRef)toWrite,
                kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        }
        if (!hasExp) {
            NSNumber *one = @1;
            CFPreferencesSetValue(
                CFSTR("AppleKeyboardsExpanded"), (__bridge CFPropertyListRef)one,
                kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        }
        Boolean ok = CFPreferencesSynchronize(
            kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        report(@"KB-FIX-WRITE ok=%d hadKbs=%d hadExp=%d n=%lu [%@]",
            (int)ok, (int)hasKbs, (int)hasExp,
            (unsigned long)toWrite.count, [toWrite componentsJoinedByString:@","]);

        // Verify persistence after 2s
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            CFPropertyListRef vKbs = CFPreferencesCopyValue(
                CFSTR("AppleKeyboards"), kCFPreferencesAnyApplication,
                kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPropertyListRef vExp = CFPreferencesCopyValue(
                CFSTR("AppleKeyboardsExpanded"), kCFPreferencesAnyApplication,
                kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            NSData *gpData = [NSData dataWithContentsOfFile:@"/private/var/mobile/Library/Preferences/.GlobalPreferences.plist"];
            id gpPlist = gpData ? [NSPropertyListSerialization propertyListWithData:gpData options:0 format:nil error:nil] : nil;
            id fKbs = [gpPlist isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)gpPlist)[@"AppleKeyboards"] : nil;
            id fExp = [gpPlist isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)gpPlist)[@"AppleKeyboardsExpanded"] : nil;
            report(@"KB-FIX-VERIFY cfpKbs=%lu cfpExp=%@ fileKbs=%lu fileExp=%@",
                (unsigned long)([(__bridge id)vKbs isKindOfClass:[NSArray class]] ? ((__bridge NSArray *)vKbs).count : 0),
                vExp ? [(__bridge id)vExp description] : @"<nil>",
                (unsigned long)([fKbs isKindOfClass:[NSArray class]] ? ((NSArray *)fKbs).count : 0),
                fExp ? [fExp description] : @"<nil>");
            if (vKbs) CFRelease(vKbs);
            if (vExp) CFRelease(vExp);
        });
    } @catch (NSException *ex) {
        report(@"KB-FIX-EXC %@ %@", ex.name, ex.reason);
    }
}

void sendEventReplacement(id receiver, SEL selector, id event) {
    const uint64_t t0 = mach_continuous_time();
    if (gSendEventOriginal) {
        gSendEventOriginal(receiver, selector, event);
    }
    const uint64_t dtMs = ticksToMs(mach_continuous_time() - t0);
    const uint32_t cnt = gEventCount.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t prevMax = gMaxEventMs.load(std::memory_order_relaxed);
    while (dtMs > prevMax && !gMaxEventMs.compare_exchange_weak(prevMax, (uint32_t)dtMs, std::memory_order_relaxed)) {}
    if (dtMs >= 80 && gSlowEventLogs.fetch_add(1, std::memory_order_relaxed) < 6) {
        char buf[160];
        snprintf(buf, sizeof(buf), "KB18-EV %s(%d) #%u dt=%llums max=%ums",
            getprogname(), getpid(), cnt, (unsigned long long)dtMs,
            gMaxEventMs.load(std::memory_order_relaxed));
        kbLogC(buf);
    }
}

void formatSym(uintptr_t addr, char *out, size_t outsz) {
    if (!addr) {
        snprintf(out, outsz, "0");
        return;
    }
    Dl_info info = {};
    if (dladdr((const void *)addr, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        const char *img = slash ? (slash + 1) : info.dli_fname;
        if (info.dli_sname) {
            uintptr_t off = addr - (uintptr_t)info.dli_saddr;
            snprintf(out, outsz, "%s:%s+0x%lx", img, info.dli_sname, (unsigned long)off);
        } else {
            uintptr_t off = addr - (uintptr_t)info.dli_fbase;
            snprintf(out, outsz, "%s+0x%lx", img, (unsigned long)off);
        }
    } else {
        snprintf(out, outsz, "0x%lx", (unsigned long)addr);
    }
}

void sampleThreadStack(thread_act_t targetTh, const char *kind, uint64_t metricMs) {
    if (targetTh == MACH_PORT_NULL) return;
    uintptr_t frames[6] = {};
    unsigned nframes = 0;

    if (thread_suspend(targetTh) == KERN_SUCCESS) {
        arm_thread_state64_t st = {};
        mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(targetTh, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
            uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(st);
            uintptr_t lr = (uintptr_t)arm_thread_state64_get_lr(st);
            uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st);
            frames[nframes++] = pc;
            if (lr && lr != pc) frames[nframes++] = lr;
            while (nframes < 6 && fp >= 0x100000000ULL && (fp & 7) == 0) {
                uintptr_t pair[2] = {0, 0};
                vm_size_t outSz = 0;
                if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(pair),
                                      (vm_address_t)pair, &outSz) != KERN_SUCCESS ||
                    outSz != sizeof(pair)) {
                    break;
                }
                uintptr_t nextFp = pair[0];
                uintptr_t ret = pair[1];
#if __has_feature(ptrauth_calls)
                ret = (uintptr_t)ptrauth_strip((void *)ret, ptrauth_key_return_address);
#endif
                if (!ret) break;
                frames[nframes++] = ret;
                if (nextFp <= fp || (nextFp - fp) > (1ULL << 20)) break;
                fp = nextFp;
            }
        }
        (void)thread_resume(targetTh);
    }

    char s0[64] = "-", s1[64] = "-", s2[64] = "-";
    if (nframes > 0) formatSym(frames[0], s0, sizeof(s0));
    if (nframes > 1) formatSym(frames[1], s1, sizeof(s1));
    if (nframes > 2) formatSym(frames[2], s2, sizeof(s2));

    char buf[236];
    snprintf(buf, sizeof(buf), "KB18-%s %s(%d) %llums %s | %s | %s",
        kind, getprogname(), getpid(), (unsigned long long)metricMs, s0, s1, s2);
    kbLogC(buf);

    if (nframes > 3) {
        char s3[64] = "-", s4[64] = "-", s5[64] = "-";
        if (nframes > 3) formatSym(frames[3], s3, sizeof(s3));
        if (nframes > 4) formatSym(frames[4], s4, sizeof(s4));
        if (nframes > 5) formatSym(frames[5], s5, sizeof(s5));
        snprintf(buf, sizeof(buf), "KB18-%s2 %s(%d) %s | %s | %s",
            kind, getprogname(), getpid(), s3, s4, s5);
        kbLogC(buf);
    }
}

void *stallMonitorThread(void *) {
    uint32_t stallDumps = 0;
    uint64_t lastStallDump = 0;
    uint64_t pendingSince = 0;
    uint32_t pendingSeq = 0;

    for (int iter = 0; iter < 600; iter++) {
        usleep(300000);
        const uint64_t now = mach_continuous_time();
        const uint32_t pong = gPongSeq.load(std::memory_order_acquire);
        if (pendingSeq == 0 || pong >= pendingSeq) {
            pendingSeq = gPingSeq.fetch_add(1, std::memory_order_relaxed) + 1;
            pendingSince = now;
            const uint32_t seq = pendingSeq;
            dispatch_async(dispatch_get_main_queue(), ^{
                gPongSeq.store(seq, std::memory_order_release);
            });
        } else {
            const uint64_t stallMs = ticksToMs(now - pendingSince);
            if (stallMs >= 400 && stallDumps < 5 &&
                (lastStallDump == 0 || ticksToMs(now - lastStallDump) >= 2000)) {
                lastStallDump = now;
                stallDumps++;
                sampleThreadStack(gMainMachThread, "STALL", stallMs);
                if (stallDumps == 1) kbTopCpu("stall");
            }
        }
    }
    return nullptr;
}

void installStallMonitor() {
    if (gWatchdogStarted) return;
    gWatchdogStarted = true;
    mach_timebase_info(&gTimebase);

    Class appCls = NSClassFromString(@"UIApplication");
    if (appCls) {
        SEL evSel = sel_registerName("sendEvent:");
        Method m = class_getInstanceMethod(appCls, evSel);
        if (m && method_getNumberOfArguments(m) == 3 &&
            exactType(m, UINT_MAX, "v") && exactType(m, 2, "@")) {
            gSendEventOriginal = (SendEventMethod)method_getImplementation(m);
            class_replaceMethod(appCls, evSel, (IMP)sendEventReplacement, method_getTypeEncoding(m));
        }
    }
    gMainMachThread = pthread_mach_thread_np(pthread_self());
    pthread_t th = nullptr;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &attr, stallMonitorThread, nullptr);
    pthread_attr_destroy(&attr);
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
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            ensureGlobalKeyboardDefaultsInSpringBoard();
        });
    } else if (proc && (strcmp(proc, "Preferences") == 0 || strcmp(proc, "MobileNotes") == 0 ||
                        strcmp(proc, "Reminders") == 0 || strcmp(proc, "MobileSafari") == 0)) {
        installStallMonitor();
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
