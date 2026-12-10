// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + InputUI stall profiler.
// Ported from hardware-verified iOS 16 UnifiedKeyboardGeometry.mm (SniperGER/ReScale2):
// adapts portrait keyboard width from donor iPhone15,2 (375/393pt) to native houji 1200x2670@3x (400x890pt).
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
unsigned gTraitsReportCount = 0;
thread_local bool gInGeometry = false;

// InputUI-only latency profiler state
mach_timebase_info_data_t gTimebase = {1, 1};
std::atomic<uint32_t> gEventCount{0};
std::atomic<uint32_t> gSlowEventLogs{0};
std::atomic<uint32_t> gMaxEventMs{0};
std::atomic<uint32_t> gPingSeq{0};
std::atomic<uint32_t> gPongSeq{0};
std::atomic<uint32_t> gStallCount{0};
thread_act_t gMainMachThread = MACH_PORT_NULL;
uintptr_t gMainStackTop = 0;
uintptr_t gMainStackBottom = 0;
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
        if (gReportCount++ < 3) {
            report(@"KB18 %s(%d) %s %.0fx%.0f->%.0fx%.0f tgt=%d",
                getprogname(), getpid(), sel_getName(selector),
                original.width, original.height, result.width, result.height, (int)target);
        }
    } @catch (NSException *ex) {
        result = original;
        if (gReportCount++ < 3) {
            report(@"KB18 %s(%d) exc %@", getprogname(), getpid(), ex.name);
        }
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
        if (gTraitsReportCount++ < 2) {
            report(@"KB18-TR %s(%d) w=%.0f->%.0f tgt=%d",
                getprogname(), getpid(), orig, result, (int)target);
        }
    } @catch (NSException *ex) {
        result = orig;
    }
    gInGeometry = false;
    return result;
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
    if (cnt <= 4 || (dtMs >= 40 && gSlowEventLogs.fetch_add(1, std::memory_order_relaxed) < 16)) {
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

void sampleMainThreadStall(uint64_t stallMs) {
    if (gMainMachThread == MACH_PORT_NULL) return;
    uintptr_t frames[6] = {};
    unsigned nframes = 0;

    if (thread_suspend(gMainMachThread) == KERN_SUCCESS) {
        arm_thread_state64_t st = {};
        mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(gMainMachThread, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
            uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(st);
            uintptr_t lr = (uintptr_t)arm_thread_state64_get_lr(st);
            uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st);
            frames[nframes++] = pc;
            if (lr && lr != pc) frames[nframes++] = lr;
            while (nframes < 6 && fp >= gMainStackBottom && fp + 16 <= gMainStackTop && (fp & 7) == 0) {
                const uintptr_t *pair = (const uintptr_t *)fp;
                uintptr_t nextFp = pair[0];
                uintptr_t ret = pair[1];
#if __has_feature(ptrauth_calls)
                ret = (uintptr_t)ptrauth_strip((void *)ret, ptrauth_key_return_address);
#endif
                if (!ret) break;
                frames[nframes++] = ret;
                if (nextFp <= fp || nextFp >= gMainStackTop) break;
                fp = nextFp;
            }
        }
        (void)thread_resume(gMainMachThread);
    }

    char s0[56] = "-", s1[56] = "-", s2[56] = "-", s3[56] = "-";
    if (nframes > 0) formatSym(frames[0], s0, sizeof(s0));
    if (nframes > 1) formatSym(frames[1], s1, sizeof(s1));
    if (nframes > 2) formatSym(frames[2], s2, sizeof(s2));
    if (nframes > 3) formatSym(frames[3], s3, sizeof(s3));

    char buf[236];
    snprintf(buf, sizeof(buf), "KB18-STALL(%d) %llums %s | %s | %s",
        getpid(), (unsigned long long)stallMs, s0, s1, s2);
    kbLogC(buf);
    if (nframes > 3) {
        char s4[56] = "-", s5[56] = "-";
        if (nframes > 4) formatSym(frames[4], s4, sizeof(s4));
        if (nframes > 5) formatSym(frames[5], s5, sizeof(s5));
        snprintf(buf, sizeof(buf), "KB18-STALL2(%d) %s | %s | %s", getpid(), s3, s4, s5);
        kbLogC(buf);
    }
}

void *inputUIWatchdogThread(void *) {
    const uint64_t startTicks = mach_continuous_time();
    bool sent4s = false, sent10s = false;
    uint32_t stallDumps = 0;
    uint64_t lastDumpTicks = 0;
    uint64_t pendingSince = 0;
    uint32_t pendingSeq = 0;

    for (int iter = 0; iter < 600; iter++) {
        usleep(150000); // 150ms
        const uint64_t now = mach_continuous_time();
        const uint64_t aliveMs = ticksToMs(now - startTicks);

        if (!sent4s && aliveMs >= 4000) {
            sent4s = true;
            char buf[160];
            snprintf(buf, sizeof(buf), "KB18-HB InputUI(%d) +4s ev=%u maxEv=%ums stalls=%u",
                getpid(), gEventCount.load(std::memory_order_relaxed),
                gMaxEventMs.load(std::memory_order_relaxed),
                gStallCount.load(std::memory_order_relaxed));
            kbLogC(buf);
            kbTopCpu("iui4s");
        } else if (!sent10s && aliveMs >= 10000) {
            sent10s = true;
            char buf[160];
            snprintf(buf, sizeof(buf), "KB18-HB InputUI(%d) +10s ev=%u maxEv=%ums stalls=%u",
                getpid(), gEventCount.load(std::memory_order_relaxed),
                gMaxEventMs.load(std::memory_order_relaxed),
                gStallCount.load(std::memory_order_relaxed));
            kbLogC(buf);
            kbTopCpu("iui10s");
        }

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
            if (stallMs >= 250) {
                gStallCount.fetch_add(1, std::memory_order_relaxed);
                if (stallDumps < 12 && (lastDumpTicks == 0 || ticksToMs(now - lastDumpTicks) >= 1000)) {
                    lastDumpTicks = now;
                    stallDumps++;
                    sampleMainThreadStall(stallMs);
                    if (stallDumps <= 2) {
                        kbTopCpu("stall");
                    }
                }
            }
        }
    }
    return nullptr;
}

void installInputUIProfiler() {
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

    pthread_t self = pthread_self();
    gMainMachThread = pthread_mach_thread_np(self);
    gMainStackTop = (uintptr_t)pthread_get_stackaddr_np(self);
    const size_t stackSz = pthread_get_stacksize_np(self);
    gMainStackBottom = (gMainStackTop > stackSz) ? (gMainStackTop - stackSz) : 0;

    pthread_t th = nullptr;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, inputUIWatchdogThread, nullptr) == 0) {
        report(@"KB18-PROF InputUI(%d) evHook=%d stack=%lx..%lx",
            getpid(), gSendEventOriginal != nullptr,
            (unsigned long)gMainStackBottom, (unsigned long)gMainStackTop);
    }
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
    report(@"KB18-INIT %s(%d) sz=%d pad=%d tr=%d",
        proc ? proc : "?", getpid(), hookedSize, gPaddingOriginal != nullptr, hookedTraits);

    if (proc && strcmp(proc, "InputUI") == 0) {
        installInputUIProfiler();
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
