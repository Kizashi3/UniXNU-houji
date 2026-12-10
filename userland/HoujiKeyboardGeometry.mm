// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation + 16-frame ObjC de-redacted stall & notif tracer.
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
#include <mach-o/dyld.h>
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
    if (!gMacSyscall) gMacSyscall = (MacSyscallFn)dlsym(RTLD_DEFAULT, "__mac_syscall");
}

void kbLogC(const char *msg) {
    if (gMacSyscall && msg && msg[0]) (void)gMacSyscall("HOUJI_KB", kHoujiKbDiagCall, (void *)msg);
}

void report(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    if (line.UTF8String) kbLogC(line.UTF8String);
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

std::atomic<uint32_t> gPingSeq{0};
std::atomic<uint32_t> gPongSeq{0};
std::atomic<uint32_t> gNotifTotal{0};
std::atomic<uint32_t> gImcCalls{0};
thread_act_t gMainMachThread = MACH_PORT_NULL;
bool gWatchdogStarted = false;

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

// Fast ObjC method table for de-redacting keyboard/text/dictation frames at runtime
struct ObjCSym {
    uintptr_t addr;
    const char *cls;
    const char *sel;
    bool isMeta;
};

ObjCSym *gObjCSyms = nullptr;
size_t gObjCSymCount = 0;
std::atomic<bool> gObjCSymReady{false};

uintptr_t stripImp(IMP imp) {
    uintptr_t p = (uintptr_t)imp;
#if __has_feature(ptrauth_calls)
    p = (uintptr_t)ptrauth_strip((void *)p, ptrauth_key_function_pointer);
#endif
    return p;
}

bool wantClassForDeredact(const char *name) {
    if (!name) return false;
    return strncmp(name, "UIKeyboard", 10) == 0 ||
           strncmp(name, "_UIKeyboard", 11) == 0 ||
           strncmp(name, "UIInput", 7) == 0 ||
           strncmp(name, "_UIInput", 8) == 0 ||
           strncmp(name, "UIDictation", 11) == 0 ||
           strncmp(name, "UIText", 6) == 0 ||
           strncmp(name, "_UIText", 7) == 0 ||
           strncmp(name, "UIKB", 4) == 0 ||
           strncmp(name, "UIApplication", 13) == 0 ||
           strncmp(name, "UIResponder", 11) == 0 ||
           strncmp(name, "UIView", 6) == 0 ||
           strncmp(name, "UIWindow", 8) == 0 ||
           strncmp(name, "TI", 2) == 0 ||
           strncmp(name, "AF", 2) == 0 ||
           strncmp(name, "RTI", 3) == 0;
}

int cmpObjCSym(const void *a, const void *b) {
    uintptr_t aa = ((const ObjCSym *)a)->addr;
    uintptr_t bb = ((const ObjCSym *)b)->addr;
    return (aa < bb) ? -1 : (aa > bb ? 1 : 0);
}

void buildObjCSymTable() {
    const size_t cap = 65536;
    ObjCSym *buf = (ObjCSym *)malloc(cap * sizeof(ObjCSym));
    if (!buf) return;
    size_t n = 0;

    int numClasses = objc_getClassList(nullptr, 0);
    if (numClasses > 0) {
        Class *classes = (Class *)malloc((size_t)numClasses * sizeof(Class));
        if (classes) {
            numClasses = objc_getClassList(classes, numClasses);
            for (int i = 0; i < numClasses && n < cap; i++) {
                const char *cname = class_getName(classes[i]);
                if (!wantClassForDeredact(cname)) continue;
                for (int meta = 0; meta < 2 && n < cap; meta++) {
                    Class c = meta ? object_getClass(classes[i]) : classes[i];
                    unsigned int mc = 0;
                    Method *ms = class_copyMethodList(c, &mc);
                    if (!ms) continue;
                    for (unsigned int j = 0; j < mc && n < cap; j++) {
                        uintptr_t a = stripImp(method_getImplementation(ms[j]));
                        if (a) {
                            buf[n++] = {a, cname, sel_getName(method_getName(ms[j])), meta != 0};
                        }
                    }
                    free(ms);
                }
            }
            free(classes);
        }
    }
    qsort(buf, n, sizeof(ObjCSym), cmpObjCSym);
    gObjCSyms = buf;
    gObjCSymCount = n;
    gObjCSymReady.store(true, std::memory_order_release);
}

bool lookupObjCSym(uintptr_t addr, char *out, size_t outsz) {
    if (!gObjCSymReady.load(std::memory_order_acquire) || !gObjCSyms || gObjCSymCount == 0) return false;
    size_t lo = 0, hi = gObjCSymCount;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (gObjCSyms[mid].addr <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return false;
    const ObjCSym &s = gObjCSyms[lo - 1];
    if (addr - s.addr > 0x8000) return false; // 32KB max method size
    snprintf(out, outsz, "%c[%s %s]+0x%lx",
        s.isMeta ? '+' : '-', s.cls, s.sel, (unsigned long)(addr - s.addr));
    return true;
}

void formatSymDeredact(uintptr_t addr, char *out, size_t outsz) {
    if (!addr) { snprintf(out, outsz, "0"); return; }
    Dl_info info = {};
    if (dladdr((const void *)addr, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        const char *img = slash ? (slash + 1) : info.dli_fname;
        if (info.dli_sname && strcmp(info.dli_sname, "<redacted>") != 0) {
            snprintf(out, outsz, "%s:%s+0x%lx", img, info.dli_sname, (unsigned long)(addr - (uintptr_t)info.dli_saddr));
            return;
        }
        char obuf[96];
        if (lookupObjCSym(addr, obuf, sizeof(obuf))) {
            snprintf(out, outsz, "%s", obuf);
            return;
        }
        snprintf(out, outsz, "%s+0x%lx", img, (unsigned long)(addr - (uintptr_t)info.dli_fbase));
    } else {
        snprintf(out, outsz, "0x%lx", (unsigned long)addr);
    }
}

void sampleMain16(uint64_t stallMs) {
    if (gMainMachThread == MACH_PORT_NULL) return;
    uintptr_t frames[16] = {};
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
            while (nframes < 16 && fp >= 0x100000000ULL && (fp & 7) == 0) {
                uintptr_t pair[2] = {0, 0};
                vm_size_t outSz = 0;
                if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(pair),
                                      (vm_address_t)pair, &outSz) != KERN_SUCCESS ||
                    outSz != sizeof(pair)) break;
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
        (void)thread_resume(gMainMachThread);
    }

    char buf[236];
    snprintf(buf, sizeof(buf), "KB-S16 %s(%d) %llums n=%u imc=%u notifs=%u",
        getprogname(), getpid(), (unsigned long long)stallMs, nframes,
        gImcCalls.load(std::memory_order_relaxed),
        gNotifTotal.load(std::memory_order_relaxed));
    kbLogC(buf);

    for (unsigned i = 0; i < nframes; i += 2) {
        char a[104] = "-", b[104] = "";
        formatSymDeredact(frames[i], a, sizeof(a));
        if (i + 1 < nframes) {
            formatSymDeredact(frames[i + 1], b, sizeof(b));
            snprintf(buf, sizeof(buf), "  [%u]%s | [%u]%s", i, a, i + 1, b);
        } else {
            snprintf(buf, sizeof(buf), "  [%u]%s", i, a);
        }
        kbLogC(buf);
    }
}

void *tracerThread(void *) {
    buildObjCSymTable();
    uint32_t dumps = 0;
    uint64_t lastDump = 0;
    uint64_t pendingSince = 0;
    uint32_t pendingSeq = 0;

    for (int iter = 0; iter < 500; iter++) {
        usleep(250000);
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
            if (stallMs >= 500 && dumps < 4 &&
                (lastDump == 0 || ticksToMs(now - lastDump) >= 2500)) {
                lastDump = now;
                dumps++;
                sampleMain16(stallMs);
            }
        }
    }
    return nullptr;
}

// Count calls to -[UIKeyboardInputModeController enabledInputModeIdentifiers] & notifications
using IdNoArg = id (*)(id, SEL);
IdNoArg gOrigEnabledIds = nullptr;
id countedEnabledIds(id self, SEL _cmd) {
    gImcCalls.fetch_add(1, std::memory_order_relaxed);
    return gOrigEnabledIds ? gOrigEnabledIds(self, _cmd) : nil;
}

void installTracer() {
    if (gWatchdogStarted) return;
    gWatchdogStarted = true;
    mach_timebase_info(&gTimebase);

    Class ctrlCls = NSClassFromString(@"UIKeyboardInputModeController");
    if (ctrlCls) {
        SEL s = sel_registerName("enabledInputModeIdentifiers");
        Method m = class_getInstanceMethod(ctrlCls, s);
        if (m) {
            gOrigEnabledIds = (IdNoArg)method_getImplementation(m);
            class_replaceMethod(ctrlCls, s, (IMP)countedEnabledIds, method_getTypeEncoding(m));
        }
    }

    // Track bursty NSNotifications
    static NSMutableDictionary<NSString *, NSNumber *> *gNotifCounts = nil;
    gNotifCounts = [NSMutableDictionary dictionary];
    [[NSNotificationCenter defaultCenter] addObserverForName:nil object:nil queue:nil usingBlock:^(NSNotification *n) {
        uint32_t tot = gNotifTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        if (tot <= 2000 && NSThread.isMainThread) {
            NSString *name = n.name ?: @"?";
            NSUInteger c = [gNotifCounts[name] unsignedIntegerValue] + 1;
            gNotifCounts[name] = @(c);
            if (c == 25 || c == 100 || c == 500) {
                report(@"KB-NOTIF %s(%d) %@ x%lu", getprogname(), getpid(), name, (unsigned long)c);
            }
        }
    }];

    gMainMachThread = pthread_mach_thread_np(pthread_self());
    pthread_t th = nullptr;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &attr, tracerThread, nullptr);
    pthread_attr_destroy(&attr);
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
    if (proc && (strcmp(proc, "Preferences") == 0 || strcmp(proc, "MobileNotes") == 0)) {
        installTracer();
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
